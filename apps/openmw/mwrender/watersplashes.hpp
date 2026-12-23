#ifndef OPENMW_MWRENDER_WATERSPLASHES_H
#define OPENMW_MWRENDER_WATERSPLASHES_H

#include <osg/Vec3f>
#include <osg/ref_ptr>

namespace osg
{
    class Group;
}

namespace osgParticle
{
    class ParticleSystem;
}

namespace Resource
{
    class ResourceSystem;
}

namespace MWRender
{
    /// Drops and spray thrown up where something breaks the surface of the water, for the Vulkan renderer. All
    /// splashes share one small particle system.
    class WaterSplashes
    {
    public:
        /// @param parent its origin is on the water's surface
        WaterSplashes(osg::Group* parent, Resource::ResourceSystem* resourceSystem);
        ~WaterSplashes();

        /// Something falls into the water or bursts out of it.
        /// @param position relative to the parent
        /// @param radius of what does, in world units
        /// @param strength 0 to 1
        void burst(const osg::Vec3f& position, float radius, float strength);

        /// Something moves along the surface.
        void spray(const osg::Vec3f& position, float radius, const osg::Vec3f& velocity);

        /// The light new drops take their colour from: particles are drawn unlit.
        void setLight(const osg::Vec3f& light) { mLight = light; }

        /// Lets the drops fall.
        void update(float dt);

        void clear();

    private:
        void add(const osg::Vec3f& position, const osg::Vec3f& velocity, float size, float growth, float alpha,
            float life, bool mist);

        osg::ref_ptr<osg::Group> mParent;
        osg::ref_ptr<osg::Group> mNode;
        osg::ref_ptr<osgParticle::ParticleSystem> mParticles;
        osg::Vec3f mLight{ 1.f, 1.f, 1.f };
    };
}

#endif
