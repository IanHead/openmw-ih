#ifndef OPENMW_COMPONENTS_SETTINGS_CATEGORIES_SHADOWS_H
#define OPENMW_COMPONENTS_SETTINGS_CATEGORIES_SHADOWS_H

#include <components/settings/sanitizerimpl.hpp>
#include <components/settings/settingvalue.hpp>

#include <osg/Math>
#include <osg/Vec2f>
#include <osg/Vec3f>

#include <cstdint>
#include <string>
#include <string_view>

namespace Settings
{
    struct ShadowsCategory : WithIndex
    {
        using WithIndex::WithIndex;

        SettingValue<bool> mEnableShadows{ mIndex, "Shadows", "enable shadows" };
        SettingValue<int> mNumberOfShadowMaps{ mIndex, "Shadows", "number of shadow maps",
            makeClampSanitizerInt(1, 8) };
        SettingValue<float> mMaximumShadowMapDistance{ mIndex, "Shadows", "maximum shadow map distance" };
        SettingValue<float> mShadowFadeStart{ mIndex, "Shadows", "shadow fade start", makeClampSanitizerFloat(0, 1) };
        SettingValue<float> mSplitPointUniformLogarithmicRatio{ mIndex, "Shadows",
            "split point uniform logarithmic ratio", makeClampSanitizerFloat(0, 1) };
        SettingValue<float> mSplitPointBias{ mIndex, "Shadows", "split point bias" };
        SettingValue<bool> mEnableDebugHud{ mIndex, "Shadows", "enable debug hud" };
        SettingValue<bool> mEnableDebugOverlay{ mIndex, "Shadows", "enable debug overlay" };
        SettingValue<std::string> mComputeSceneBounds{ mIndex, "Shadows", "compute scene bounds",
            makeEnumSanitizerString({ "primitives", "bounds", "none" }) };
        SettingValue<int> mShadowMapResolution{ mIndex, "Shadows", "shadow map resolution" };
        SettingValue<float> mMinimumLispsmNearFarRatio{ mIndex, "Shadows", "minimum lispsm near far ratio",
            makeMaxStrictSanitizerFloat(0) };
        SettingValue<float> mPolygonOffsetFactor{ mIndex, "Shadows", "polygon offset factor" };
        SettingValue<float> mPolygonOffsetUnits{ mIndex, "Shadows", "polygon offset units" };
        SettingValue<float> mNormalOffsetDistance{ mIndex, "Shadows", "normal offset distance" };
        SettingValue<bool> mUseFrontFaceCulling{ mIndex, "Shadows", "use front face culling" };
        SettingValue<bool> mActorShadows{ mIndex, "Shadows", "actor shadows" };
        SettingValue<bool> mPlayerShadows{ mIndex, "Shadows", "player shadows" };
        SettingValue<bool> mTerrainShadows{ mIndex, "Shadows", "terrain shadows" };
        SettingValue<bool> mObjectShadows{ mIndex, "Shadows", "object shadows" };
        SettingValue<bool> mEnableIndoorShadows{ mIndex, "Shadows", "enable indoor shadows" };
        SettingValue<bool> mSoftShadows{ mIndex, "Shadows", "soft shadows" };
        SettingValue<float> mShadowCasterExtrusionLimit{ mIndex, "Shadows", "shadow caster extrusion limit",
            makeMaxSanitizerFloat(0) };
        // Vulkan: fit cascade depth range to the visible scene using GPU depth readback.
        SettingValue<bool> mShadowDistributionFitting{ mIndex, "Shadows", "shadow distribution fitting" };
        SettingValue<float> mShadowSmallCasterPixels{ mIndex, "Shadows", "shadow small caster pixels",
            makeClampSanitizerFloat(0, 8) };
        // Fade sun shadows out around sunset and keep them off at night (the moons cast none).
        SettingValue<bool> mFadeSunShadowsAtNight{ mIndex, "Shadows", "fade sun shadows at night" };
        // Vulkan: very soft shadows at night, where the sun's are faded out.
        SettingValue<bool> mNightShadows{ mIndex, "Shadows", "night shadows" };
        // Render the farthest sun cascade only every Nth frame while its map still covers the view.
        SettingValue<int> mFarShadowCascadeInterval{ mIndex, "Shadows", "far shadow cascade interval",
            makeClampSanitizerInt(1, 4) };
        // Skip sun-shadow casters whose bounds span fewer screen pixels (radius) than this.
        SettingValue<float> mShadowSmallCasterScreenPixels{ mIndex, "Shadows", "shadow small caster screen pixels",
            makeClampSanitizerFloat(0, 16) };
        // Vulkan: soften and fade sun shadows with cloud cover.
        SettingValue<bool> mWeatherShadowDiffusion{ mIndex, "Shadows", "weather shadow diffusion" };
        // Vulkan omnidirectional shadows for the nearest/strongest point lights.
        SettingValue<bool> mPointLightShadowsInterior{ mIndex, "Shadows", "point light shadows interior" };
        SettingValue<bool> mPointLightShadowsExterior{ mIndex, "Shadows", "point light shadows exterior" };
        SettingValue<int> mPointLightShadowCount{ mIndex, "Shadows", "point light shadow count",
            makeClampSanitizerInt(1, 16) };
        SettingValue<int> mPointLightShadowResolution{ mIndex, "Shadows", "point light shadow resolution",
            makeClampSanitizerInt(128, 1024) };
        // Vulkan sun-shadow sampling: contact-hardening, fixed soft filter, or bilinear.
        SettingValue<std::string> mShadowFiltering{ mIndex, "Shadows", "shadow filtering",
            makeEnumSanitizerString({ "pcss", "pcf", "hard" }) };
        // Reuse a light's shadow faces while nothing in its range changes.
        SettingValue<bool> mPointLightShadowCaching{ mIndex, "Shadows", "point light shadow caching" };
    };
}

#endif
