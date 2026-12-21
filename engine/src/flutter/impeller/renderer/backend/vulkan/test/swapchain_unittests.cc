// Copyright 2013 The Flutter Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "flutter/testing/testing.h"  // IWYU pragma: keep
#include "gtest/gtest.h"
#include "impeller/core/formats.h"
#include "impeller/renderer/backend/vulkan/command_buffer_vk.h"
#include "impeller/renderer/backend/vulkan/swapchain/khr/khr_swapchain_impl_vk.h"
#include "impeller/renderer/backend/vulkan/swapchain/khr/khr_swapchain_vk.h"
#include "impeller/renderer/backend/vulkan/test/mock_vulkan.h"
#include "impeller/renderer/backend/vulkan/texture_vk.h"
#include "impeller/renderer/render_pass.h"

namespace impeller {
namespace testing {

vk::UniqueSurfaceKHR CreateSurface(const ContextVK& context) {
#if FML_OS_DARWIN
  impeller::vk::MetalSurfaceCreateInfoEXT createInfo = {};
  auto [result, surface] =
      context.GetInstance().createMetalSurfaceEXTUnique(createInfo);
  FML_DCHECK(result == vk::Result::eSuccess);
  return std::move(surface);
#else
  return {};
#endif  // FML_OS_DARWIN
}

TEST(SwapchainTest, PresentDamageCoversRenderedRows) {
  constexpr int64_t image_height = 2400;
  for (const auto& area :
       {IRect::MakeLTRB(32, 0, 960, 96), IRect::MakeLTRB(32, 896, 960, 1568),
        IRect::MakeLTRB(32, 2272, 960, image_height),
        IRect::MakeWH(1080, image_height)}) {
    const auto rect = KHRSwapchainImplVK::ToPresentRect(area, image_height);
#if FML_OS_ANDROID
    const auto top = image_height - rect.offset.y - rect.extent.height;
#else
    const auto top = rect.offset.y;
#endif
    EXPECT_EQ(top, area.GetTop());
    EXPECT_EQ(rect.offset.x, area.GetLeft());
    EXPECT_EQ(rect.extent.width, area.GetWidth());
    EXPECT_EQ(rect.extent.height, area.GetHeight());
    EXPECT_EQ(rect.layer, 0u);
  }
}

TEST(SwapchainTest, CanCreateSwapchain) {
  auto const context = MockVulkanContextBuilder().Build();

  auto surface = CreateSurface(*context);
  auto swapchain =
      KHRSwapchainVK::Create(context, std::move(surface), ISize{1, 1});

  EXPECT_TRUE(swapchain->IsValid());
}

TEST(SwapchainTest, AcquirePreservesLayoutAndConsumesSemaphoreOnce) {
  for (bool msaa : {false, true}) {
    VkSemaphore ready = VK_NULL_HANDLE;
    auto context =
        MockVulkanContextBuilder()
            .SetAcquireNextImageCallback(
                [&](VkDevice, VkSwapchainKHR, uint64_t, VkSemaphore semaphore,
                    VkFence, uint32_t* index) -> VkResult {
                  ready = semaphore;
                  *index = 0;
                  return VK_SUCCESS;
                })
            .Build();
    SetSwapchainImageSize(ISize{128, 128});
    auto chain = KHRSwapchainVK::Create(context, CreateSurface(*context),
                                        ISize{128, 128}, msaa);
    for (int frame = 0; frame < 2; ++frame) {
      auto surface = chain->AcquireNextDrawable();
      ASSERT_TRUE(surface);
      ASSERT_NE(ready, VK_NULL_HANDLE);
      EXPECT_EQ(GetSemaphoreWaitCount(ready), 1u);
      auto target = surface->GetRenderTarget();
      auto& image = TextureVK::Cast(*target.GetRenderTargetTexture());
      EXPECT_EQ(image.GetLayout(), vk::ImageLayout::eGeneral);
      if (frame == 1) {
        target.SetRenderArea(IRect::MakeLTRB(32, 32, 64, 64));
      }
      auto commands = context->CreateCommandBuffer();
      auto pass = commands->CreateRenderPass(target);
      ASSERT_TRUE(pass);
      const auto area =
          GetRenderArea(CommandBufferVK::Cast(*commands).GetCommandBuffer());
      EXPECT_EQ(area.offset.x, frame == 0 ? 0 : 32);
      EXPECT_EQ(area.offset.y, frame == 0 ? 0 : 32);
      EXPECT_EQ(area.extent.width, frame == 0 ? 128u : 32u);
      EXPECT_EQ(area.extent.height, frame == 0 ? 128u : 32u);
      ASSERT_TRUE(pass->EncodeCommands());
      chain->AddFinalCommandBuffer(commands);
      ASSERT_TRUE(surface->Present());
      EXPECT_EQ(GetSemaphoreWaitCount(ready), 1u);
      EXPECT_EQ(image.GetLayout(), vk::ImageLayout::ePresentSrcKHR);
    }
  }
}

TEST(SwapchainTest, PartialMSAAResolveCopiesOnlyDamagedPixelsOnAdreno) {
  auto context =
      MockVulkanContextBuilder()
          .SetPhysicalPropertiesCallback(
              [](VkPhysicalDevice, VkPhysicalDeviceProperties* props) {
                props->vendorID = 0x5143;
                props->deviceType = VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU;
                constexpr std::string_view name = "Adreno (TM) 650";
                name.copy(props->deviceName, name.size());
              })
          .Build();
  SetSwapchainImageSize(ISize{128, 128});
  auto chain = KHRSwapchainVK::Create(context, CreateSurface(*context),
                                      ISize{128, 128}, /*enable_msaa=*/true);
  std::shared_ptr<Texture> scratch;
  for (int frame = 0; frame < 3; frame++) {
    auto surface = chain->AcquireNextDrawable();
    ASSERT_TRUE(surface);
    auto target = surface->GetRenderTarget();
    ASSERT_TRUE(target.GetColorAttachment(0).resolve_texture);
    if (frame > 0) {
      target.SetRenderArea(IRect::MakeXYWH(32, 64, 64, 32));
    }
    auto commands = context->CreateCommandBuffer();
    auto pass = commands->CreateRenderPass(target);
    ASSERT_TRUE(pass);
    ASSERT_TRUE(pass->EncodeCommands());
    auto copy = GetImageCopy(CommandBufferVK::Cast(*commands).GetCommandBuffer());
    auto resolved = pass->GetRenderTarget().GetRenderTargetTexture();
    if (frame == 0) {
      EXPECT_EQ(copy.extent.width, 0u);
      EXPECT_EQ(resolved, target.GetRenderTargetTexture());
    } else {
      EXPECT_NE(resolved, target.GetRenderTargetTexture());
      if (scratch) {
        EXPECT_EQ(resolved, scratch);
      }
      scratch = resolved;
      EXPECT_EQ(copy.srcOffset.x, 32);
      EXPECT_EQ(copy.srcOffset.y, 64);
      EXPECT_EQ(copy.dstOffset.x, 32);
      EXPECT_EQ(copy.dstOffset.y, 64);
      EXPECT_EQ(copy.extent.width, 64u);
      EXPECT_EQ(copy.extent.height, 32u);
    }
    chain->AddFinalCommandBuffer(commands);
    ASSERT_TRUE(surface->Present());
  }
}

TEST(SwapchainTest, RecreateSwapchainWhenSizeChanges) {
  auto const context = MockVulkanContextBuilder().Build();

  auto surface = CreateSurface(*context);
  SetSwapchainImageSize(ISize{1, 1});
  auto swapchain =
      KHRSwapchainVK::Create(context, std::move(surface), ISize{1, 1},
                             /*enable_msaa=*/false);
  auto image = swapchain->AcquireNextDrawable();
  auto expected_size = ISize{1, 1};
  EXPECT_EQ(image->GetSize(), expected_size);
  EXPECT_TRUE(swapchain->TakeImagesChanged());
  EXPECT_FALSE(swapchain->TakeImagesChanged());

  SetSwapchainImageSize(ISize{100, 100});
  swapchain->UpdateSurfaceSize(ISize{100, 100});

  auto image_b = swapchain->AcquireNextDrawable();
  expected_size = ISize{100, 100};
  EXPECT_EQ(image_b->GetSize(), expected_size);
  EXPECT_TRUE(swapchain->TakeImagesChanged());
  EXPECT_FALSE(swapchain->TakeImagesChanged());
}

TEST(SwapchainTest, CachesRenderPassOnSwapchainImage) {
  auto const context = MockVulkanContextBuilder().Build();

  auto surface = CreateSurface(*context);
  auto swapchain =
      KHRSwapchainVK::Create(context, std::move(surface), ISize{1, 1});

  EXPECT_TRUE(swapchain->IsValid());

  // The mock swapchain will always create 3 images, verify each one starts
  // out with the same MSAA and depth+stencil texture, and no cached
  // framebuffer.
  std::vector<std::shared_ptr<Texture>> msaa_textures;
  std::vector<std::shared_ptr<Texture>> depth_stencil_textures;
  for (auto i = 0u; i < 3u; i++) {
    auto drawable = swapchain->AcquireNextDrawable();
    RenderTarget render_target = drawable->GetRenderTarget();

    auto texture = render_target.GetRenderTargetTexture();
    auto& texture_vk = TextureVK::Cast(*texture);
    EXPECT_EQ(texture_vk.GetCachedFrameData(SampleCount::kCount4).framebuffer,
              nullptr);
    EXPECT_EQ(texture_vk.GetCachedFrameData(SampleCount::kCount4).render_pass,
              nullptr);

    auto command_buffer = context->CreateCommandBuffer();
    auto render_pass = command_buffer->CreateRenderPass(render_target);
    render_pass->EncodeCommands();

    auto& depth = render_target.GetDepthAttachment();
    depth_stencil_textures.push_back(depth.has_value() ? depth->texture
                                                       : nullptr);
    msaa_textures.push_back(render_target.GetColorAttachment(0).texture);
  }

  for (auto i = 1; i < 3; i++) {
    EXPECT_EQ(msaa_textures[i - 1], msaa_textures[i]);
    EXPECT_EQ(depth_stencil_textures[i - 1], depth_stencil_textures[i]);
  }

  // After each images has been acquired once and the render pass presented,
  // each should have a cached framebuffer and render pass.

  std::vector<SharedHandleVK<vk::Framebuffer>> framebuffers;
  std::vector<SharedHandleVK<vk::RenderPass>> render_passes;
  for (auto i = 0u; i < 3u; i++) {
    auto drawable = swapchain->AcquireNextDrawable();
    RenderTarget render_target = drawable->GetRenderTarget();

    auto texture = render_target.GetRenderTargetTexture();
    auto& texture_vk = TextureVK::Cast(*texture);

    EXPECT_NE(texture_vk.GetCachedFrameData(SampleCount::kCount4).framebuffer,
              nullptr);
    EXPECT_NE(texture_vk.GetCachedFrameData(SampleCount::kCount4).render_pass,
              nullptr);
    framebuffers.push_back(
        texture_vk.GetCachedFrameData(SampleCount::kCount4).framebuffer);
    render_passes.push_back(
        texture_vk.GetCachedFrameData(SampleCount::kCount4).render_pass);
  }

  // Iterate through once more to verify render passes and framebuffers are
  // unchanged.
  for (auto i = 0u; i < 3u; i++) {
    auto drawable = swapchain->AcquireNextDrawable();
    RenderTarget render_target = drawable->GetRenderTarget();

    auto texture = render_target.GetRenderTargetTexture();
    auto& texture_vk = TextureVK::Cast(*texture);

    EXPECT_EQ(texture_vk.GetCachedFrameData(SampleCount::kCount4).framebuffer,
              framebuffers[i]);
    EXPECT_EQ(texture_vk.GetCachedFrameData(SampleCount::kCount4).render_pass,
              render_passes[i]);
    EXPECT_NE(texture_vk.GetCachedFrameData(SampleCount::kCount1).framebuffer,
              framebuffers[i]);
    EXPECT_NE(texture_vk.GetCachedFrameData(SampleCount::kCount1).render_pass,
              render_passes[i]);
  }
}

TEST(SwapchainTest, NoFenceWaitAfterAcquireNextImageFailure) {
  bool wait_for_fences_called = false;
  auto const context =
      MockVulkanContextBuilder()
          .SetAcquireNextImageCallback(
              [](VkDevice, VkSwapchainKHR, uint64_t, VkSemaphore, VkFence,
                 uint32_t*) -> VkResult { return VK_ERROR_SURFACE_LOST_KHR; })
          .SetWaitForFencesCallback([&](VkDevice, uint32_t, const VkFence*,
                                        VkBool32, uint64_t) -> VkResult {
            wait_for_fences_called = true;
            return VK_SUCCESS;
          })
          .Build();

  auto surface = CreateSurface(*context);
  SetSwapchainImageSize(ISize{1, 1});
  auto swapchain =
      KHRSwapchainVK::Create(context, std::move(surface), ISize{1, 1},
                             /*enable_msaa=*/false);
  auto image = swapchain->AcquireNextDrawable();
  EXPECT_FALSE(image);

  swapchain->AcquireNextDrawable();
  EXPECT_FALSE(wait_for_fences_called);
}

TEST(SwapchainTest, SwapchainSizeChangeDoesNotAcquireDrawable) {
  int acquire_call_count = 0;
  auto const context =
      MockVulkanContextBuilder()
          .SetAcquireNextImageCallback([&](VkDevice, VkSwapchainKHR, uint64_t,
                                           VkSemaphore, VkFence,
                                           uint32_t* pImageIndex) -> VkResult {
            *pImageIndex = 0;
            acquire_call_count++;
            return VK_SUCCESS;
          })
          .Build();

  auto surface = CreateSurface(*context);
  ISize original_size(1, 1);
  SetSwapchainImageSize(original_size);
  auto swapchain =
      KHRSwapchainVK::Create(context, std::move(surface), original_size,
                             /*enable_msaa=*/false);
  auto image = swapchain->AcquireNextDrawable();
  ASSERT_NE(image, nullptr);
  EXPECT_EQ(image->GetSize(), original_size);

  ISize new_size(100, 100);
  SetSwapchainImageSize(new_size);
  swapchain->UpdateSurfaceSize(new_size);

  acquire_call_count = 0;
  image = swapchain->AcquireNextDrawable();
  ASSERT_NE(image, nullptr);
  EXPECT_EQ(image->GetSize(), new_size);

  // Verify that the call to AcquireNextDrawable after the resize did not make
  // any extra calls to the underlying Vulkan API.
  EXPECT_EQ(acquire_call_count, 1);
}

}  // namespace testing
}  // namespace impeller
