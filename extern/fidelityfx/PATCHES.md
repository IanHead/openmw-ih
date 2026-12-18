# AMD FidelityFX SDK v1.1.4 (FSR 3.1) for the OpenMW Vulkan renderer

This directory vendors part of the **AMD FidelityFX SDK v1.1.4**: the FSR 3.1 upscaler, frame
interpolation, optical flow, the Vulkan backend and shared host code. It builds with GCC on Linux as the static
library `openmw_ffx` (`CMakeLists.txt`). It is only configured when both `OPENMW_BUILD_VULKAN_RENDERER` and
`OPENMW_BUILD_FSR` are ON (`extern/CMakeLists.txt`).

- Upstream: <https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK>, tag `v1.1.4`, commit `c6efa6b`
  ("AMD FidelityFX SDK 1.1.4"). v1.1.4 is the last release with a Vulkan backend and GLSL shaders; SDK 2.x is
  DX12-only.
- Effect versions: FSR3 upscaler 3.1.5 (3.1.4 + the RCAS backport below), frame interpolation 1.1.3, optical
  flow 1.1.2.
- Every change to AMD's files is listed below. `patches/sdk-v1.1.4-openmw.diff` is the complete diff of the
  vendored `sdk/` tree against pristine v1.1.4, with line endings normalised to LF.

## Licences

| Source | Licence | File |
|---|---|---|
| AMD FidelityFX SDK v1.1.4 (everything under `sdk/`) | MIT, Copyright (C) 2024 Advanced Micro Devices, Inc. | `sdk/LICENSE.txt` (verbatim from upstream); notices kept in every source file |
| xplane-fsr3 by JonathanOrr, <https://github.com/JonathanOrr/xplane-fsr3>, commit `fa51577`: `fsr3-linux/patches/*.patch`, `fsr3-linux/ffx_linux_compat.h`, the idea for `ffx_fg_stub.cpp` | MIT, Copyright (c) 2026 JonathanOrr | `LICENSE.xplane-fsr3.txt` |
| FidelityFX-SDK-Linux by ychwch, <https://github.com/ychwch/FidelityFX-SDK-Linux>, commit `2c90b7f` (fork of v1.1.4): Vulkan runtime fixes and `sdk/tools/binary_store/ffx_sc_native.py` | MIT, the same terms as AMD's (the fork states its changes are contributed under the upstream MIT licence, with no separate copyright line) | `sdk/LICENSE.txt` |
| OpenMW additions (`omw/ffx_vk_no_swapchain.cpp`, `tools/ffx_gen_permutations.py`, the changes marked "OpenMW") | MIT, to match the SDK | — |

FidelityFX is a trademark of Advanced Micro Devices, Inc. This vendored copy is not endorsed by AMD.

## What is vendored

| Path | Contents |
|---|---|
| `sdk/LICENSE.txt` | AMD's licence |
| `sdk/include/FidelityFX/host/` | `ffx_types.h ffx_error.h ffx_interface.h ffx_message.h ffx_assert.h ffx_util.h ffx_fsr3upscaler.h ffx_frameinterpolation.h ffx_opticalflow.h backends/vk/ffx_vk.h` |
| `sdk/include/FidelityFX/gpu/` | core headers (`ffx_core*.h` except `ffx_core_hlsl.h`, `ffx_common_types.h`) and `fsr3upscaler/ frameinterpolation/ opticalflow/` (GLSL callbacks), `fsr1/ffx_fsr1.h` (RCAS), `spd/ffx_spd.h`. The C++ host code includes `fsr3upscaler/ffx_fsr3upscaler_callbacks_hlsl.h` and `opticalflow/ffx_opticalflow_callbacks_hlsl.h`, so those two are kept. |
| `sdk/src/backends/vk/` | `ffx_vk.cpp` and the GLSL pass shaders `shaders/{fsr3upscaler,frameinterpolation,opticalflow}/*.glsl` |
| `sdk/src/backends/shared/` | `ffx_shader_blobs.{h,cpp}` and the fsr3upscaler / frameinterpolation / opticalflow blob accessors |
| `sdk/src/components/` | `fsr3upscaler/ frameinterpolation/ opticalflow/` |
| `sdk/src/shared/` | assert, message, breadcrumbs list, object management |
| `omw/` | OpenMW glue: `ffx_linux_compat.h` (force-included), `ffx_vk_no_swapchain.cpp` |
| `tools/ffx_gen_permutations.py` | build-time shader permutation generator (replaces `FidelityFX_SC.exe`) |

