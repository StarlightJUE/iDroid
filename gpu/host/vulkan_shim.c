// SPDX-License-Identifier: GPL-3.0-or-later

// libidroid_vulkan.so: the Vulkan loader of a gpu-host given --driver DIR [--driver-name NAME]
// (gpu-host.cpp, use_driver), where the device's own driver is below metal2vulkan's floor
// (such as Adreno 740's Qualcomm driver lacking shaderInt64, or Mali drivers below Vulkan 1.3 /
// lacking shaderInt64) and DIR holds one that is not (Mesa's Turnip `libvulkan_freedreno.so` or
// Mesa PanVK-kbase `libvulkan_panfrost.so`).
//
// Its soname is libvulkan.so.1, the first name metal2vulkan's runtime opens the loader by, so
// once gpu-host has loaded it (and the library's compile helpers have it preloaded, LD_PRELOAD)
// it is the loader the runtime finds. Its exported symbol, vkGetInstanceProcAddr, opens at its
// first call either:
// - direct ICD mode (default when the driver name contains "panfrost", or when
//   IDROID_VULKAN_DIRECT=1): dlopen DIR/NAME directly and forward via vk_icdGetInstanceProcAddr
//   so PanVK's own VK_KHR_android_surface / AHB swapchain (cpu-linear-probe fallback) runs without
//   Android's /system/lib64/libvulkan.so or HIDL mapper@4.0, filtering VK_FORMAT_B8G8R8A8_UNORM out
//   when VK_FORMAT_R8G8B8A8_UNORM is present (matching PanVK's RGBA8888 AHB allocations); or
// - loader-shim mode (Turnip, or IDROID_VULKAN_DIRECT=0): open Android's system loader through
//   libadrenotools so the system loader presents over the driver's VK_ANDROID_native_buffer.
// For PanVK (`panfrost`), it also wraps `vkGetDeviceProcAddr` / `vkWaitSemaphores`
// (`vkWaitSemaphoresKHR`) so `VK_SEMAPHORE_WAIT_ANY_BIT` waits use short exponential-backoff
// `nanosleep` polling instead of PanVK kbase's tight `sched_yield()` loop, masks
// `VkPhysicalDeviceRobustness2FeaturesEXT::nullDescriptor` to `VK_FALSE` in
// `vkGetPhysicalDeviceFeatures2` / `vkGetPhysicalDeviceFeatures2KHR` (unless
// `IDROID_PANVK_NULL_DESCRIPTOR=1`) so `metal2vulkan-runtime` uses its guarded `null_fallback`
// descriptors instead of PanVK Valhall `v10` null descriptors that fault at VA
// `0x0000000010000000` (`Group 1 CS_FAULT 0x5b`), while keeping `robustImageAccess2` enabled,
// and filters `vkEnumerateDeviceExtensionProperties` to hide:
// - `VK_EXT_shader_tile_image` (unless `IDROID_PANVK_TILE_IMAGE=1`), whose
//   `OpColorAttachmentReadEXT` on PanVK Valhall `v10` corrupts color channels and stalls UI; and
// - `VK_EXT_attachment_feedback_loop_layout` / `VK_EXT_attachment_feedback_loop_dynamic_state`
//   (unless `IDROID_PANVK_FEEDBACK_LOOP=1`), so without tile image `metal2vulkan-runtime` uses
//   `VkRenderPass` `subpassLoad` + `VK_EXT_rasterization_order_attachment_access` on-chip tile
//   memory instead of feedback-loop global barriers and DRAM tile flushes/reloads.
// Where custom loading fails, it falls back to the system's libvulkan.so.
#define _POSIX_C_SOURCE 200809L

#include <dlfcn.h>
#include <limits.h>
#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <adrenotools/driver.h>

typedef void (*VoidFunction)(void);
typedef VoidFunction (*GetInstanceProcAddr)(void* instance, const char* name);
typedef VoidFunction (*GetDeviceProcAddr)(void* device, const char* name);

typedef struct {
    uint32_t format;
    uint32_t color_space;
} SurfaceFormat;

