// SPDX-License-Identifier: WTFPL
//
// 自定义Vulkan驱动的加载辅助(Android):Mesa系ICD(mali-panvk等)的识别与引导。
// app层(vkapi.cpp,GPU信息页)与核心层(xenia ui/vulkan/vulkan_instance.cc)共用,
// 实现见 xe_vk_mesa_icd.cpp。

#ifndef AX360E_XE_VK_MESA_ICD_H
#define AX360E_XE_VK_MESA_ICD_H

#include <string>

namespace xe::vk_mesa {

// 按文件名判断自定义驱动是否为Mesa系ICD(仅mali-panvk/panfrost)。
// turnip/freedreno不走此路径:turnip构建常链接libcutils.so等平台私有库,
// app命名空间直连dlopen解析不了,必须经adrenotools的驱动命名空间加载。
bool IsMesaIcdName(const std::string& lib_path);

// 配置的自定义驱动路径若为目录(设置列表可能把目录误存进配置),
// 递归找出其中的Vulkan驱动.so(优先Mesa命名,其次文件名含vulkan);
// 已是文件则原样返回。找不到返回空串。
std::string ResolveDriverLibPath(const std::string& configured_path);

// 预载Mesa驱动的非公共依赖(须在dlopen驱动之前调用):
//  1) libhardware.so:app命名空间无法解析系统的,预载应用自带的空桩(SONAME匹配即可)
//  2) libc++.so:平台libc++不在公共库列表,从apex/system拷贝到驱动目录后按绝对路径预载
//  3) 驱动目录里的其他.so同样按绝对路径预载,以SONAME注册进命名空间
void PreloadDeps(const std::string& lib_dir, const std::string& lib_name);

// 直接dlopen Mesa ICD。先直接加载;因缺非公共依赖失败时预载依赖后重试。
// 成功返回库句柄,并通过 gipa_out 输出 vk_icdGetInstanceProcAddr(PFN_vkGetInstanceProcAddr);
// 失败返回nullptr。
void* OpenMesaIcd(const std::string& lib_path, void** gipa_out);

}  // namespace xe::vk_mesa

#endif  // AX360E_XE_VK_MESA_ICD_H