**Not vendored:**
- `sdk/src/backends/vk/FrameInterpolationSwapchain*`: OpenMW presents interpolated frames itself. The
  swapchain functions declared in `ffx_vk.h` (`ffxReplaceSwapchainForFrameinterpolationVK`,
  `ffxGetFrameinterpolationTextureVK`, ...) are not defined, so calling one fails at link time.
  `ffxSetFrameGenerationConfigToSwapchainVK` gets a stub that returns `FFX_ERROR_BACKEND_API_ERROR`, because
  `ffxGetInterfaceVK` takes its address.
- The `fsr3` wrapper component (`ffx_fsr3.cpp`, which needs the swapchain), the DX12 backend, every other
  effect, the Cauldron samples, `FidelityFX_SC.exe` and other Windows tools, the HLSL shaders, and the upstream
  CMake files.

29 upstream files had CRLF line endings; all vendored files are LF, as is the rest of the repository.

## Changes to AMD's sources

| # | File(s) | Change | Provenance |
|---|---|---|---|
| 1 | `host/ffx_types.h` | `FFX_SDK_DEFAULT_CONTEXT_SIZE` can be overridden (`#ifndef`), and defaults to `1024*256` uint32s (1 MiB) on non-Windows. `wchar_t` is 4 bytes on Linux, so the private contexts outgrow the Windows-sized public blobs (measured: the private upscaler context is 837,848 bytes against 524,288). The new default sits in the header, so every consumer sees it without a compile definition. Each component's `FFX_STATIC_ASSERT(sizeof(public) >= sizeof(private))` passes. | xplane-fsr3 `fidelityfx-sdk-v1.1.4-linux.patch` (override); the non-Windows default is OpenMW's, with the same value as ychwch and xplane |
| 2 | `src/backends/vk/ffx_vk.cpp` | Scratch-buffer sub-arrays aligned to 64 bytes instead of 4, plus base-pointer alignment. GCC stores to these structs with `movaps`, which segfaults on an 8-byte-aligned address. | xplane-fsr3 linux patch (ychwch has an equivalent `alignas(32)` fix) |
| 3 | `ffx_vk.cpp` | Descriptor pool: each type now gets `contexts*passes*10*4*16` descriptors instead of `...*512*...`, which took 125 MiB of GPU heap. `poolSizeCount` was 5 for a 6-entry array, which dropped `STORAGE_BUFFER`. The 16-per-set assumption was re-measured with FI/OF included: the per-set maxima across all generated blobs are 12 storage images (FI game-vector-field inpainting pyramid), 9 sampled images, 2 UBOs, 1 sampler, 1 SSBO SRV and 1 SSBO UAV. | xplane-fsr3 linux patch (`poolSizeCount` also fixed by ychwch) |
| 4 | `ffx_vk.cpp` `findMemoryTypeIndex` | Falls back to a host-visible device-local type when no device-local-only type exists. Unified-memory devices (iGPUs, Lavapipe) found nothing before. | xplane-fsr3 linux patch |
| 5 | `ffx_vk.cpp` `findMemoryTypeIndex` | Skips `DEVICE_COHERENT_BIT_AMD` memory types unless they are requested. They need the `deviceCoherentMemory` feature, and the selection loop keeps the *last* match, which on AMD is such a type. | ychwch |
| 6 | `ffx_vk.cpp` | Dynamic image-view ring is `FFX_VK_VIEW_QUEUED_FRAMES = 2*FFX_MAX_QUEUED_FRAMES` slots. Frame interpolation unregisters resources twice per frame (prepare and dispatch), so the 4-slot ring destroyed views that in-flight command buffers still used. Scratch size, view indexing and `bindlessBase` were updated to match. | ychwch |
| 7 | `host/ffx_util.h` | `#include <bit>` in C++20 builds (`std::popcount`). Required: OpenMW compiles consumers as C++20. | ychwch |
| 8 | `gpu/fsr1/ffx_fsr1.h`, `host/ffx_fsr3upscaler.h` | FSR 3.1.5 backport: the RCAS lower-limiter fix ("possible negative rcas output", from AMD SDK 2.0's FSR 3.1.5) in the fp32, fp16 and packed-fp16 variants. `FFX_FSR3UPSCALER_VERSION_PATCH` is now 5. | xplane-fsr3 `fsr-3.1.5-backport.patch` |
| 9 | `src/components/fsr3upscaler/ffx_fsr3upscaler.cpp` | `useLut = false` always: the analytic ("reference") Lanczos is used for history reprojection. Built with glslang, the `REPROJECT_USE_LANCZOS_TYPE=1` (LUT) permutations miscompile: the history resample becomes a strong low-pass, and ychwch measured the converged output losing about 60% of its edge energy. They also alias at build time (see Shaders), so they cannot be selected. Upstream only picks LUT when the reported wave-lane range is 32..64; with the default feature filter (#10) it is never picked anyway. | ychwch (unconditional here, not just `#ifndef _WIN32`) |
| 10 | `host/backends/vk/ffx_vk.h`, `ffx_vk.cpp` | New `FfxVkEnabledFeaturesOMW` and `ffxSetEnabledFeaturesVKOMW()`. `GetDeviceCapabilitiesVK` reported what the GPU *supports*, and the effects choose fp16 permutations, wave64 (`requiredSubgroupSize`), AMD coherent memory and sync2/buffer markers from that. Inside a host that did not enable those features this is invalid usage. Detected support is now ANDed with what the host declares, and the default is all false (fp32 shaders, no subgroup-size control). Verified on Lavapipe: declaring fp16 without enabling it gives `shaderInt16` validation errors from the 16-bit modules; the default gives none. | OpenMW (same idea as xplane's `--wrap` host shim, without the link tricks) |
| 11 | `ffx_vk.cpp` | `vkGetBufferMemoryRequirements2KHR` falls back to the core 1.1 `vkGetBufferMemoryRequirements2`. The KHR alias is NULL unless `VK_KHR_get_memory_requirements2` is enabled on the device, but the breadcrumbs setup in `CreateBackendContextVK` calls it whenever the GPU merely lists `VK_KHR_dedicated_allocation`. Before this, the first context creation segfaulted on Lavapipe. | OpenMW (found by the runtime test) |
| 12 | `gpu/fsr3upscaler/ffx_fsr3upscaler_callbacks_glsl.h` | `rw_luma_history` was declared `rgba8`, but the host creates it as `R16G16B16A16_FLOAT` and HLSL declares an untyped `float4`. A mismatched Format operand is undefined behaviour (validation-layer warning). It is now `rgba16f`. | OpenMW (found by the validation layer) |
| 13 | `host/backends/vk/ffx_vk.h`, `ffx_vk.cpp` | New `ffxSetPipelineCacheVKOMW(VkPipelineCache)`, in the style of #10: a process-global cache that `CreatePipelineVK` passes to its single `vkCreateComputePipelines` call (upstream passes `nullptr`). The host sets its own persistent, internally synchronized pipeline cache before creating contexts, so FSR, frame interpolation and optical flow pipelines are saved with the renderer's other pipelines, and a warm start skips their driver compiles. The default stays `VK_NULL_HANDLE`, which is upstream behaviour. | OpenMW |

**Case-sensitive includes:** no fix was needed in this subset. ychwch's `FidelityFx` → `FidelityFX` fixes
are in files that are not vendored, and the build runs on a case-sensitive filesystem.

**Not taken from ychwch:**
- The volk/`vkGetInstanceProcAddr` plumbing, the extra `VkDeviceContext` fields and the cached physical-device
  properties: `openmw-renderer-vulkan` links `libvulkan` directly and does not use volk.
- Disabling breadcrumbs.
- The shared-library / `-Bsymbolic` build.
- The `FFX_DIAG_PASSES` logging.
- Binding a 1x1 RGBA8 dummy image to null descriptors: a format-mismatched storage view is undefined itself.
  Callers must pass every required resource (see below).

## Build glue

- `omw/ffx_linux_compat.h` (xplane-fsr3, verbatim apart from the header comment) is force-included for GCC and
  Clang. It supplies `_countof`, `wcscpy_s`, `strcpy_s`, `wcsncpy_s`, `sprintf_s`, `swprintf_s` and missing
  standard headers. AMD's sources are compiled with `-w`, C++17, PIC and hidden visibility; `FFX_API` expands
  to nothing, so a module that links `openmw_ffx` exports no FFX symbols.
- `ConvertUTF8ToUTF16` and its counterpart still use the deprecated `std::wstring_convert`, which libstdc++
  still provides in C++17.

## Shaders (build time)

`tools/ffx_gen_permutations.py` (Python 3) runs `glslangValidator` (`find_program`). It writes the
`<pass>[_wave64][_16bit]_permutations.h` headers that the blob accessors include, in the layout of
`FidelityFX_SC.exe`. It needs no Windows tools and no network. It is adapted from ychwch's
`ffx_sc_native.py`, including its SPIR-V reflection: a storage buffer whose block has a `NonWritable` member
is an SRV, so FI's `r_counters` binds. Per pass:

- Arguments match upstream's `CMakeCompile*Shaders.txt` and `CMakeShaders*.txt`: `--target-env vulkan1.2 -S
  comp -Os -DFFX_GPU=1 -DFFX_GLSL=1`, the same fixed defines, the same permutation options in the same key-bit
  order, and `-DFFX_HALF=0/1`.
- Each permutation is preprocessed (`glslangValidator -E`), and only distinct preprocessed sources are
  compiled. The SPIR-V is then deduplicated by MD5, as `FidelityFX_SC.exe` does.
- **wave64** headers alias the wave32 tables. For GLSL, upstream compiles both with identical arguments; the
  wave size is a pipeline-creation property. On Vulkan the effects never request wave64 anyway: the backend
  reports shader model 5.1, so `canForceWave64` is false.
- **16-bit**: real `FFX_HALF=1` permutations are compiled only for the four upscaler passes whose 16-bit
  tables the blob accessor can select: accumulate, autogen_reactive, prepare_reactivity and shading_change.
  RCAS's 16-bit table is Xbox-only. For every other pass, including all FI and OF passes, whose accessors
  never read the 16-bit tables, the 16-bit headers alias the fp32 ones.
- **Lanczos:** `FFX_FSR3UPSCALER_OPTION_REPROJECT_USE_LANCZOS_TYPE=1` (LUT) aliases to `=0` (analytic
  reference). See #9. `UPSAMPLE_USE_LANCZOS_TYPE=2` (approximation) is upstream's fixed setting and is kept.

Result with glslang 16.7.0: 28 passes give 66 unique SPIR-V blobs (1.22 MB), about 7 MB of headers in the
build tree. A clean `openmw_ffx` build takes about 20 s at `-j6` on the Arch toolchain image, shaders included.
`FFX_SHADER_JOBS` (default 1) sets how many glslang processes each generator command may run.

SPIR-V capabilities used: fp32 modules use `Shader GroupNonUniform GroupNonUniformArithmetic
GroupNonUniformQuad ImageQuery StorageImageExtendedFormats StorageImageReadWithoutFormat
StorageImageWriteWithoutFormat`; 16-bit modules add `Float16 Int16`. The SPIR-V version is 1.5 (Vulkan 1.2
target).

## Updating

Re-copy the listed paths from a new SDK checkout, normalise to LF, apply
`patches/sdk-v1.1.4-openmw.diff`, rebuild, and run a Vulkan runtime test with the validation layer.
