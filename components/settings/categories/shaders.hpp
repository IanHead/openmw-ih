#ifndef OPENMW_COMPONENTS_SETTINGS_CATEGORIES_SHADERS_H
#define OPENMW_COMPONENTS_SETTINGS_CATEGORIES_SHADERS_H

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
    struct ShadersCategory : WithIndex
    {
        using WithIndex::WithIndex;

        SettingValue<bool> mForcePerPixelLighting{ mIndex, "Shaders", "force per pixel lighting" };
        SettingValue<bool> mClampLighting{ mIndex, "Shaders", "clamp lighting" };
        SettingValue<bool> mNativePbr{ mIndex, "Shaders", "native pbr" };
        // Flickering lights (not pulsing ones): animation speed relative to
        // vanilla, and flame movement in world units near the camera (0 = off).
        SettingValue<float> mLightFlickerSpeed{ mIndex, "Shaders", "light flicker speed",
            makeClampSanitizerFloat(0.25f, 8.f) };
        SettingValue<float> mLightFlickerStrength{ mIndex, "Shaders", "light flicker strength",
            makeClampSanitizerFloat(0.f, 1.f) };
        SettingValue<float> mLightFlickerMovement{ mIndex, "Shaders", "light flicker movement",
            makeClampSanitizerFloat(0.f, 4.f) };
        // Obsolete: wareya's OpenMW-PBR lighting is the only Vulkan PBR shading
        // model. The key is still read so old configurations load, and any value
        // means wareya (the earlier "native" GGX model was removed).
        SettingValue<std::string> mPbrLightingModel{ mIndex, "Shaders", "pbr lighting model" };
        SettingValue<bool> mPbrParallaxOcclusion{ mIndex, "Shaders", "pbr parallax occlusion" };
        // Vulkan: skin actors in a compute pass instead of on the CPU.
        SettingValue<bool> mGpuSkinning{ mIndex, "Shaders", "gpu skinning" };
        // Vulkan: meshoptimizer vertex cache/overdraw/fetch ordering of static model meshes.
        SettingValue<bool> mVulkanMeshOptimization{ mIndex, "Shaders", "vulkan mesh optimization" };
        // Vulkan: persistent disk cache of converted static model meshes.
        SettingValue<bool> mVulkanMeshCache{ mIndex, "Shaders", "vulkan mesh cache" };
        SettingValue<int> mVulkanMeshCacheSize{ mIndex, "Shaders", "vulkan mesh cache size",
            makeClampSanitizerInt(16, 65536) };
        // Vulkan: fill the mesh cache for all content-referenced models at startup.
        SettingValue<bool> mVulkanMeshPrebuild{ mIndex, "Shaders", "vulkan mesh prebuild" };
        SettingValue<float> mNativeHemisphereLightingStrength{ mIndex, "Shaders", "native hemisphere lighting strength",
            makeClampSanitizerFloat(0, 1) };
        SettingValue<bool> mParticlePointLighting{ mIndex, "Shaders", "particle point lighting" };
        SettingValue<bool> mAutoUseObjectNormalMaps{ mIndex, "Shaders", "auto use object normal maps" };
        SettingValue<bool> mAutoUseObjectSpecularMaps{ mIndex, "Shaders", "auto use object specular maps" };
        SettingValue<bool> mAutoUseTerrainNormalMaps{ mIndex, "Shaders", "auto use terrain normal maps" };
        SettingValue<bool> mAutoUseTerrainSpecularMaps{ mIndex, "Shaders", "auto use terrain specular maps" };
        SettingValue<std::string> mNormalMapPattern{ mIndex, "Shaders", "normal map pattern" };
        SettingValue<std::string> mNormalHeightMapPattern{ mIndex, "Shaders", "normal height map pattern" };
        SettingValue<std::string> mSpecularMapPattern{ mIndex, "Shaders", "specular map pattern" };
        SettingValue<std::string> mTerrainSpecularMapPattern{ mIndex, "Shaders", "terrain specular map pattern" };
        SettingValue<bool> mApplyLightingToEnvironmentMaps{ mIndex, "Shaders", "apply lighting to environment maps" };
        SettingValue<bool> mClusteredLighting{ mIndex, "Shaders", "clustered lighting" };
        // Native Vulkan renderer: shade the main view's point lights from a GPU cluster grid.
        SettingValue<bool> mVulkanClusteredLighting{ mIndex, "Shaders", "vulkan clustered lighting" };
        SettingValue<bool> mVulkanWetSurfaces{ mIndex, "Shaders", "vulkan wet surfaces" };
        SettingValue<bool> mVulkanRain{ mIndex, "Shaders", "vulkan rain" };
        SettingValue<bool> mVulkanRainLensDrops{ mIndex, "Shaders", "vulkan rain lens drops" };
        SettingValue<bool> mVulkanDistantLandShade{ mIndex, "Shaders", "vulkan distant land shade" };
        SettingValue<float> mVulkanMist{ mIndex, "Shaders", "vulkan mist", makeClampSanitizerFloat(0, 2) };
        SettingValue<float> mVulkanInteriorMist{ mIndex, "Shaders", "vulkan interior mist",
            makeClampSanitizerFloat(0, 2) };
        SettingValue<float> mVulkanCaustics{ mIndex, "Shaders", "vulkan caustics", makeClampSanitizerFloat(0, 1.5f) };
        SettingValue<float> mVulkanWaterClarity{ mIndex, "Shaders", "vulkan water clarity",
            makeClampSanitizerFloat(0, 1) };
        SettingValue<float> mVulkanWaterWaves{ mIndex, "Shaders", "vulkan water waves",
            makeClampSanitizerFloat(0, 1) };
        SettingValue<bool> mVulkanWaterRipples{ mIndex, "Shaders", "vulkan water ripples" };
        SettingValue<float> mVulkanUnderwaterBlur{ mIndex, "Shaders", "vulkan underwater blur",
            makeClampSanitizerFloat(0, 1) };
        SettingValue<float> mVulkanUnderwaterDistortion{ mIndex, "Shaders", "vulkan underwater distortion",
            makeClampSanitizerFloat(0, 1) };
        SettingValue<float> mVulkanWaterFoam{ mIndex, "Shaders", "vulkan water foam", makeClampSanitizerFloat(0, 1) };
        SettingValue<float> mVulkanLightGlow{ mIndex, "Shaders", "vulkan light glow", makeClampSanitizerFloat(0, 2) };
        SettingValue<float> mVulkanBloom{ mIndex, "Shaders", "vulkan bloom", makeClampSanitizerFloat(0, 2) };
        SettingValue<float> mVulkanMotionBlur{ mIndex, "Shaders", "vulkan motion blur", makeClampSanitizerFloat(0, 3) };
        SettingValue<float> mVulkanMotionBlurMovement{ mIndex, "Shaders", "vulkan motion blur movement",
            makeClampSanitizerFloat(0, 1) };
        SettingValue<bool> mVulkanFlames{ mIndex, "Shaders", "vulkan flames" };
        SettingValue<bool> mVulkanLightRays{ mIndex, "Shaders", "vulkan light rays" };
        SettingValue<bool> mVulkanAshPlume{ mIndex, "Shaders", "vulkan ash plume" };
        SettingValue<bool> mVulkanSmoke{ mIndex, "Shaders", "vulkan smoke" };
        SettingValue<bool> mVulkanMagic{ mIndex, "Shaders", "vulkan magic" };
        SettingValue<bool> mVulkanCloth{ mIndex, "Shaders", "vulkan cloth" };
        SettingValue<bool> mVulkanSwing{ mIndex, "Shaders", "vulkan swing" };
        SettingValue<bool> mVulkanLightGlowShadows{ mIndex, "Shaders", "vulkan light glow shadows" };
        SettingValue<float> mVulkanLensFlare{ mIndex, "Shaders", "vulkan lens flare", makeClampSanitizerFloat(0, 2) };
        SettingValue<float> mVulkanSunGlare{ mIndex, "Shaders", "vulkan sun glare", makeClampSanitizerFloat(0, 2) };
        SettingValue<bool> mVulkanPhysicalSky{ mIndex, "Shaders", "vulkan physical sky" };
        SettingValue<std::string> mVulkanAmbientOcclusion{ mIndex, "Shaders", "vulkan ambient occlusion",
            makeEnumSanitizerString({ "off", "native" }) };
        SettingValue<float> mVulkanAmbientOcclusionRadius{ mIndex, "Shaders", "vulkan ambient occlusion radius",
            makeClampSanitizerFloat(8, 512) };
        SettingValue<float> mVulkanAmbientOcclusionIntensity{ mIndex, "Shaders",
            "vulkan ambient occlusion intensity", makeClampSanitizerFloat(0, 4) };
        SettingValue<bool> mClassicFalloff{ mIndex, "Shaders", "classic falloff" };
        SettingValue<bool> mMatchSunlightToSun{ mIndex, "Shaders", "match sunlight to sun" };
        SettingValue<float> mLightRadiusMultiplier{ mIndex, "Shaders", "light radius multiplier",
            makeClampSanitizerFloat(1, 100) };
        SettingValue<float> mMaximumLightDistance{ mIndex, "Shaders", "maximum light distance",
            makeMaxSanitizerFloat(0) };
        SettingValue<float> mLightFadeStart{ mIndex, "Shaders", "light fade start", makeClampSanitizerFloat(0, 1) };
        SettingValue<int> mMaxLights{ mIndex, "Shaders", "max lights", makeClampSanitizerInt(2, 64) };
        SettingValue<float> mMinimumInteriorBrightness{ mIndex, "Shaders", "minimum interior brightness",
            makeClampSanitizerFloat(0, 1) };
        SettingValue<float> mMaximumInteriorBrightness{ mIndex, "Shaders", "maximum interior brightness",
            makeClampSanitizerFloat(0, 1) };
        SettingValue<bool> mAntialiasAlphaTest{ mIndex, "Shaders", "antialias alpha test" };
        SettingValue<bool> mAdjustCoverageForAlphaTest{ mIndex, "Shaders", "adjust coverage for alpha test" };
        SettingValue<bool> mSoftParticles{ mIndex, "Shaders", "soft particles" };
        SettingValue<bool> mWeatherParticleOcclusion{ mIndex, "Shaders", "weather particle occlusion" };
        SettingValue<float> mWeatherParticleOcclusionSmallFeatureCullingPixelSize{ mIndex, "Shaders",
            "weather particle occlusion small feature culling pixel size" };
    };
}

#endif
