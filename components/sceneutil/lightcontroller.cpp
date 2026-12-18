#include "lightcontroller.hpp"

#include <cmath>

#include <osg/NodeVisitor>

#include <components/sceneutil/lightmanager.hpp>

#include <components/misc/rng.hpp>
#include <components/settings/values.hpp>

namespace SceneUtil
{

    LightController::LightController()
        : mType(LT_Normal)
        , mPhase(0.25f + Misc::Rng::rollClosedProbability() * 0.75f)
        , mBrightness(0.675f)
        , mStartTime(0.0)
        , mLastTime(0.0)
        , mTicksToAdvance(0.f)
    {
        for (float& phase : mWander)
            phase = Misc::Rng::rollClosedProbability() * 6.2831853f;
    }

    void LightController::setType(LightController::LightType type)
    {
        mType = type;
    }

    void LightController::operator()(SceneUtil::LightSource* node, osg::NodeVisitor* nv)
    {
        double time = nv->getFrameStamp()->getSimulationTime();
        if (mStartTime == 0)
            mStartTime = time;

        // disabled early out, light state needs to be set every frame regardless of change, due to the double buffering
        // if (time == mLastTime)
        //    return;

        SceneUtil::Light* light = node->getLight(nv->getTraversalNumber());

        // Only flickering open flames move; steady and pulsing lights stay put.
        if (mOpenFlame && (mType == LT_Flicker || mType == LT_FlickerSlow))
        {
            // Open flames (fires, braziers, torches; not lanterns) wander
            // smoothly: two incommensurate sines per axis with this light's
            // own phases, about unit length. Vertical movement is upward only
            // (a flame rises), so the light never sinks into its candle or
            // torch. The light manager scales it and limits it to lights near
            // the camera. At the default flicker speed (2x) the main sway runs
            // at about 1.5 Hz with a 3.3 Hz jitter on top.
            const float t = static_cast<float>(time - mStartTime) * Settings::shaders().mLightFlickerSpeed.get();
            const auto wave = [&](int axis) {
                return 0.65f * std::sin(t * 4.7f + mWander[axis]) + 0.35f * std::sin(t * 10.3f + mWander[axis + 3]);
            };
            node->setFlickerOffset(osg::Vec3f(wave(0), wave(1), 0.3f * (1.f + wave(2))));
        }

        if (mType == LT_Normal)
        {
            light->setDiffuse(mDiffuseColor);
            light->setSpecular(mSpecularColor);
            traverse(node, nv);
            return;
        }

        const bool flicker = mType == LT_Flicker || mType == LT_FlickerSlow;
        // Updating flickering at 15 FPS like vanilla; flicker (not pulse)
        // speed is configurable.
        const float updateRate = 15.f * (flicker ? Settings::shaders().mLightFlickerSpeed.get() : 1.f);
        mTicksToAdvance
            = static_cast<float>(time - mStartTime - mLastTime) * updateRate * 0.25f + mTicksToAdvance * 0.75f;
        mLastTime = time - mStartTime;

        float speed = (mType == LT_Flicker || mType == LT_Pulse) ? 0.1f : 0.05f;
        if (mBrightness >= mPhase)
            mBrightness -= mTicksToAdvance * speed;
        else
            mBrightness += mTicksToAdvance * speed;

        if (std::abs(mBrightness - mPhase) < speed)
        {
            if (mType == LT_Flicker || mType == LT_FlickerSlow)
                mPhase = 0.25f + Misc::Rng::rollClosedProbability() * 0.75f;
            else // if (mType == LT_Pulse || mType == LT_PulseSlow)
                mPhase = mPhase <= 0.5f ? 1.f : 0.25f;
        }

        float brightness = mBrightness;
        if (flicker)
        {
            // Flicker targets span 0.25-1 (mean 0.625). Scale the swing about
            // that mean so softer flicker keeps the same average brightness.
            constexpr float mean = 0.625f;
            brightness = mean + (brightness - mean) * Settings::shaders().mLightFlickerStrength.get();
        }
        const float result = brightness * node->getActorFade();

        light->setDiffuse(mDiffuseColor * result);
        light->setSpecular(mSpecularColor * result);

        traverse(node, nv);
    }

    void LightController::setDiffuse(const osg::Vec4f& color)
    {
        mDiffuseColor = color;
    }

    void LightController::setSpecular(const osg::Vec4f& color)
    {
        mSpecularColor = color;
    }

}