typedef struct {
    char extensionName[256];
    uint32_t specVersion;
} ExtensionProperties;

typedef struct {
    int32_t sType;
    const void* pNext;
    uint32_t flags;
    uint32_t semaphoreCount;
    const uint64_t* pSemaphores;
    const uint64_t* pValues;
} SemaphoreWaitInfo;

typedef struct VkChainOut {
    int32_t sType;
    struct VkChainOut* pNext;
} VkChainOut;

typedef struct {
    int32_t sType;
    void* pNext;
} PhysicalDeviceFeatures2Header;

typedef struct {
    int32_t sType;
    void* pNext;
    uint32_t robustBufferAccess2;
    uint32_t robustImageAccess2;
    uint32_t nullDescriptor;
} Robustness2FeaturesEXT;

typedef int32_t (*GetSurfaceFormatsKHR)(void* phys, uint64_t surface, uint32_t* count,
                                        SurfaceFormat* formats);
typedef int32_t (*EnumerateDeviceExtensionProperties)(void* phys, const char* layer_name,
                                                      uint32_t* count, ExtensionProperties* props);
typedef int32_t (*WaitSemaphores)(void* device, const SemaphoreWaitInfo* info, uint64_t timeout);
typedef void (*GetPhysicalDeviceFeatures2)(void* phys, PhysicalDeviceFeatures2Header* features);

enum {
    kVkSuccess = 0,
    kVkTimeout = 2,
    kVkIncomplete = 5,
    kVkErrorOutOfHostMemory = -1,
    kVkErrorUnknown = -13,
    kVkSemaphoreWaitAnyBit = 1u,
    kVkFormatR8G8B8A8Unorm = 37u,
    kVkFormatB8G8R8A8Unorm = 44u,
    kVkStructureTypePhysicalDeviceRobustness2FeaturesExt = 1000286000,
};

_Static_assert(sizeof(ExtensionProperties) == 260,
               "ExtensionProperties size must match VkExtensionProperties");
_Static_assert(offsetof(ExtensionProperties, specVersion) == 256,
               "ExtensionProperties.specVersion offset must match VkExtensionProperties");
_Static_assert(offsetof(PhysicalDeviceFeatures2Header, pNext) == 8,
               "PhysicalDeviceFeatures2Header.pNext offset must match Vulkan ABI");
_Static_assert(offsetof(Robustness2FeaturesEXT, pNext) == 8,
               "Robustness2FeaturesEXT.pNext offset must match Vulkan ABI");
_Static_assert(offsetof(Robustness2FeaturesEXT, nullDescriptor) == 24,
               "Robustness2FeaturesEXT.nullDescriptor offset must match Vulkan ABI");

static GetInstanceProcAddr target;
static GetDeviceProcAddr real_get_device_proc_addr;
static GetSurfaceFormatsKHR real_get_surface_formats;
static EnumerateDeviceExtensionProperties real_enumerate_device_extension_properties;
static WaitSemaphores real_wait_semaphores;
static GetPhysicalDeviceFeatures2 real_get_physical_device_features2;
static GetPhysicalDeviceFeatures2 real_get_physical_device_features2_khr;
static bool direct_icd;
static bool panfrost_driver;
static bool panfrost_keep_null_descriptor;
static bool panfrost_keep_tile_image;
static bool panfrost_keep_feedback_loop;
static pthread_once_t once = PTHREAD_ONCE_INIT;

