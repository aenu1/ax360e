
// SPDX-License-Identifier: WTFPL
// Created by aenu on 2025/5/29.
//

#ifndef APS3E_VKAPI_H
#define APS3E_VKAPI_H

#define VK_USE_PLATFORM_ANDROID_KHR
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#define VKFN(func) extern PFN_##func func##_
#include "vksym.h"
#undef VKFN

// 加载vulkan驱动库,加载方式(含失败兜底)见vkapi.cpp。
// 加载失败时符号表为空,调用方须经vkapi_loaded()判断
void vk_load(const char* lib_path,bool is_custom=false);

// 是否已成功加载到可用的驱动库
bool vkapi_loaded();

// Mesa ICD模式下:实例创建后调用,补全实例级符号
void vkapi_bind_instance(VkInstance instance);

// Mesa ICD模式下:设备创建后调用,补全设备级符号
void vkapi_bind_device(VkDevice device);

void vk_unload();

#endif //APS3E_VKAPI_H
