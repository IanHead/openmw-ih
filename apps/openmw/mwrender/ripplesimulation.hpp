#ifndef OPENMW_MWRENDER_RIPPLESIMULATION_H
#define OPENMW_MWRENDER_RIPPLESIMULATION_H

#include <memory>

#include <osg/ref_ptr>

#include "../mwworld/ptr.hpp"

#include "ripples.hpp"

namespace osg
{
    class Group;
    class PositionAttitudeTransform;
}

namespace osgParticle
{
    class ParticleSystem;
}

namespace Resource
{
    class ResourceSystem;
}

namespace Fallback
{
    class Map;
}

namespace MWRender
{

    class RippleWaves;
    class WaterSplashes;

    struct Emitter
    {
        MWWorld::ConstPtr mPtr;
        osg::Vec3f mLastEmitPosition;
        float mScale;
        float mForce;
        float mTimer;
        // For the splashes.
        bool mTracked = false;
        bool mWasTouching = false;
        bool mWasBelow = false;
        osg::Vec3f mLastPosition;
        float mTravelled = 0.f;
    };

    class RippleSimulation
    {
    public:
        RippleSimulation(osg::Group* parent, Resource::ResourceSystem* resourceSystem);
        ~RippleSimulation();

        /// @param dt Time since the last frame
        void update(float dt);

        /// adds an emitter, position will be tracked automatically
        void addEmitter(const MWWorld::ConstPtr& ptr, float scale = 1.f, float force = 1.f);
        void removeEmitter(const MWWorld::ConstPtr& ptr);
        void updateEmitterPtr(const MWWorld::ConstPtr& old, const MWWorld::ConstPtr& ptr);
        void removeCell(const MWWorld::CellStore* store);

        void emitRipple(const osg::Vec3f& pos);

        /// A projectile hits the water.
        void emitImpact(const osg::Vec3f& pos);

        /// Change the height of the water surface, thus moving all ripples with it
        void setWaterHeight(float height);

        /// Remove all active ripples
        void clear();

        void setRipples(Ripples* ripples) { mRipples = ripples; }
        void setWaves(RippleWaves* waves);

        /// The light on splashes, from the sun and the sky.
        void setLight(const osg::Vec3f& light);

    private:
        void updateSplashes(Emitter& emitter, float dt, bool touching);
        /// @param surface relative to the water's origin
        void splash(const osg::Vec3f& surface, float radius, float strength);

        osg::ref_ptr<osg::Group> mParent;
        Resource::ResourceSystem* mResourceSystem;

        osg::ref_ptr<osgParticle::ParticleSystem> mParticleSystem;
        osg::ref_ptr<osg::PositionAttitudeTransform> mParticleNode;

        std::vector<Emitter> mEmitters;

        Ripples* mRipples = nullptr;
        RippleWaves* mWaves = nullptr;
        std::unique_ptr<WaterSplashes> mSplashes; // with mWaves

        int mMaxNumberRipples;
    };

}

#endif
