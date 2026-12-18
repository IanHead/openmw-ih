#ifndef OPENMW_COMPONENTS_SETTINGS_CATEGORIES_VIDEO_H
#define OPENMW_COMPONENTS_SETTINGS_CATEGORIES_VIDEO_H

#include <components/sdlutil/vsyncmode.hpp>
#include <components/settings/sanitizerimpl.hpp>
#include <components/settings/settingvalue.hpp>
#include <components/settings/windowmode.hpp>

#include <osg/Math>
#include <osg/Vec2f>
#include <osg/Vec3f>

#include <cstdint>
#include <string>
#include <string_view>

namespace Settings
{
    struct VideoCategory : WithIndex
    {
        using WithIndex::WithIndex;

        SettingValue<std::string> mRenderer{ mIndex, "Video", "renderer" };
        // Vulkan: AMD FSR 3.1 temporal upscaling and frame generation.
        SettingValue<bool> mFsrUpscaling{ mIndex, "Video", "fsr upscaling" };
        SettingValue<std::string> mFsrQuality{ mIndex, "Video", "fsr quality",
            makeEnumSanitizerString({ "native aa", "quality", "balanced", "performance", "ultra performance" }) };
        SettingValue<float> mFsrSharpness{ mIndex, "Video", "fsr sharpness", makeClampSanitizerFloat(0, 1) };
        SettingValue<bool> mFsrFrameGeneration{ mIndex, "Video", "fsr frame generation" };
        // Vulkan draw submission fast path (restart required).
        SettingValue<bool> mVulkanBindless{ mIndex, "Video", "vulkan bindless" };
        SettingValue<bool> mVulkanIndirectDraws{ mIndex, "Video", "vulkan indirect draws" };
        SettingValue<bool> mVulkanSortOpaqueDraws{ mIndex, "Video", "vulkan sort opaque draws" };
        // Vulkan: compile every pipeline the settings need at startup, on worker threads.
        SettingValue<bool> mVulkanPrecompileShaders{ mIndex, "Video", "vulkan precompile shaders" };

        SettingValue<int> mResolutionX{ mIndex, "Video", "resolution x", makeMaxSanitizerInt(1) };
        SettingValue<int> mResolutionY{ mIndex, "Video", "resolution y", makeMaxSanitizerInt(1) };
        SettingValue<WindowMode> mWindowMode{ mIndex, "Video", "window mode" };
        SettingValue<int> mScreen{ mIndex, "Video", "screen", makeMaxSanitizerInt(0) };
        SettingValue<bool> mMinimizeOnFocusLoss{ mIndex, "Video", "minimize on focus loss" };
        SettingValue<bool> mWindowBorder{ mIndex, "Video", "window border" };
        SettingValue<int> mAntialiasing{ mIndex, "Video", "antialiasing", makeMaxSanitizerInt(0) };
        SettingValue<SDLUtil::VSyncMode> mVsyncMode{ mIndex, "Video", "vsync mode" };
        SettingValue<float> mFramerateLimit{ mIndex, "Video", "framerate limit", makeMaxSanitizerFloat(0) };
        SettingValue<float> mContrast{ mIndex, "Video", "contrast", makeMaxStrictSanitizerFloat(0) };
        SettingValue<float> mGamma{ mIndex, "Video", "gamma", makeMaxStrictSanitizerFloat(0) };
    };
}

#endif