static uint64_t monotonic_ns(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static int32_t shim_wait_semaphores(void* device, const SemaphoreWaitInfo* info,
                                    uint64_t timeout) {
    WaitSemaphores real = __atomic_load_n(&real_wait_semaphores, __ATOMIC_ACQUIRE);
    if (!real) return kVkErrorUnknown;
    if (!info || timeout == 0 || (info->flags & kVkSemaphoreWaitAnyBit) == 0) {
        return real(device, info, timeout);
    }
    if (info->semaphoreCount <= 1) {
        SemaphoreWaitInfo one = *info;
        one.flags &= ~kVkSemaphoreWaitAnyBit;
        return real(device, &one, timeout);
    }

    uint64_t start = monotonic_ns();
    uint64_t deadline = (timeout > UINT64_MAX - start) ? UINT64_MAX : start + timeout;
    uint64_t sleep_ns = 50000ull;
    for (;;) {
        int32_t r = real(device, info, 0);
        if (r != kVkTimeout) return r;
        uint64_t now = monotonic_ns();
        if (now >= deadline) return kVkTimeout;
        uint64_t rem = deadline - now;
        uint64_t wait_ns = sleep_ns < rem ? sleep_ns : rem;
        struct timespec req = {
            (time_t)(wait_ns / 1000000000ull),
            (long)(wait_ns % 1000000000ull),
        };
        nanosleep(&req, NULL);
        if (sleep_ns < 1000000ull) {
            sleep_ns *= 2;
            if (sleep_ns > 1000000ull) sleep_ns = 1000000ull;
        }
    }
}

static VoidFunction shim_get_device_proc_addr(void* device, const char* name) {
    GetDeviceProcAddr real_gdpa = __atomic_load_n(&real_get_device_proc_addr, __ATOMIC_ACQUIRE);
    if (!real_gdpa) return NULL;
    if (name && strcmp(name, "vkGetDeviceProcAddr") == 0)
        return (VoidFunction)shim_get_device_proc_addr;
    if (panfrost_driver && name &&
        (strcmp(name, "vkWaitSemaphores") == 0 || strcmp(name, "vkWaitSemaphoresKHR") == 0)) {
        WaitSemaphores fn = (WaitSemaphores)real_gdpa(device, name);
        if (fn) {
            __atomic_store_n(&real_wait_semaphores, fn, __ATOMIC_RELEASE);
            return (VoidFunction)shim_wait_semaphores;
        }
    }
    return real_gdpa(device, name);
}

static int32_t shim_get_surface_formats(void* phys, uint64_t surface, uint32_t* count,
                                        SurfaceFormat* formats) {
    GetSurfaceFormatsKHR real = __atomic_load_n(&real_get_surface_formats, __ATOMIC_ACQUIRE);
    if (!real || !count) return kVkErrorUnknown;

    uint32_t total = 0;
    int32_t r = real(phys, surface, &total, NULL);
    if (r < 0) return r;
    if (total == 0) {
        *count = 0;
        return r;
    }

    SurfaceFormat stack_buf[32];
    SurfaceFormat* buf = stack_buf;
    if (total > 32) {
        buf = (SurfaceFormat*)malloc((size_t)total * sizeof(*buf));
        if (!buf) return kVkErrorOutOfHostMemory;
    }

    r = real(phys, surface, &total, buf);
    if (r < 0) {
        if (buf != stack_buf) free(buf);
        return r;
    }

    bool has_rgba8 = false;
    for (uint32_t i = 0; i < total; ++i) {
        if (buf[i].format == kVkFormatR8G8B8A8Unorm) {
            has_rgba8 = true;
            break;
        }
    }

    uint32_t kept = 0;
    for (uint32_t i = 0; i < total; ++i) {
        if (has_rgba8 && buf[i].format == kVkFormatB8G8R8A8Unorm) continue;
        buf[kept++] = buf[i];
    }

    if (!formats) {
        *count = kept;
        if (buf != stack_buf) free(buf);
        return kVkSuccess;
    }

    uint32_t n = *count < kept ? *count : kept;
    if (n > 0) memcpy(formats, buf, (size_t)n * sizeof(*buf));
    *count = n;
    if (buf != stack_buf) free(buf);
    return n < kept ? kVkIncomplete : kVkSuccess;
}

static bool should_hide_panfrost_extension(const char* ext) {
    if (!panfrost_keep_tile_image && strcmp(ext, "VK_EXT_shader_tile_image") == 0) return true;
    if (!panfrost_keep_feedback_loop &&
        (strcmp(ext, "VK_EXT_attachment_feedback_loop_layout") == 0 ||
         strcmp(ext, "VK_EXT_attachment_feedback_loop_dynamic_state") == 0)) {
        return true;
    }
    return false;
}

static int32_t shim_enumerate_device_extension_properties(void* phys, const char* layer_name,
                                                        uint32_t* count,
                                                        ExtensionProperties* props) {
    EnumerateDeviceExtensionProperties real =
        __atomic_load_n(&real_enumerate_device_extension_properties, __ATOMIC_ACQUIRE);
    if (!real) return kVkErrorUnknown;
    if (layer_name != NULL || (panfrost_keep_tile_image && panfrost_keep_feedback_loop)) {
        return real(phys, layer_name, count, props);
    }
    if (!count) return kVkErrorUnknown;

    uint32_t total = 0;
    int32_t r = real(phys, NULL, &total, NULL);
    if (r < 0) return r;
    if (total == 0) {
        *count = 0;
        return r;
    }

    ExtensionProperties* buf = (ExtensionProperties*)malloc((size_t)total * sizeof(*buf));
    if (!buf) return kVkErrorOutOfHostMemory;

    r = real(phys, NULL, &total, buf);
    if (r < 0) {
        free(buf);
        return r;
    }

    uint32_t kept = 0;
    for (uint32_t i = 0; i < total; ++i) {
        if (should_hide_panfrost_extension(buf[i].extensionName)) continue;
        buf[kept++] = buf[i];
    }

    if (!props) {
        *count = kept;
        free(buf);
        return kVkSuccess;
    }

    uint32_t n = *count < kept ? *count : kept;
    if (n > 0) memcpy(props, buf, (size_t)n * sizeof(*buf));
    *count = n;
    free(buf);
    return n < kept ? kVkIncomplete : kVkSuccess;
}

static void mask_panfrost_features2(PhysicalDeviceFeatures2Header* features) {
    if (!features || panfrost_keep_null_descriptor) return;
    for (VkChainOut* s = (VkChainOut*)features->pNext; s; s = s->pNext) {
        if (s->sType == kVkStructureTypePhysicalDeviceRobustness2FeaturesExt) {
            ((Robustness2FeaturesEXT*)s)->nullDescriptor = 0;
        }
    }
}

static void shim_get_physical_device_features2(void* phys,
                                               PhysicalDeviceFeatures2Header* features) {
    GetPhysicalDeviceFeatures2 real =
        __atomic_load_n(&real_get_physical_device_features2, __ATOMIC_ACQUIRE);
    if (!real) return;
    real(phys, features);
    mask_panfrost_features2(features);
}

static void shim_get_physical_device_features2_khr(void* phys,
                                                   PhysicalDeviceFeatures2Header* features) {
    GetPhysicalDeviceFeatures2 real =
        __atomic_load_n(&real_get_physical_device_features2_khr, __ATOMIC_ACQUIRE);
    if (!real) return;
    real(phys, features);
    mask_panfrost_features2(features);
}

static void open_loader(void) {
    const char* dir = getenv("IDROID_VULKAN_DRIVER_DIR");
    const char* hooks = getenv("IDROID_VULKAN_HOOK_DIR");
    const char* name = getenv("IDROID_VULKAN_DRIVER_NAME");
    const char* direct_env = getenv("IDROID_VULKAN_DIRECT");
    const char* keep_null_env = getenv("IDROID_PANVK_NULL_DESCRIPTOR");
    const char* keep_tile_env = getenv("IDROID_PANVK_TILE_IMAGE");
    const char* keep_fb_env = getenv("IDROID_PANVK_FEEDBACK_LOOP");
    if (!name || !name[0]) name = "libvulkan_freedreno.so";
    panfrost_driver = strstr(name, "panfrost") != NULL;
    panfrost_keep_null_descriptor = keep_null_env && keep_null_env[0] == '1';
    panfrost_keep_tile_image = keep_tile_env && keep_tile_env[0] == '1';
    panfrost_keep_feedback_loop = keep_fb_env && keep_fb_env[0] == '1';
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

    bool want_direct = (direct_env && direct_env[0] == '1') ||
                       (!(direct_env && direct_env[0] == '0') && strstr(name, "panfrost") != NULL);
    if (want_direct && driver_dir && driver_dir[0]) {
        char full_path[PATH_MAX];
        int written = snprintf(full_path, sizeof(full_path), "%s%s", driver_dir, name);
        if (written > 0 && (size_t)written < sizeof(full_path)) {
            void* icd = dlopen(full_path, RTLD_NOW | RTLD_LOCAL);
            if (icd) {
                GetInstanceProcAddr gipa =
                    (GetInstanceProcAddr)dlsym(icd, "vk_icdGetInstanceProcAddr");
                if (!gipa) gipa = (GetInstanceProcAddr)dlsym(icd, "vkGetInstanceProcAddr");
                if (gipa) {
                    target = gipa;
                    direct_icd = true;
                    fprintf(stderr, "libidroid_vulkan: direct ICD %s\n", full_path);
                    return;
                }
                fprintf(stderr, "libidroid_vulkan: %s lacks vk_icdGetInstanceProcAddr\n",
                        full_path);
            } else {
                const char* err = dlerror();
                fprintf(stderr, "libidroid_vulkan: dlopen %s failed: %s\n", full_path,
                        err ? err : "?");
            }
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
    if (name && strcmp(name, "vkGetInstanceProcAddr") == 0)
        return (VoidFunction)vkGetInstanceProcAddr;
    if (!target) return NULL;
    if (direct_icd && instance && name &&
        strcmp(name, "vkGetPhysicalDeviceSurfaceFormatsKHR") == 0) {
        GetSurfaceFormatsKHR fn = (GetSurfaceFormatsKHR)target(instance, name);
        if (fn) {
            __atomic_store_n(&real_get_surface_formats, fn, __ATOMIC_RELEASE);
            return (VoidFunction)shim_get_surface_formats;
        }
    }
    if (panfrost_driver && instance && name) {
        if (strcmp(name, "vkGetDeviceProcAddr") == 0) {
            GetDeviceProcAddr fn = (GetDeviceProcAddr)target(instance, name);
            if (fn) {
                __atomic_store_n(&real_get_device_proc_addr, fn, __ATOMIC_RELEASE);
                return (VoidFunction)shim_get_device_proc_addr;
            }
        } else if (strcmp(name, "vkWaitSemaphores") == 0 ||
                   strcmp(name, "vkWaitSemaphoresKHR") == 0) {
            WaitSemaphores fn = (WaitSemaphores)target(instance, name);
            if (fn) {
                __atomic_store_n(&real_wait_semaphores, fn, __ATOMIC_RELEASE);
                return (VoidFunction)shim_wait_semaphores;
            }
        } else if (!panfrost_keep_null_descriptor &&
                   strcmp(name, "vkGetPhysicalDeviceFeatures2") == 0) {
            GetPhysicalDeviceFeatures2 fn = (GetPhysicalDeviceFeatures2)target(instance, name);
            if (fn) {
                __atomic_store_n(&real_get_physical_device_features2, fn, __ATOMIC_RELEASE);
                return (VoidFunction)shim_get_physical_device_features2;
            }
        } else if (!panfrost_keep_null_descriptor &&
                   strcmp(name, "vkGetPhysicalDeviceFeatures2KHR") == 0) {
            GetPhysicalDeviceFeatures2 fn = (GetPhysicalDeviceFeatures2)target(instance, name);
            if (fn) {
                __atomic_store_n(&real_get_physical_device_features2_khr, fn, __ATOMIC_RELEASE);
                return (VoidFunction)shim_get_physical_device_features2_khr;
            }
        } else if ((!panfrost_keep_tile_image || !panfrost_keep_feedback_loop) &&
                   strcmp(name, "vkEnumerateDeviceExtensionProperties") == 0) {
            EnumerateDeviceExtensionProperties fn =
                (EnumerateDeviceExtensionProperties)target(instance, name);
            if (fn) {
                __atomic_store_n(&real_enumerate_device_extension_properties, fn, __ATOMIC_RELEASE);
                return (VoidFunction)shim_enumerate_device_extension_properties;
            }
        }
    }
    return target(instance, name);
}
