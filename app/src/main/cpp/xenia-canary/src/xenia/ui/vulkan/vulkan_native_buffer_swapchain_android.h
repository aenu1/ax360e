/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_UI_VULKAN_VULKAN_NATIVE_BUFFER_SWAPCHAIN_ANDROID_H_
#define XENIA_UI_VULKAN_VULKAN_NATIVE_BUFFER_SWAPCHAIN_ANDROID_H_

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

#include "xenia/base/platform.h"

#if XE_PLATFORM_ANDROID || XE_PLATFORM_AX360E

#include <android/native_window.h>

// 直接用Vulkan头(与app层vkapi.h一致),不引xenia的vulkan_api.h:后者会开beta扩展,
// 其视频编解码头需要emu目标没有的include路径
#ifndef VK_USE_PLATFORM_ANDROID_KHR
#define VK_USE_PLATFORM_ANDROID_KHR
#endif
#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#include <vulkan/vulkan.h>

struct ANativeWindowBuffer;  // NDK未公开定义,按AOSP稳定ABI访问其字段

namespace xe {
namespace ui {
namespace vulkan {

// 驱动侧VK_ANDROID_native_buffer入口(隐藏扩展,公共头不提供)
typedef VkResult(VKAPI_PTR* PFN_vkAcquireImageANDROID_)(VkDevice, VkImage, int,
                                                        VkSemaphore, VkFence);
typedef VkResult(VKAPI_PTR* PFN_vkQueueSignalReleaseImageANDROID_)(
    VkQueue, uint32_t, const VkSemaphore*, VkImage, int*);
typedef VkResult(VKAPI_PTR* PFN_vkGetSwapchainGrallocUsage2ANDROID_)(
    VkDevice, VkFormat, VkImageUsageFlags, uint32_t, uint64_t*, uint64_t*);
typedef VkResult(VKAPI_PTR* PFN_vkGetSwapchainGrallocUsageANDROID_)(
    VkDevice, VkFormat, VkImageUsageFlags, int*);

// Android专用:基于VK_ANDROID_native_buffer的呈现交换链。
//
// Mesa系ICD驱动(如mali-panvk)不提供VK_KHR_swapchain与Android WSI(Android上WSI
// 本由系统loader实现),其呈现模型是gralloc缓冲+AHardwareBuffer。本类在进程内
// 复刻AOSP loader的swapchain逻辑:ANativeWindow的dequeueBuffer取得gralloc缓冲 →
// vkCreateImage挂VkNativeBufferANDROID(驱动自动导入gralloc内存) →
// vkAcquireImageANDROID/vkQueueSignalReleaseImageANDROID传递fence →
// queueBuffer上屏。对VulkanPresenter表现为普通的交换链图像集合。
// 契约与驱动侧(mesa src/vulkan/runtime/vk_android.c,spec version 11)对齐。
//
// 图像集合不是固定的:BufferQueue按指针复用缓冲,首次见到的缓冲才新建VkImage,
// 所以images()在呈现过程中可能增长(调用方需为新图像补建派生对象)。
class NativeBufferSwapchain {
 public:
  // Android窗口缓冲用RGBA8888,与xenia在Android上的WSI交换链首选格式一致
  static constexpr VkFormat kImageFormat = VK_FORMAT_R8G8B8A8_UNORM;
  static constexpr VkImageUsageFlags kImageUsage =
      VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
      VK_IMAGE_USAGE_TRANSFER_DST_BIT;
  // 不同缓冲(=图像)数量的上限,防止异常的BufferQueue无限扩容
  static constexpr size_t kMaxImageCount = 8;

  // 持有window的自身引用;width/height须已按设备最大帧缓冲尺寸裁剪。
  // 创建时预取1个缓冲并验证驱动能导入它,失败返回nullptr。
  static std::unique_ptr<NativeBufferSwapchain> Create(
      VkDevice device, PFN_vkGetDeviceProcAddr get_device_proc_addr,
      ANativeWindow* window, uint32_t width, uint32_t height);
  ~NativeBufferSwapchain();

  NativeBufferSwapchain(const NativeBufferSwapchain&) = delete;
  NativeBufferSwapchain& operator=(const NativeBufferSwapchain&) = delete;

  const VkExtent2D& extent() const { return extent_; }
  const std::vector<VkImage>& images() const { return images_; }

  // 取得可绘制的图像:优先用已在本侧手里的空闲缓冲,否则(阻塞)dequeue新缓冲,
  // 阻塞即呈现的背压(等效FIFO)。semaphore在缓冲可写时被信号。
  VkResult AcquireNextImage(VkSemaphore semaphore, uint32_t& image_index_out);

  // 呈现:等待semaphore后把缓冲交还BufferQueue上屏。
  // 失败时缓冲留在本侧(保持空闲),可被后续帧重用。
  VkResult Present(VkQueue queue, VkSemaphore semaphore, uint32_t image_index);

 private:
  NativeBufferSwapchain(VkDevice device, ANativeWindow* window)
      : device_(device), window_(window) {}

  struct ImageState {
    VkImage image = VK_NULL_HANDLE;
    ANativeWindowBuffer* buffer = nullptr;  // 该图像绑定的gralloc缓冲
    int fence_fd = -1;                      // dequeue返回的fence,acquire时交驱动接管
    bool dequeued = false;                  // 缓冲当前在本侧手里
    bool acquired = false;                  // 已交给呈现方,待Present
  };

  // 解析libnativewindow.so的缓冲队列接口与驱动的native buffer入口
  bool LoadEntryPoints(PFN_vkGetDeviceProcAddr get_device_proc_addr);
  // dequeue一个缓冲(已见过的缓冲沿用其VkImage),返回槽位下标,失败返回-1
  int DequeueImage();
  // 向BufferQueue声明本侧的gralloc用量
  void SetGrallocUsage(uint64_t usage);

  VkDevice device_;
  ANativeWindow* window_ = nullptr;
  bool window_acquired_ = false;
  bool api_connected_ = false;

  VkExtent2D extent_ = {};

  // 已上屏的帧数:定期打日志,便于确认呈现是否在持续进行(如切后台回来之后)
  uint64_t presented_frames_ = 0;

  std::vector<ImageState> states_;
  std::vector<VkImage> images_;

  // Vulkan 1.0设备级函数
  PFN_vkCreateImage vk_create_image_ = nullptr;
  PFN_vkDestroyImage vk_destroy_image_ = nullptr;

  // libnativewindow.so:ANativeWindow_*缓冲队列接口(NDK未声明,运行时dlsym)
  int (*anw_dequeue_buffer_)(ANativeWindow*, ANativeWindowBuffer**, int*) = nullptr;
  int (*anw_queue_buffer_)(ANativeWindow*, ANativeWindowBuffer*, int) = nullptr;
  int (*anw_cancel_buffer_)(ANativeWindow*, ANativeWindowBuffer*, int) = nullptr;
  int32_t (*anw_set_usage_)(ANativeWindow*, uint64_t) = nullptr;

  // 驱动侧native buffer入口(设备级,经vkGetDeviceProcAddr解析)
  PFN_vkAcquireImageANDROID_ vk_acquire_image_ = nullptr;
  PFN_vkQueueSignalReleaseImageANDROID_ vk_signal_release_image_ = nullptr;
};

}  // namespace vulkan
}  // namespace ui
}  // namespace xe

#endif  // XE_PLATFORM_ANDROID || XE_PLATFORM_AX360E

#endif  // XENIA_UI_VULKAN_VULKAN_NATIVE_BUFFER_SWAPCHAIN_ANDROID_H_
