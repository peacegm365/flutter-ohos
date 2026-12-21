// Copyright 2013 The Flutter Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "impeller/core/host_buffer.h"

#include <cstring>

#include "impeller/base/validation.h"
#include "impeller/core/allocator.h"
#include "impeller/core/buffer_view.h"
#include "impeller/core/device_buffer.h"
#include "impeller/core/device_buffer_descriptor.h"
#include "impeller/core/formats.h"

namespace impeller {

constexpr size_t kAllocatorBlockSize = 1024000;  // 1024 Kb.

std::shared_ptr<HostBuffer> HostBuffer::Create(
    const std::shared_ptr<Allocator>& allocator,
    const std::shared_ptr<const IdleWaiter>& idle_waiter,
    size_t minimum_uniform_alignment,
    std::shared_ptr<const GpuSubmissionTracker> submission_tracker) {
  return std::shared_ptr<HostBuffer>(
      new HostBuffer(allocator, idle_waiter, minimum_uniform_alignment,
                     std::move(submission_tracker)));
}

HostBuffer::HostBuffer(
    const std::shared_ptr<Allocator>& allocator,
    const std::shared_ptr<const IdleWaiter>& idle_waiter,
    size_t minimum_uniform_alignment,
    std::shared_ptr<const GpuSubmissionTracker> submission_tracker)
    : allocator_(allocator),
      idle_waiter_(idle_waiter),
      submission_tracker_(std::move(submission_tracker)),
      minimum_uniform_alignment_(minimum_uniform_alignment) {
  for (auto i = 0u; i < kHostBufferArenaSize; i++) {
    auto device_buffer = AllocateBlock(kAllocatorBlockSize);
    FML_CHECK(device_buffer) << "Failed to allocate device buffer.";
    device_buffers_[i].push_back(std::move(device_buffer));
  }
}

HostBuffer::~HostBuffer() {
  if (idle_waiter_) {
    // Since we hold on to DeviceBuffers we should make sure they aren't being
    // used while we are deleting the HostBuffer.
    idle_waiter_->WaitIdle();
  }
}

std::shared_ptr<DeviceBuffer> HostBuffer::AllocateBlock(size_t size) const {
  DeviceBufferDescriptor desc;
  desc.size = size;
  desc.storage_mode = StorageMode::kHostVisible;
  return allocator_->CreateBuffer(desc);
}

BufferView HostBuffer::Emplace(const void* buffer,
                               size_t length,
                               size_t align) {
  // Keep one-off uploads on the backend's copy path.
  if (length > kAllocatorBlockSize) {
    auto allocation = AllocateBlock(length);
    const auto* bytes = static_cast<const uint8_t*>(buffer);
    if (!allocation ||
        (bytes && !allocation->CopyHostBuffer(bytes, Range{0, length}))) {
      return {};
    }
    return BufferView(std::move(allocation), Range{0, length});
  }

  auto view = Reserve(length, align);
  if (view && buffer) {
    ::memmove(view.GetBuffer()->OnGetContents() + view.GetRange().offset,
              buffer, length);
    view.GetBuffer()->Flush(view.GetRange());
  }
  return view;
}

BufferView HostBuffer::Emplace(size_t length,
                               size_t align,
                               const EmplaceProc& cb) {
  if (!cb) {
    return {};
  }
  auto view = Reserve(length, align);
  if (view) {
    cb(view.GetBuffer()->OnGetContents() + view.GetRange().offset);
    view.GetBuffer()->Flush(view.GetRange());
  }
  return view;
}

HostBuffer::TestStateQuery HostBuffer::GetStateForTest() {
  return HostBuffer::TestStateQuery{
      .current_frame = frame_index_,
      .current_buffer = current_buffer_,
      .total_buffer_count = device_buffers_[frame_index_].size(),
  };
}

BufferView HostBuffer::Reserve(size_t length, size_t align) {
  if (length > kAllocatorBlockSize) {
    auto allocation = AllocateBlock(length);
    if (!allocation) {
      return {};
    }
    return BufferView(std::move(allocation), Range{0, length});
  }

  auto& blocks = device_buffers_[frame_index_];
  const size_t remainder = align == 0 ? 0 : offset_ % align;
  const size_t padding = remainder == 0 ? 0 : align - remainder;
  const size_t available = kAllocatorBlockSize - offset_;
  const bool advance = padding > available || length > available - padding;
  const size_t index = current_buffer_ + (advance ? 1u : 0u);
  const size_t start = advance ? 0u : offset_ + padding;

  // Only check ownership when entering a block. Views from this frame may
  // share it, but a previous submission can still be reading it after wrap.
  // Vulkan retains owning views in TrackedObjectsVK until its fence signals.
  if (index == blocks.size() || (start == 0 && blocks[index].use_count() > 1)) {
    auto block = AllocateBlock(kAllocatorBlockSize);
    if (!block) {
      VALIDATION_LOG << "Failed to allocate host buffer of size "
                     << kAllocatorBlockSize;
      return {};
    }
    if (index == blocks.size()) {
      blocks.push_back(std::move(block));
    } else {
      blocks[index] = std::move(block);
    }
  }
  current_buffer_ = index;
  offset_ = start + length;
  return BufferView(blocks[index], Range{start, length});
}

void HostBuffer::Reset() {
  // When resetting the host buffer state at the end of the frame, check if
  // there are any unused buffers and remove them.
  while (device_buffers_[frame_index_].size() > current_buffer_ + 1) {
    device_buffers_[frame_index_].pop_back();
  }

  if (submission_tracker_) {
    // Everything submitted so far may reference this entry's buffers.
    entry_stamps_[frame_index_] = submission_tracker_->LatestSubmission();
  }

  offset_ = 0u;
  current_buffer_ = 0u;
  frame_index_ = (frame_index_ + 1) % kHostBufferArenaSize;

  if (!submission_tracker_) {
    return;
  }
  uint64_t completed = submission_tracker_->CompletedThrough();

  // Release retired buffers the GPU has completed with.
  std::erase_if(retired_buffers_, [completed](const auto& retired) {
    return retired.first <= completed;
  });

  if (entry_stamps_[frame_index_] <= completed) {
    return;
  }

  // The GPU may still be reading the next entry's buffers. Retire them and
  // start the entry over with a fresh allocation, since reusing them would
  // race the reads of an incomplete earlier frame.
  DeviceBufferDescriptor desc;
  desc.size = kAllocatorBlockSize;
  desc.storage_mode = StorageMode::kHostVisible;
  std::shared_ptr<DeviceBuffer> buffer = allocator_->CreateBuffer(desc);
  if (!buffer) {
    VALIDATION_LOG << "Failed to replace an in-flight host buffer entry.";
    return;
  }
  retired_buffers_.emplace_back(entry_stamps_[frame_index_],
                                std::move(device_buffers_[frame_index_]));
  device_buffers_[frame_index_].clear();
  device_buffers_[frame_index_].push_back(std::move(buffer));
  entry_stamps_[frame_index_] = 0;
}

size_t HostBuffer::GetMinimumUniformAlignment() const {
  return minimum_uniform_alignment_;
}

}  // namespace impeller
