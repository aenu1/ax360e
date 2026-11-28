// SPDX-License-Identifier: WTFPL
//
// Mesa系ICD(mali-panvk等)自定义驱动的加载辅助,说明见 xe_vk_mesa_icd.h。
// 与核心层 xenia/ui/vulkan/vulkan_instance.cc 共用同一套逻辑。

#include "xe_vk_mesa_icd.h"

#include <dlfcn.h>

#include <android/log.h>
#include <filesystem>
#include <string>
#include <system_error>

#define LOG_TAG "vk_mesa"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

// 应用native库目录(applicationInfo.nativeLibraryDir),由emulator_ax360e.cpp设置
extern std::string g_native_lib_dir;

namespace xe::vk_mesa {

bool IsMesaIcdName(const std::string& lib_path) {
    // 只看文件名,避免驱动所在目录名干扰
    std::string name = lib_path.substr(lib_path.find_last_of('/') + 1);
    for (char& c : name)
        if (c >= 'A' && c <= 'Z') c = c - 'A' + 'a';
    return name.find("panvk") != std::string::npos ||
           name.find("panfrost") != std::string::npos;
}

std::string ResolveDriverLibPath(const std::string& configured_path) {
    std::error_code ec;
    if (!std::filesystem::is_directory(configured_path, ec))
        return configured_path;
    std::string resolved;
    std::filesystem::recursive_directory_iterator it(configured_path, ec), end;
    while (!ec && it != end) {
        if (it->is_regular_file(ec)) {
            const std::string p = it->path().string();
            if (p.size() >= 3 && p.compare(p.size() - 3, 3, ".so") == 0) {
                if (IsMesaIcdName(p))
                    return p;
                if (resolved.empty() && p.find("vulkan") != std::string::npos)
                    resolved = p;
            }
        }
        it.increment(ec);
    }
    if (ec)
        LOGE("iterate driver dir %s failed: %s", configured_path.c_str(), ec.message().c_str());
    return resolved;
}

static void try_preload(const std::string& abs_path) {
    std::error_code ec;
    if (!std::filesystem::exists(abs_path, ec)) return;
    if (dlopen(abs_path.c_str(), RTLD_NOW | RTLD_LOCAL))
        LOGI("preload ok: %s", abs_path.c_str());
    else
        LOGE("preload failed: %s (%s)", abs_path.c_str(), dlerror());
}

void PreloadDeps(const std::string& lib_dir, const std::string& lib_name) {
    // 1) 应用自带的libhardware.so空桩(文件名libvk_hwstub.so,SONAME为libhardware.so):
    //    按绝对路径预载;native库目录未知时按文件名找(app的native库目录在classloader
    //    命名空间的搜索路径内)。不能把文件命名为libhardware.so:那是系统库名,
    //    会顶掉系统Vulkan loader与turnip等驱动要用的真库
    bool hardware_ok = false;
    if (!g_native_lib_dir.empty())
        hardware_ok = dlopen((g_native_lib_dir + "/libvk_hwstub.so").c_str(), RTLD_NOW | RTLD_LOCAL) != nullptr;
    if (!hardware_ok)
        hardware_ok = dlopen("libvk_hwstub.so", RTLD_NOW | RTLD_LOCAL) != nullptr;
    if (hardware_ok)
        LOGI("libhardware.so stub registered");
    else
        LOGE("libhardware.so stub unavailable: %s", dlerror());

    // 2) 平台libc++.so不在公共库列表:仅当其尚未加载时,拷一份到驱动目录再按绝对路径预载
    //    (已加载则驱动的DT_NEEDED直接命中,无需重复加载第二份)
    if (!dlopen("libc++.so", RTLD_NOW | RTLD_NOLOAD)) {
        std::string libcxx = lib_dir + "libc++.so";
        if (!std::filesystem::exists(libcxx)) {
            for (const char* src : {"/apex/com.android.art/lib64/libc++.so", "/system/lib64/libc++.so"}) {
                std::error_code ec;
                std::filesystem::copy_file(src, libcxx, ec);
                if (!ec) {
                    LOGI("copied %s -> %s", src, libcxx.c_str());
                    break;
                }
            }
        }
        try_preload(libcxx);
    }

    // 3) 驱动目录里的其他.so(用户随驱动放置的依赖)同样按绝对路径预载,以SONAME注册进命名空间。
    //    libc++.so除外:只由上面的步骤按"平台libc++未加载"的条件处理,避免进程里出现第二份
    std::error_code ec;
    std::filesystem::directory_iterator it(lib_dir, ec), end;
    while (!ec && it != end) {
        if (it->is_regular_file(ec)) {
            const std::string name = it->path().filename().string();
            if (name.size() > 3 && name.ends_with(".so") && name != lib_name && name != "libc++.so")
                try_preload(it->path().string());
        }
        it.increment(ec);
    }
}

void* OpenMesaIcd(const std::string& lib_path, void** gipa_out) {
    *gipa_out = nullptr;
    const size_t slash = lib_path.find_last_of('/');
    const std::string lib_dir = slash == std::string::npos ? std::string() : lib_path.substr(0, slash + 1);
    const std::string lib_name = lib_path.substr(slash + 1);

    PreloadDeps(lib_dir, lib_name);

    void* handle = dlopen(lib_path.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!handle) {
        LOGE("dlopen %s failed: %s", lib_path.c_str(), dlerror());
        return nullptr;
    }
    // Mesa驱动只导出ICD入口(无loader风格的全局vk*符号)
    *gipa_out = dlsym(handle, "vk_icdGetInstanceProcAddr");
    if (!*gipa_out) {
        LOGE("no vk_icdGetInstanceProcAddr in %s", lib_path.c_str());
        dlclose(handle);
        return nullptr;
    }
    LOGI("mesa icd driver loaded: %s", lib_path.c_str());
    return handle;
}

}  // namespace xe::vk_mesa
