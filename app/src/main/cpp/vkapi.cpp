
// SPDX-License-Identifier: WTFPL
// Created by aenu on 2025/5/29.
//

#include <dlfcn.h>
#include <string>
#include <android/log.h>
#include "vkapi.h"
#include "xe_vk_mesa_icd.h"
#include "adrenotools/driver.h"

#define LOG_TAG "vkapi"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO,LOG_TAG,__VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR,LOG_TAG,__VA_ARGS__)

// 应用native库目录(applicationInfo.nativeLibraryDir):adrenotools的hook库所在目录
extern std::string g_native_lib_dir;

#define VKFN(func) PFN_##func func##_
#include "vksym.h"
#undef VKFN
namespace {
    void* lib_handle = nullptr;

    // Mesa系ICD直载模式(panvk/panfrost)
    // 此类驱动不导出loader风格的全局vk*符号,只导出vk_icdGetInstanceProcAddr,
    // vksym.h中的符号需要按 全局->实例->设备 三级逐步解析
    bool icd_mode = false;
    PFN_vkGetInstanceProcAddr icd_gipa = nullptr;

    // loader风格库(libvulkan.so/adrenotools包装):全部符号直接dlsym
    void resolve_all_dlsym() {
#define VKFN(func) func##_=reinterpret_cast<PFN_##func>(dlsym(lib_handle, #func))
#include "vksym.h"
#undef VKFN
    }

    // Mesa ICD引导:解析全局级符号(规范保证gipa(NULL,...)可解析这几个)
    void icd_bootstrap_globals() {
        vkCreateInstance_ = reinterpret_cast<PFN_vkCreateInstance>(icd_gipa(nullptr, "vkCreateInstance"));
        vkEnumerateInstanceExtensionProperties_ = reinterpret_cast<PFN_vkEnumerateInstanceExtensionProperties>(icd_gipa(nullptr, "vkEnumerateInstanceExtensionProperties"));
        vkEnumerateInstanceLayerProperties_ = reinterpret_cast<PFN_vkEnumerateInstanceLayerProperties>(icd_gipa(nullptr, "vkEnumerateInstanceLayerProperties"));
        // ICD的vk_icdGetInstanceProcAddr与loader的vkGetInstanceProcAddr语义一致
        vkGetInstanceProcAddr_ = icd_gipa;
    }

    // 丢弃当前已打开的库,符号表清空
    void reset_handle() {
        if (lib_handle)
            dlclose(lib_handle);
        lib_handle = nullptr;
        icd_mode = false;
        icd_gipa = nullptr;
#define VKFN(func) func##_=nullptr
#include "vksym.h"
#undef VKFN
    }
}

// 加载vulkan驱动库
//  is_custom=false: 系统libvulkan.so
//  is_custom=true : 自定义驱动,按驱动类型选择加载方式:
//    - Mesa系ICD(panvk/panfrost,按文件名识别):直接dlopen + vk_icdGetInstanceProcAddr引导,
//      实例级/设备级符号在创建后由vkapi_bind_instance()/vkapi_bind_device()逐步补全
//    - 其他(Adreno的turnip等):经adrenotools包装(导出loader风格符号;其驱动命名空间
//      能解析libcutils.so等平台私有库,直接dlopen会因缺依赖失败)
//  自定义驱动加载失败一律退回系统libvulkan.so,再失败则符号表保持为空(调用方需判空)
void vk_load(const char* lib_path, bool is_custom) {
    if (lib_handle) return;

    if (is_custom && xe::vk_mesa::IsMesaIcdName(lib_path)) {
        // mali(panvk)等Mesa ICD:预载非公共依赖后直接dlopen
        void* gipa = nullptr;
        lib_handle = xe::vk_mesa::OpenMesaIcd(lib_path, &gipa);
        if (lib_handle) {
            icd_gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(gipa);
            icd_mode = true;
            icd_bootstrap_globals();
            if (vkCreateInstance_) {
                LOGI("mesa icd driver: %s", lib_path);
                return;
            }
            // 入口不完整,按加载失败处理
            reset_handle();
        }
        // Mesa驱动不走adrenotools兜底:部分设备(如MTK)的系统libvulkan用legacy方式
        // 取驱动入口,而Mesa驱动只导出vk_icd*系列,adrenotools包装下vkCreateInstance会跳到空指针
    }
    else if (is_custom) {
        std::string custom_lib_path=lib_path;
        std::string custom_lib_dir=custom_lib_path.substr(0,custom_lib_path.find_last_of('/')+1);
        std::string custom_lib_name=custom_lib_path.substr(custom_lib_path.find_last_of('/')+1);
        std::string hook_dir=g_native_lib_dir+'/';

        lib_handle= adrenotools_open_libvulkan(RTLD_NOW,ADRENOTOOLS_DRIVER_CUSTOM,nullptr
                ,hook_dir.c_str()
                ,custom_lib_dir.c_str()
                ,custom_lib_name.c_str()
                ,nullptr,nullptr);
        if(lib_handle)
            LOGI("adrenotools custom driver: %s", lib_path);
        else
            LOGE("adrenotools_open_libvulkan failed for %s", lib_path);
    }

    // 系统libvulkan.so(也是自定义驱动加载失败时的兜底)
    if (!lib_handle) {
        lib_handle = dlopen("libvulkan.so", RTLD_NOW);
        if (!lib_handle) {
            LOGE("dlopen libvulkan.so failed: %s", dlerror());
            return;
        }
    }
    icd_mode = false;
    resolve_all_dlsym();
    if (!vkCreateInstance_ || !vkGetInstanceProcAddr_) {
        LOGE("no Vulkan entry points in the loaded library");
        reset_handle();
    }
}

// ICD模式下:实例创建后调用,补全实例级符号(并解析vkGetDeviceProcAddr)。
// vkDestroyInstance等实例级符号只能经实例解析(gipa(NULL)返回空)。
void vkapi_bind_instance(VkInstance instance) {
    if (!icd_mode || !instance) return;
#define VKFN(func) if(!func##_) func##_=reinterpret_cast<PFN_##func>(icd_gipa(instance,#func))
#include "vksym.h"
#undef VKFN
}

// ICD模式下:设备创建后调用,通过vkGetDeviceProcAddr补全设备级符号
void vkapi_bind_device(VkDevice device) {
    if (!icd_mode || !device) return;
    if (!vkGetDeviceProcAddr_) return;
#define VKFN(func) if(!func##_) func##_=reinterpret_cast<PFN_##func>(vkGetDeviceProcAddr_(device,#func))
#include "vksym.h"
#undef VKFN
}

void vk_unload(){
    reset_handle();
}

bool vkapi_loaded(){
    return lib_handle!=nullptr&&vkCreateInstance_!=nullptr;
}
