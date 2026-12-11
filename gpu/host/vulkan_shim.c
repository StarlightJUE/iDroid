// SPDX-License-Identifier: GPL-3.0-or-later

// libidroid_vulkan.so: the Vulkan loader of a gpu-host given --driver DIR [--driver-name NAME]
// (gpu-host.cpp, use_driver), where the device's own driver is below metal2vulkan's floor
// (such as Adreno 740's Qualcomm driver lacking shaderInt64, or Mali drivers below Vulkan 1.3 /
// lacking shaderInt64) and DIR holds one that is not (Mesa's Turnip `libvulkan_freedreno.so` or
// Mesa PanVK-kbase `libvulkan_panfrost.so`).
//
// Its soname is libvulkan.so.1, the first name metal2vulkan's runtime opens the loader by, so
// once gpu-host has loaded it (and the library's compile helpers have it preloaded, LD_PRELOAD)
// it is the loader the runtime finds. Its one function, vkGetInstanceProcAddr, opens at its first
// call the system's own loader through libadrenotools, which has that loader take the driver in
// IDROID_VULKAN_DRIVER_DIR (IDROID_VULKAN_DRIVER_NAME, defaulting to libvulkan_freedreno.so) in
// place of the vendor's, with its hooks from IDROID_VULKAN_HOOK_DIR (the package's native library
// directory), and hands every call to it. The system's loader stays the one that presents:
// Android's swapchain is the loader's, over the driver's VK_ANDROID_native_buffer. Where
// adrenotools opens nothing, the system's loader with the vendor's driver, as without --driver.
#include <dlfcn.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <adrenotools/driver.h>

typedef void (*VoidFunction)(void);
typedef VoidFunction (*GetInstanceProcAddr)(void* instance, const char* name);

static GetInstanceProcAddr target;
static pthread_once_t once = PTHREAD_ONCE_INIT;

static void open_loader(void) {
    const char* dir = getenv("IDROID_VULKAN_DRIVER_DIR");
    const char* hooks = getenv("IDROID_VULKAN_HOOK_DIR");
    const char* name = getenv("IDROID_VULKAN_DRIVER_NAME");
    if (!name || !name[0]) name = "libvulkan_freedreno.so";
    char dir_buf[PATH_MAX];
    const char* driver_dir = dir;
    if (dir && dir[0]) {
        size_t len = strlen(dir);
        if (dir[len - 1] != '/' && len + 1 < sizeof(dir_buf)) {
            memcpy(dir_buf, dir, len);
            dir_buf[len] = '/';
            dir_buf[len + 1] = '\0';
            driver_dir = dir_buf;
        }
    }
    void* loader = NULL;
    if (driver_dir && driver_dir[0] && hooks && hooks[0])
        loader = adrenotools_open_libvulkan(RTLD_NOW, ADRENOTOOLS_DRIVER_CUSTOM, NULL, hooks,
                                            driver_dir, name, NULL, NULL);
    if (loader) {
        fprintf(stderr, "libidroid_vulkan: the driver %s%s\n", driver_dir, name);
    } else {
        fprintf(stderr, "libidroid_vulkan: no driver %s%s: the system's\n",
                driver_dir ? driver_dir : "", name);
        loader = dlopen("libvulkan.so", RTLD_NOW | RTLD_LOCAL);
    }
    if (loader) target = (GetInstanceProcAddr)dlsym(loader, "vkGetInstanceProcAddr");
}

__attribute__((visibility("default"))) VoidFunction vkGetInstanceProcAddr(void* instance,
                                                                          const char* name) {
    pthread_once(&once, open_loader);
    return target ? target(instance, name) : NULL;
}
