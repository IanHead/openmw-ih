#ifndef OPENMW_COMPONENTS_SETTINGS_CATEGORIES_CAMERA_H
#define OPENMW_COMPONENTS_SETTINGS_CATEGORIES_CAMERA_H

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
    struct CameraCategory : WithIndex
    {
        using WithIndex::WithIndex;

        SettingValue<float> mNearClip{ mIndex, "Camera", "near clip", makeMaxSanitizerFloat(0.005f) };
        SettingValue<bool> mSmallFeatureCulling{ mIndex, "Camera", "small feature culling" };
        SettingValue<float> mSmallFeatureCullingPixelSize{ mIndex, "Camera", "small feature culling pixel size",
            makeMaxStrictSanitizerFloat(0) };
        SettingValue<float> mViewingDistance{ mIndex, "Camera", "viewing distance", makeMaxStrictSanitizerFloat(0) };
        SettingValue<float> mFieldOfView{ mIndex, "Camera", "field of view", makeClampSanitizerFloat(1, 179) };
        SettingValue<float> mFirstPersonFieldOfView{ mIndex, "Camera", "first person field of view",
            makeClampSanitizerFloat(1, 179) };
        SettingValue<float> mViewBob{ mIndex, "Camera", "view bob", makeClampSanitizerFloat(0, 3) };
        SettingValue<float> mViewBobHeight{ mIndex, "Camera", "view bob height", makeClampSanitizerFloat(0, 20) };
        SettingValue<float> mViewBobYaw{ mIndex, "Camera", "view bob yaw", makeClampSanitizerFloat(0, 3) };
        SettingValue<float> mViewBobPitch{ mIndex, "Camera", "view bob pitch", makeClampSanitizerFloat(0, 3) };
        SettingValue<float> mViewBobRoll{ mIndex, "Camera", "view bob roll", makeClampSanitizerFloat(0, 5) };
        SettingValue<float> mViewBobSneaking{ mIndex, "Camera", "view bob sneaking", makeClampSanitizerFloat(0, 2) };
        SettingValue<float> mViewBobSmoothing{ mIndex, "Camera", "view bob smoothing",
            makeClampSanitizerFloat(0.01f, 0.3f) };
        SettingValue<bool> mReverseZ{ mIndex, "Camera", "reverse z" };
    };
}

#endif
