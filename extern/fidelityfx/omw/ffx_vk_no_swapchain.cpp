// SPDX-License-Identifier: MIT
// OpenMW: the FidelityFX frame-interpolation swapchain (sdk/src/backends/vk/FrameInterpolationSwapchain) is not
// vendored; OpenMW presents interpolated frames itself. ffxGetInterfaceVK stores this function's address in
// FfxInterface::fpSwapChainConfigureFrameGeneration, which only the (also not vendored) FSR3 wrapper component
// calls. The other swapchain entry points declared in ffx_vk.h (ffxReplaceSwapchainForFrameinterpolationVK,
// ffxGetFrameinterpolationTextureVK, ...) are intentionally left undefined: calling them fails at link time.
// Same approach as xplane-fsr3 fsr3-linux/ffx_fg_stub.cpp (MIT).
#include <FidelityFX/host/backends/vk/ffx_vk.h>

FfxErrorCode ffxSetFrameGenerationConfigToSwapchainVK(FfxFrameGenerationConfig const* config)
{
    (void)config;
    return FFX_ERROR_BACKEND_API_ERROR;
}
