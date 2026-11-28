/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

// Android专用:基于VK_ANDROID_native_buffer的呈现交换链,说明见头文件。
// 只依赖Vulkan C接口与libnativewindow(运行时dlsym),不引xenia的vulkan_api.h

#include "xenia/ui/vulkan/vulkan_native_buffer_swapchain_android.h"

#if XE_PLATFORM_ANDROID || XE_PLATFORM_AX360E

#include <dlfcn.h>
#include <unistd.h>

#include <android/hardware_buffer.h>

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>

#include "xenia/base/logging.h"

namespace xe {
namespace ui {
namespace vulkan {
namespace {

// VK_ANDROID_native_buffer契约(隐藏扩展,按mesa的
// include/vulkan/vk_android_native_buffer.h,spec version 11复刻)
constexpr VkStructureType kStructureTypeNativeBufferAndroid =
    static_cast<VkStructureType>(1000010000);
struct NativeBufferANDROID {
  VkStructureType sType;
  const void* pNext;
  const void* handle;  // buffer_handle_t(gralloc句柄)
  int stride;
  int format;  // HAL像素格式
  int usage;   // spec 6起废弃
  uint64_t consumer;  // usage2,spec 9起废弃
  uint64_t producer;
  uint64_t usage3;
  void* ahb;  // AHardwareBuffer*
};

// ANativeWindowBuffer的稳定ABI布局(system/window.h,NDK不公开定义)。
// 开头是56字节的android_native_base_t(magic/version/引用计数),然后才是width等字段
struct NativeWindowBufferAbi {
  // android_native_base_t common
  int32_t magic;
  int32_t version;
  void* reserved[4];
  void (*inc_ref)(void*);
  void (*dec_ref)(void*);
  // ANativeWindowBuffer本体
  int32_t width;             // @56
  int32_t height;            // @60
  int32_t stride;            // @64
  int32_t format;            // @68 HAL像素格式
  int32_t usage_deprecated;  // @72 旧32位usage
  void* ahb;                 // @80 现代布局在usage之前的占位(AHardwareBuffer*)
  uint64_t usage;            // @88 真正的64位gralloc用量
  const void* handle;        // @96 gralloc buffer_handle_t
};
static_assert(offsetof(NativeWindowBufferAbi, width) == 56);
static_assert(offsetof(NativeWindowBufferAbi, usage) == 88);
static_assert(offsetof(NativeWindowBufferAbi, handle) == 96);

// ANativeWindow的稳定ABI布局(到perform为止,system/window.h)。
// 仅用于调用perform(NATIVE_WINDOW_API_CONNECT/DISCONNECT):二者没有导出函数
struct NativeWindowAbi {
  // android_native_base_t common
  int32_t magic;
  int32_t version;
  void* reserved[4];
  void (*inc_ref)(void*);
  void (*dec_ref)(void*);
  // ANativeWindow本体
  const uint32_t flags;
  const int32_t min_swap_interval;
  const int32_t max_swap_interval;
  const float xdpi;
  const float ydpi;
  intptr_t oem[4];
  int (*set_swap_interval)(ANativeWindow*, int);
  int (*dequeue_buffer_deprecated)(ANativeWindow*, void**);
  int (*lock_buffer_deprecated)(ANativeWindow*, void*);
  int (*queue_buffer_deprecated)(ANativeWindow*, void*);
  int (*query)(const ANativeWindow*, int, int32_t*);
  int (*perform)(ANativeWindow*, int, ...);
};
static_assert(offsetof(NativeWindowAbi, perform) == 0x98);

// system/window.h的perform命令码
constexpr int kNativeWindowApiConnect = 13;
constexpr int kNativeWindowApiDisconnect = 14;
// Vulkan与EGL共用GPU生产者槽位(AOSP loader即以此身份连接)
constexpr int kNativeWindowApiEgl = 1;

// gralloc用量位(system/hardware/gralloc.h)
constexpr uint64_t kGrallocUsageHwComposer = 0x800;
// Arm gralloc的首个私有用点位:禁止AFBC压缩(要求线性缓冲)
constexpr uint64_t kMaliGrallocUsageNoAfbc = uint64_t(1) << 29;

// Vulkan结果码的名称(本文件不引xenia的vulkan_api.h,没有vk::to_string)
const char* VkResultName(VkResult result) {
  switch (result) {
    case VK_SUCCESS:
      return "VK_SUCCESS";
    case VK_ERROR_DEVICE_LOST:
      return "VK_ERROR_DEVICE_LOST";
    case VK_ERROR_OUT_OF_HOST_MEMORY:
      return "VK_ERROR_OUT_OF_HOST_MEMORY";
    case VK_ERROR_OUT_OF_DEVICE_MEMORY:
      return "VK_ERROR_OUT_OF_DEVICE_MEMORY";
    case VK_ERROR_INVALID_EXTERNAL_HANDLE:
      return "VK_ERROR_INVALID_EXTERNAL_HANDLE";
    case VK_ERROR_INITIALIZATION_FAILED:
      return "VK_ERROR_INITIALIZATION_FAILED";
    case VK_ERROR_SURFACE_LOST_KHR:
      return "VK_ERROR_SURFACE_LOST_KHR";
    case VK_ERROR_UNKNOWN:
      return "VK_ERROR_UNKNOWN";
    default:
      break;
  }
  return "unrecognized VkResult";
}

// 本侧向BufferQueue声明的gralloc用量。默认为纯显示用量(composer+NO_AFBC):
// MediaTek等分配器对GPU用量给AFBC压缩缓冲,而panvk在app内(取不到gralloc HAL)
// 只能按线性解析句柄,导入AFBC缓冲会花屏;CPU用量虽为线性,但缓冲被CPU缓存,
// GPU写留在GPU cache而合成器读主存,出现周期黑屏/陈旧帧;纯显示用量则为线性且
// 非缓存。gralloc用量只决定缓冲的分配布局,不影响GPU经VkImage渲染。
// 环境变量XE_ANB_GRALLOC_USAGE可覆盖:十六进制用量值,或"driver"表示用驱动查询结果。
uint64_t ChooseGrallocUsage(VkDevice device,
                            PFN_vkGetDeviceProcAddr get_device_proc_addr) {
  const uint64_t display_usage =
      kGrallocUsageHwComposer | kMaliGrallocUsageNoAfbc;
  const char* const usage_env = std::getenv("XE_ANB_GRALLOC_USAGE");
  if (!usage_env || !*usage_env) {
    return display_usage;
  }
  if (std::strcmp(usage_env, "driver") == 0) {
    uint64_t consumer_usage = 0, producer_usage = 0;
    const auto get_usage2 =
        reinterpret_cast<PFN_vkGetSwapchainGrallocUsage2ANDROID_>(
            get_device_proc_addr(device, "vkGetSwapchainGrallocUsage2ANDROID"));
    if (get_usage2 &&
        get_usage2(device, NativeBufferSwapchain::kImageFormat,
                   NativeBufferSwapchain::kImageUsage, 0, &consumer_usage,
                   &producer_usage) == VK_SUCCESS) {
      return consumer_usage | producer_usage;
    }
    int usage = 0;
    const auto get_usage = reinterpret_cast<PFN_vkGetSwapchainGrallocUsageANDROID_>(
        get_device_proc_addr(device, "vkGetSwapchainGrallocUsageANDROID"));
    if (get_usage &&
        get_usage(device, NativeBufferSwapchain::kImageFormat,
                  NativeBufferSwapchain::kImageUsage, &usage) == VK_SUCCESS) {
      // AOSP约定:gralloc0的usage符号扩展到64位
      return uint64_t(int64_t(usage));
    }
    XELOGW("VulkanPresenter: native buffer swapchain: the driver didn't "
           "provide a gralloc usage, using the display one");
    return display_usage;
  }
  return std::strtoull(usage_env, nullptr, 16);
}

}  // namespace

bool NativeBufferSwapchain::LoadEntryPoints(
    PFN_vkGetDeviceProcAddr get_device_proc_addr) {
  vk_create_image_ = reinterpret_cast<PFN_vkCreateImage>(
      get_device_proc_addr(device_, "vkCreateImage"));
  vk_destroy_image_ = reinterpret_cast<PFN_vkDestroyImage>(
      get_device_proc_addr(device_, "vkDestroyImage"));
  // 驱动侧native buffer入口(设备级)
  vk_acquire_image_ = reinterpret_cast<PFN_vkAcquireImageANDROID_>(
      get_device_proc_addr(device_, "vkAcquireImageANDROID"));
  vk_signal_release_image_ =
      reinterpret_cast<PFN_vkQueueSignalReleaseImageANDROID_>(
          get_device_proc_addr(device_, "vkQueueSignalReleaseImageANDROID"));
  if (!vk_create_image_ || !vk_destroy_image_ || !vk_acquire_image_ ||
      !vk_signal_release_image_) {
    XELOGE("VulkanPresenter: The driver doesn't provide the "
           "VK_ANDROID_native_buffer acquire/release functions");
    return false;
  }

  // libnativewindow.so:ANativeWindow_*缓冲队列接口(NDK未声明)
  void* const nativewindow = dlopen("libnativewindow.so", RTLD_NOW | RTLD_LOCAL);
  if (!nativewindow) {
    XELOGE("VulkanPresenter: Failed to load libnativewindow.so: {}",
           dlerror());
    return false;
  }
  anw_dequeue_buffer_ = reinterpret_cast<decltype(anw_dequeue_buffer_)>(
      dlsym(nativewindow, "ANativeWindow_dequeueBuffer"));
  anw_queue_buffer_ = reinterpret_cast<decltype(anw_queue_buffer_)>(
      dlsym(nativewindow, "ANativeWindow_queueBuffer"));
  anw_cancel_buffer_ = reinterpret_cast<decltype(anw_cancel_buffer_)>(
      dlsym(nativewindow, "ANativeWindow_cancelBuffer"));
  anw_set_usage_ = reinterpret_cast<decltype(anw_set_usage_)>(
      dlsym(nativewindow, "ANativeWindow_setUsage"));
  if (!anw_dequeue_buffer_ || !anw_queue_buffer_ || !anw_cancel_buffer_ ||
      !anw_set_usage_) {
    XELOGE("VulkanPresenter: libnativewindow.so lacks the buffer queue API");
    return false;
  }
  return true;
}

void NativeBufferSwapchain::SetGrallocUsage(uint64_t usage) {
  const int32_t result = anw_set_usage_(window_, usage);
  XELOGI("VulkanPresenter: native buffer swapchain requested gralloc usage "
         "{:#x} ({})",
         usage, result);
}

int NativeBufferSwapchain::DequeueImage() {
  ANativeWindowBuffer* buffer = nullptr;
  int fence_fd = -1;
  const int dequeue_result = anw_dequeue_buffer_(window_, &buffer, &fence_fd);
  if (dequeue_result != 0 || !buffer) {
    if (fence_fd >= 0) {
      close(fence_fd);
    }
    XELOGE("VulkanPresenter: native buffer swapchain dequeueBuffer failed ({})",
           dequeue_result);
    return -1;
  }

  // BufferQueue按指针复用缓冲:已见过的缓冲沿用其VkImage,只更新fence
  for (size_t i = 0; i < states_.size(); ++i) {
    ImageState& state = states_[i];
    if (state.buffer == buffer) {
      if (state.fence_fd >= 0) {
        close(state.fence_fd);
      }
      state.fence_fd = fence_fd;
      state.dequeued = true;
      state.acquired = false;
      return int(i);
    }
  }

  auto cancel_new_buffer = [&]() {
    if (fence_fd >= 0) {
      close(fence_fd);
    }
    anw_cancel_buffer_(window_, buffer, -1);
    return -1;
  };
  if (states_.size() >= kMaxImageCount) {
    XELOGE("VulkanPresenter: native buffer swapchain got more than {} buffers",
           kMaxImageCount);
    return cancel_new_buffer();
  }

  // 新缓冲:创建绑定的VkImage(驱动侧自动导入gralloc内存)
  const auto* buffer_abi = reinterpret_cast<const NativeWindowBufferAbi*>(buffer);
  // native_handle_t为version,numFds,numInts三个int:不符说明ABI假设不成立,
  // 宁可失败也不把垃圾句柄交给驱动
  const int32_t* handle_words =
      static_cast<const int32_t*>(buffer_abi->handle);
  if (!handle_words || buffer_abi->stride <= 0 || handle_words[0] != 12 ||
      handle_words[1] < 1 || handle_words[1] > 1024 || handle_words[2] < 0 ||
      handle_words[2] > 4096) {
    XELOGE("VulkanPresenter: native buffer swapchain got an invalid buffer "
           "(handle {}, stride {})",
           buffer_abi->handle, buffer_abi->stride);
    return cancel_new_buffer();
  }
  if (buffer_abi->width != int32_t(extent_.width) ||
      buffer_abi->height != int32_t(extent_.height)) {
    XELOGW("VulkanPresenter: native buffer swapchain got a {}x{} buffer for a "
           "{}x{} window",
           buffer_abi->width, buffer_abi->height, extent_.width,
           extent_.height);
  }

  NativeBufferANDROID native_buffer = {};
  native_buffer.sType = kStructureTypeNativeBufferAndroid;
  native_buffer.handle = buffer_abi->handle;
  native_buffer.stride = buffer_abi->stride;
  native_buffer.format = buffer_abi->format;
  native_buffer.usage = buffer_abi->usage_deprecated;
  native_buffer.usage3 = buffer_abi->usage;

  VkImageCreateInfo image_create_info = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
  image_create_info.pNext = &native_buffer;
  image_create_info.imageType = VK_IMAGE_TYPE_2D;
  image_create_info.format = kImageFormat;
  image_create_info.extent.width = uint32_t(buffer_abi->width);
  image_create_info.extent.height = uint32_t(buffer_abi->height);
  image_create_info.extent.depth = 1;
  image_create_info.mipLevels = 1;
  image_create_info.arrayLayers = 1;
  image_create_info.samples = VK_SAMPLE_COUNT_1_BIT;
  image_create_info.tiling = VK_IMAGE_TILING_OPTIMAL;
  image_create_info.usage = kImageUsage;
  image_create_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
  image_create_info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  VkImage image;
  const VkResult image_create_result =
      vk_create_image_(device_, &image_create_info, nullptr, &image);
  if (image_create_result != VK_SUCCESS) {
    XELOGE("VulkanPresenter: Failed to create a swapchain image from a native "
           "buffer: {}",
           VkResultName(image_create_result));
    return cancel_new_buffer();
  }

  XELOGI("VulkanPresenter: native buffer swapchain image {} bound to buffer {} "
         "({}x{}, stride {}, format {}, usage {:#x})",
         states_.size(), static_cast<const void*>(buffer), buffer_abi->width,
         buffer_abi->height, buffer_abi->stride, buffer_abi->format,
         buffer_abi->usage);
  states_.push_back(ImageState{image, buffer, fence_fd, true, false});
  images_.push_back(image);
  return int(states_.size() - 1);
}

std::unique_ptr<NativeBufferSwapchain> NativeBufferSwapchain::Create(
    VkDevice device, PFN_vkGetDeviceProcAddr get_device_proc_addr,
    ANativeWindow* window, uint32_t width, uint32_t height) {
  if (device == VK_NULL_HANDLE || !get_device_proc_addr || !window || !width ||
      !height) {
    return nullptr;
  }
  std::unique_ptr<NativeBufferSwapchain> swapchain(
      new NativeBufferSwapchain(device, window));
  if (!swapchain->LoadEntryPoints(get_device_proc_addr)) {
    return nullptr;
  }

  ANativeWindow_acquire(window);
  swapchain->window_acquired_ = true;
  swapchain->extent_.width = width;
  swapchain->extent_.height = height;

  // 以GPU API身份连接BufferQueue(AOSP loader在创建swapchain时同样操作),
  // 否则dequeueBuffer会被拒绝
  int result = reinterpret_cast<NativeWindowAbi*>(window)->perform(
      window, kNativeWindowApiConnect, kNativeWindowApiEgl);
  if (result != 0) {
    XELOGE("VulkanPresenter: native buffer swapchain failed to connect to the "
           "window's buffer queue ({})",
           result);
    return nullptr;
  }
  swapchain->api_connected_ = true;

  result = ANativeWindow_setBuffersGeometry(
      window, int32_t(width), int32_t(height),
      AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM);
  if (result != 0) {
    XELOGE("VulkanPresenter: native buffer swapchain failed to set the buffer "
           "geometry ({})",
           result);
    return nullptr;
  }
  // 用量必须在setBuffersGeometry之后设置:该调用内部会把用量改成CPU写入
  swapchain->SetGrallocUsage(
      ChooseGrallocUsage(device, get_device_proc_addr));

  // 预取1个缓冲,验证驱动能导入它(问题在连接时暴露,而不是等到首帧)。
  // 不预取更多:窗口同时允许dequeue的缓冲数由合成器决定,多取会永久阻塞;
  // 其余缓冲在AcquireNextImage需要时再取。
  if (swapchain->DequeueImage() < 0) {
    return nullptr;
  }

  XELOGI("VulkanPresenter: Created {}x{} native buffer swapchain", width,
         height);
  return swapchain;
}

NativeBufferSwapchain::~NativeBufferSwapchain() {
  // 调用方须已等待呈现提交完成并销毁图像的派生对象
  for (ImageState& state : states_) {
    // native buffer图像的内存由驱动在销毁图像时自行释放
    if (state.image != VK_NULL_HANDLE) {
      vk_destroy_image_(device_, state.image, nullptr);
    }
    if (state.fence_fd >= 0) {
      close(state.fence_fd);
    }
    if (state.dequeued && state.buffer && anw_cancel_buffer_) {
      anw_cancel_buffer_(window_, state.buffer, -1);
    }
  }
  states_.clear();
  images_.clear();
  if (api_connected_) {
    reinterpret_cast<NativeWindowAbi*>(window_)->perform(
        window_, kNativeWindowApiDisconnect, kNativeWindowApiEgl);
    api_connected_ = false;
  }
  if (window_acquired_) {
    ANativeWindow_release(window_);
    window_acquired_ = false;
  }
}

VkResult NativeBufferSwapchain::AcquireNextImage(
    VkSemaphore semaphore, uint32_t& image_index_out) {
  int slot = -1;
  for (size_t i = 0; i < states_.size(); ++i) {
    const ImageState& state = states_[i];
    if (state.dequeued && !state.acquired) {
      slot = int(i);
      break;
    }
  }
  if (slot < 0) {
    // 手里没有空闲缓冲:dequeue阻塞等待合成器归还(呈现的背压)
    slot = DequeueImage();
    if (slot < 0) {
      return VK_ERROR_SURFACE_LOST_KHR;
    }
  }

  ImageState& state = states_[size_t(slot)];
  // dequeue返回的fence交驱动导入信号量(驱动接管fd,即使失败)
  const VkResult acquire_result = vk_acquire_image_(
      device_, state.image, state.fence_fd, semaphore, VK_NULL_HANDLE);
  state.fence_fd = -1;
  if (acquire_result != VK_SUCCESS) {
    XELOGE("VulkanPresenter: Failed to acquire a native buffer swapchain "
           "image: {}",
           VkResultName(acquire_result));
    return acquire_result;
  }
  state.acquired = true;
  image_index_out = uint32_t(slot);
  return VK_SUCCESS;
}

VkResult NativeBufferSwapchain::Present(VkQueue queue, VkSemaphore semaphore,
                                        uint32_t image_index) {
  if (image_index >= states_.size()) {
    return VK_ERROR_SURFACE_LOST_KHR;
  }
  ImageState& state = states_[image_index];

  // 等待呈现信号量,由驱动导出native fence;fd所有权转交BufferQueue
  int fence_fd = -1;
  const VkResult signal_result = vk_signal_release_image_(
      queue, 1, &semaphore, state.image, &fence_fd);
  if (signal_result != VK_SUCCESS) {
    if (fence_fd >= 0) {
      close(fence_fd);
    }
    XELOGE("VulkanPresenter: Failed to signal the release of a native buffer "
           "swapchain image: {}",
           VkResultName(signal_result));
    return signal_result;
  }

  const int queue_result = anw_queue_buffer_(window_, state.buffer, fence_fd);
  if (queue_result != 0) {
    // BufferQueue未接管fd时自行关闭;缓冲留在本侧作空闲槽位
    if (fence_fd >= 0) {
      close(fence_fd);
    }
    XELOGE("VulkanPresenter: native buffer swapchain queueBuffer failed ({})",
           queue_result);
    return VK_ERROR_SURFACE_LOST_KHR;
  }
  state.dequeued = false;
  state.acquired = false;
  if (++presented_frames_ % 300 == 1) {
    XELOGI("VulkanPresenter: native buffer swapchain presented {} frame(s)",
           presented_frames_);
  }
  return VK_SUCCESS;
}

}  // namespace vulkan
}  // namespace ui
}  // namespace xe

#endif  // XE_PLATFORM_ANDROID || XE_PLATFORM_AX360E
