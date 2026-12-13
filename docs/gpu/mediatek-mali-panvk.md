# MediaTek Mali GPUs through Mesa PanVK (`mali_kbase`)

On MediaTek Dimensity devices whose vendor Mali Vulkan driver is below `metal2vulkan-runtime`'s floor — such as the **Redmi Note 12T Pro (`pearl`, MT6895 / Dimensity 8200-Ultra, Mali-G610 MC6)** — `gpu-host` can load the open-source **Mesa PanVK** Vulkan driver (`libvulkan_panfrost.so`) built against Android's `mali_kbase` kernel interface (`/dev/mali0`) via `libadrenotools` (`gpu-host --driver DIR --driver-name libvulkan_panfrost.so`).

## Why stock MediaTek Mali drivers fail the floor

1. **Vendor `r32p1` / Vulkan 1.1 drivers (MT6895 / Mali-G610 MC6)**:
   - Inspected kernel source (`drivers/gpu/mediatek/mali-valhall/gpu/arm/midgard/Makefile` and `include/uapi/gpu/arm/midgard/csf/mali_kbase_csf_ioctl.h`): the MT6895 kernel module `mali_kbase_mt6895.ko` ships DDK **`r32p1-01eac0`** with CSF UK version **`1.18`**.
   - The paired proprietary userspace driver (`vulkan.mali.so` / `libGLES_mali.so`) on `r32p1` exposes **Vulkan 1.1** (ARM's Mali DDK only added Vulkan 1.3 in `r38p1+`), so `metal2vulkan_runtime::floor::decide` rejects it immediately with `Missing::Version(..., below 1.3)`.
   - Even newer vendor Mali drivers below `r54p3` (for example `r44p1` on Mali-G615 or `r49p1` on Mali-G720/G925) frequently omit `shaderInt64`, `VK_EXT_robustness2::nullDescriptor`, `logicOp`, `dualSrcBlend`, or `shaderOutputViewportIndex`.
2. **Per-feature floor relaxation (`gpu/patches/metal2vulkan/0034-logicOp-and-dualSrcBlend-leave-the-floor.patch`)**:
   - `shaderInt64` cannot be relaxed because Metal buffers lower directly to 64-bit `bufferDeviceAddress` pointers.
   - `logicOp`, `dualSrcBlend`, and `shaderOutputViewportIndex` are now optional per-device capabilities in `floor.rs` (the `metal2vulkan` translator already rejects pipelines/shaders that use them on devices without support), complementing the five optional features previously relaxed for Mali-G715 (`robustImageAccess2`, `shaderClipDistance`, `shaderTessellationAndGeometryPointSize`, `multiViewport`, `vertexPipelineStoresAndAtomics`).

## Why PanVK on `mali_kbase` works on MT6895 / Mali-G610

`zenithblue-oss/panvk-kbase-android` (`panvk-kbase-v26.3.1`, Mesa `26.3.0-devel`) — redistributed as `panvk-kbase-v26.3.1-hidl4` on `StarlightJUE/iDroid` with `-DPANVK_GRALLOC_HIDL_MAPPER4` and [`panvk-kbase-hidl4.patch`](panvk-kbase-hidl4.patch) — provides a universal Android `libvulkan_panfrost.so` targeting `mali_kbase` (`/dev/mali0`) for Valhall v10+ CSF GPUs (including Mali-G610 `0xa8670000`) and exporting both Android `HMI` and Vulkan ICD symbols (`vk_icdGetInstanceProcAddr` et al.):

- **Zero-copy `hidl-mapper4` AFBC WSI (`panvk-kbase-hidl4.patch`)**:
  - Scans `anb->handle->data[0..numFds-1]` in `vk_android_import_anb_memory()` (MediaTek `mapper@4.0` places `gralloc_extra` metadata at `data[0]` and the DMA-BUF at `data[1]`);
  - Skips `vk_drm_syncobj_copy_payloads` on `mali_kbase` so `QueueSignalReleaseImageANDROID` exports native KCPU `sync_file` fences instead of calling DRM syncobj ioctls on `/dev/mali0`; and
  - Enables `VK_KHR_external_fence_fd`, `VK_KHR_external_semaphore_fd`, and `VK_KHR_bind_memory2` when `VK_ANDROID_native_buffer` is requested.

- **Kernel CSF uAPI 1.18 compatibility**: Verified against the MT6895 kernel headers:
  - `KBASE_IOCTL_VERSION_CHECK` (ioctl 52): `1.18`
  - `KBASE_IOCTL_CS_QUEUE_GROUP_CREATE` (ioctl 42): 32-byte layout
  - `KBASE_IOCTL_CS_TILER_HEAP_INIT` (ioctl 48): 16-byte layout
  - `KBASE_IOCTL_MEM_ALLOC` (ioctl 5): 32-byte fallback when `KBASE_IOCTL_MEM_ALLOC_EX` returns `ENOTTY`
  - `KBASE_IOCTL_MEM_IMPORT` (ioctl 22): 24-byte Arm layout
- **Vulkan capabilities**: Exposes Vulkan 1.4.363, `shaderInt64`, `bufferDeviceAddress`, `VK_EXT_robustness2` (`nullDescriptor`, `robustImageAccess2`), `VK_EXT_line_rasterization` (`bresenhamLines`), `VK_EXT_attachment_feedback_loop_layout`, `VK_EXT_rasterization_order_attachment_access`, `logicOp`, `dualSrcBlend`, `shaderOutputLayer`, `shaderOutputViewportIndex`, `1 << 20` update-after-bind descriptors, and UMA memory types covering `PRIVATE_MEMORY`, `RING_MEMORY`, and `SHARED_MEMORY`.

## How `gpu-host` and `Gpu.java` load PanVK

- `gpu/host/gpu-host.cpp` accepts `--driver-name NAME` alongside `--driver DIR`, setting `IDROID_VULKAN_DRIVER_NAME` before `dlopen`ing `libidroid_vulkan.so` (`gpu/host/vulkan_shim.c`).
- By default (`IDROID_VULKAN_DIRECT` unset or `0`), `libidroid_vulkan.so` opens Android's `libvulkan.so` through `libadrenotools` so WSI runs zero-copy AFBC presentation through PanVK's `hidl-mapper4` `VK_ANDROID_native_buffer` path, and hooks `vkCreateDevice` (`shim_create_device`) to append `VK_KHR_external_fence_fd`, `VK_KHR_external_semaphore_fd`, and `VK_KHR_bind_memory2` when `VK_KHR_swapchain` is enabled so Android 15 `libvulkan.so` populates its `vkImportFenceFdKHR` dispatch entry (`vtbl+0x738`). If `IDROID_VULKAN_DIRECT=1` is set (or `libadrenotools` fails and `IDROID_VULKAN_DIRECT` is not `0`), it falls back to direct-ICD loading via `vk_icdGetInstanceProcAddr` with `PANVK_DEBUG=wsi_no_afbc` (`cpu-linear-probe`) and filters `VK_FORMAT_B8G8R8A8_UNORM` when `VK_FORMAT_R8G8B8A8_UNORM` is present. For PanVK, `libidroid_vulkan.so` also:
  - intercepts `vkWaitSemaphores` (`VK_SEMAPHORE_WAIT_ANY_BIT`) with exponential-backoff `nanosleep` polling (50 µs to 1 ms) to avoid PanVK kbase's `sched_yield()` spin loop in `m2v-complete`;
  - masks `VkPhysicalDeviceRobustness2FeaturesEXT::nullDescriptor` to `VK_FALSE` in `vkGetPhysicalDeviceFeatures2` / `vkGetPhysicalDeviceFeatures2KHR` (overridable with `IDROID_PANVK_NULL_DESCRIPTOR=1`) while keeping `robustImageAccess2` enabled, so `metal2vulkan-runtime` uses its guarded `null_fallback` descriptors instead of PanVK Valhall `v10` null descriptors that trigger `Unhandled Page fault in AS1 at VA 0x0000000010000000` (`Group 1 CS_FAULT 0x5b`);
  - hides `VK_EXT_shader_tile_image` in `vkEnumerateDeviceExtensionProperties` (overridable with `IDROID_PANVK_TILE_IMAGE=1`) because PanVK Valhall `v10` `OpColorAttachmentReadEXT` corrupts color channels (red/black tile-flashing UI) and stalls UI rendering; and
  - hides `VK_EXT_attachment_feedback_loop_layout` and `VK_EXT_attachment_feedback_loop_dynamic_state` in `vkEnumerateDeviceExtensionProperties` (overridable with `IDROID_PANVK_FEEDBACK_LOOP=1`) so `metal2vulkan-runtime` renders via `VkRenderPass` `subpassLoad` + `VK_EXT_rasterization_order_attachment_access` on-chip tile memory instead of feedback-loop global barriers and DRAM tile flushes/reloads (preferring subpass-local tile loads on Mali TBDR).
- `app/src/dev/idroid/panel/Gpu.java` probes `Driver.SYSTEM`, `Driver.PANVK` (`libvulkan_panfrost.so`), and `Driver.TURNIP` (`libvulkan_freedreno.so`), preferring `PANVK` ahead of `TURNIP` when `/dev/mali0` is present without `/dev/kgsl-3d0`, and caching the working driver id (`"system"`, `"turnip"`, or `"panvk"`) in `files/gpu-driver`.
- When launching PanVK, `Gpu.java` passes `--env PANVK_TLS_SPARSE=0 --driver <libs> --driver-name libvulkan_panfrost.so` (`PANVK_TLS_SPARSE=0` prevents GPU page faults such as `FATAL_CS_BUS_FAULT` on Valhall `v10` GPUs with sparse `shader_present` core masks like MT6895's `0x130013`), leaves AFBC enabled by default (users can pass `--env PANVK_DEBUG=wsi_no_afbc` or `--env IDROID_VULKAN_DIRECT=1` in `files/gpu-host.args`), leaves `cameracaptured` on the GPU whenever `ISP.mediacapture` is present (host-side `refused_pipelines_` caching in `gpu-host.cpp` prevents pipeline-refusal retry storms), and passes `--refresh` up to 120 Hz on high-refresh displays.

## Known limitations

- **Occasional rendering glitches**: While Home Screen and general UI draw cleanly without device loss (`fault_seen=0`), occasional rendering glitches are still observed under `panvk-kbase-v26.3.1-hidl4` on Mali-G610 MC6.
- **Prebuilt binary hosting**: `scripts/build-gpu.sh panvk` currently downloads the pinned `libvulkan_panfrost-android-aarch64.so` from `StarlightJUE/iDroid`'s release pending upstream hosting or CI integration (or pass `PANVK=/path/to/libvulkan_panfrost.so` for a local build).
- **Test coverage**: Verified so far only on `mali_kbase` CSF `1.18` (MT6895 / Mali-G610 MC6); other MediaTek `kbase` versions and Valhall GPUs remain untested.

## Building

```sh
scripts/gpu-sources.sh
scripts/build-gpu.sh lib host panvk
scripts/build.sh
```

`scripts/build-gpu.sh panvk` fetches the pinned `panvk-kbase-v26.3.1-hidl4` `libvulkan_panfrost-android-aarch64.so` (verified by SHA-256), builds `libadrenotools` hooks and `libidroid_vulkan.so` into `build/gpu/driver/`, and writes the combined notices to `build/gpu/driver/LICENSES.txt`. You can also supply your own build via `PANVK=/path/to/libvulkan_panfrost.so` (and optional `PANVK_NOTICES=FILE`).
