// SPDX-License-Identifier: WTFPL
// libhardware.so空桩
//
// 背景:mali-panvk等Mesa驱动的DT_NEEDED里有libhardware.so,但app的
// classloader-namespace无法解析/system或/vendor下的libhardware.so,
// 直接dlopen驱动会失败("library libhardware.so not found")。
// 本桩的SONAME是libhardware.so(文件名是libvk_hwstub.so,见CMakeLists的说明),
// 加载Mesa驱动前按绝对路径预载,其SONAME会注册进命名空间,驱动的该依赖即可解析。
// 驱动经hw_get_module取gralloc模块时桩返回-1(失败),驱动按无HAL模块
// 自行回退到gralloc句柄解析器(线性缓冲下工作正常)。

struct hw_module_t;  // 不透明,只需指针类型

extern "C" __attribute__((visibility("default")))
int hw_get_module(const char* /*id*/, const struct hw_module_t** /*module*/) {
    return -1;
}

extern "C" __attribute__((visibility("default")))
int hw_get_module_by_class(const char* /*class_id*/, const char* /*inst*/,
                           const struct hw_module_t** /*module*/) {
    return -1;
}
