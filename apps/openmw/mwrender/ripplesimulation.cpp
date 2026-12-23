#include "ripplesimulation.hpp"
#include "rainocclusion.hpp"
#include "ripplewaves.hpp"
#include "watersplashes.hpp"

#include <iomanip>
#include <sstream>

#include <osg/Depth>
#include <osg/PolygonOffset>
#include <osg/PositionAttitudeTransform>
#include <osg/Texture2D>
#include <osgParticle/ParticleSystem>
#include <osgParticle/ParticleSystemUpdater>

#include <components/fallback/fallback.hpp>
#include <components/misc/rng.hpp>
#include <components/nifosg/controller.hpp>
#include <components/resource/imagemanager.hpp>
#include <components/resource/resourcesystem.hpp>
#include <components/resource/scenemanager.hpp>
#include <components/sceneutil/depth.hpp>
#include <components/sceneutil/material.hpp>

#include "vismask.hpp"

#include "../mwbase/environment.hpp"
#include "../mwbase/world.hpp"

#include "../mwmechanics/actorutil.hpp"

#include "../mwworld/cellstore.hpp"
#include "../mwworld/class.hpp"

namespace
{
    void createWaterRippleStateSet(Resource::ResourceSystem* resourceSystem, osg::Node* node)
    {
        int rippleFrameCount = Fallback::Map::getInt("Water_RippleFrameCount");
        if (rippleFrameCount <= 0)
            return;

        std::string_view tex = Fallback::Map::getString("Water_RippleTexture");

        std::vector<osg::ref_ptr<osg::Texture2D>> textures;
        for (int i = 0; i < rippleFrameCount; ++i)
        {
            std::ostringstream texname;
            texname << "textures/water/" << tex << std::setw(2) << std::setfill('0') << i << ".dds";
            const VFS::Path::Normalized path(texname.str());
            osg::ref_ptr<osg::Texture2D> tex2(new osg::Texture2D(resourceSystem->getImageManager()->getImage(path)));
            tex2->setWrap(osg::Texture::WRAP_S, osg::Texture::REPEAT);
            tex2->setWrap(osg::Texture::WRAP_T, osg::Texture::REPEAT);
            resourceSystem->getSceneManager()->applyFilterSettings(tex2);
            textures.push_back(tex2);
        }

        osg::ref_ptr<NifOsg::FlipController> controller(
            new NifOsg::FlipController(0, 0.3f / rippleFrameCount, textures));
        controller->setSource(std::make_shared<SceneUtil::FrameTimeSource>());
        node->addUpdateCallback(controller);

        osg::ref_ptr<osg::StateSet> stateset(new osg::StateSet);
        stateset->setMode(GL_BLEND, osg::StateAttribute::ON);
        stateset->setMode(GL_CULL_FACE, osg::StateAttribute::OFF);
        stateset->setTextureAttribute(0, textures[0], osg::StateAttribute::ON);

        osg::ref_ptr<osg::Depth> depth = new SceneUtil::AutoDepth;
        depth->setWriteMask(false);
        stateset->setAttributeAndModes(depth, osg::StateAttribute::ON);

        osg::ref_ptr<osg::PolygonOffset> polygonOffset(new osg::PolygonOffset);
        polygonOffset->setUnits(SceneUtil::AutoDepth::isReversed() ? 1.f : -1.f);
        polygonOffset->setFactor(SceneUtil::AutoDepth::isReversed() ? 1.f : -1.f);
        stateset->setAttributeAndModes(polygonOffset, osg::StateAttribute::ON);

        stateset->setRenderingHint(osg::StateSet::TRANSPARENT_BIN);

        osg::ref_ptr<SceneUtil::Material> mat(new SceneUtil::Material);
        mat->setAmbient(osg::Vec4f(0.f, 0.f, 0.f, 1.f));
        mat->setEmission(osg::Vec4f(1.f, 1.f, 1.f, 1.f));
        mat->setSpecular(osg::Vec4f(0.f, 0.f, 0.f, 0.f));
        mat->setVertexColorMode(SceneUtil::VertexColorModes::Diffuse);
        stateset->setAttributeAndModes(mat, osg::StateAttribute::ON);

        node->setStateSet(stateset);
    }

    int findOldestParticleAlive(const osgParticle::ParticleSystem* partsys)
    {
        int oldest = -1;
        double oldestAge = 0.f;
        for (int i = 0; i < partsys->numParticles(); ++i)
        {
            const osgParticle::Particle* particle = partsys->getParticle(i);
            if (!particle->isAlive())
                continue;
            const double age = particle->getAge();
            if (oldest == -1 || age > oldestAge)
            {
                oldest = i;
                oldestAge = age;
            }
        }
        return oldest;
    }
}

namespace MWRender
{

    RippleSimulation::RippleSimulation(osg::Group* parent, Resource::ResourceSystem* resourceSystem)
        : mParent(parent)
        , mResourceSystem(resourceSystem)
        , mMaxNumberRipples(Fallback::Map::getInt("Water_MaxNumberRipples"))
    {
        mParticleSystem = new osgParticle::ParticleSystem;

        mParticleSystem->setParticleAlignment(osgParticle::ParticleSystem::FIXED);
        // Horizontal placement. Inverted vertically so that the UV uses Y-down convention
        mParticleSystem->setAlignVectors(osg::Vec3f(1, 0, 0), osg::Vec3f(0, -1, 0));

        osgParticle::Particle& particleTemplate = mParticleSystem->getDefaultParticleTemplate();
        particleTemplate.setSizeRange(osgParticle::rangef(15, 180));
        particleTemplate.setColorRange(osgParticle::rangev4(osg::Vec4f(0, 0, 0, 0.7f), osg::Vec4f(0, 0, 0, 0.7f)));
        particleTemplate.setAlphaRange(osgParticle::rangef(1.f, 0.f));
        particleTemplate.setAngularVelocity(osg::Vec3f(0, 0, Fallback::Map::getFloat("Water_RippleRotSpeed")));
        particleTemplate.setLifeTime(Fallback::Map::getFloat("Water_RippleLifetime"));

        osg::ref_ptr<osgParticle::ParticleSystemUpdater> updater(new osgParticle::ParticleSystemUpdater);
        updater->addParticleSystem(mParticleSystem);

        mParticleNode = new osg::PositionAttitudeTransform;
        mParticleNode->setName("Ripple Root");
        mParticleNode->addChild(updater);
        mParticleNode->addChild(mParticleSystem);
        mParticleNode->setNodeMask(Mask_Water);

        createWaterRippleStateSet(resourceSystem, mParticleNode);

        resourceSystem->getSceneManager()->recreateShaders(mParticleNode);

        mParent->addChild(mParticleNode);
    }

    RippleSimulation::~RippleSimulation()
    {
        mParent->removeChild(mParticleNode);
    }

    void RippleSimulation::update(float dt)
    {
        if (mSplashes)
            mSplashes->update(dt);
        const MWBase::World* world = MWBase::Environment::get().getWorld();
        for (Emitter& emitter : mEmitters)
        {
            emitter.mTimer -= dt;
            MWWorld::ConstPtr& ptr = emitter.mPtr;
            if (ptr == MWBase::Environment::get().getWorld()->getPlayerPtr())
            {
                // fetch a new ptr (to handle cell change etc)
                // for non-player actors this is done in updateObjectCell
                ptr = MWBase::Environment::get().getWorld()->getPlayerPtr();
            }

            osg::Vec3f currentPos(ptr.getRefData().getPosition().asVec3());

            bool shouldEmit = (world->isUnderwater(ptr.getCell(), currentPos) && !world->isSubmerged(ptr))
                || world->isWalkingOnWater(ptr);

            // Submerged allows for some water above the head, and swimmers' boxes are roomy: a fish under the
            // surface leaves it alone until its back is out.
            if (mWaves && shouldEmit && ptr.getClass().isPureWaterCreature(ptr))
                shouldEmit = !world->isUnderwater(
                    ptr.getCell(), currentPos + osg::Vec3f(0, 0, 1.5f * world->getHalfExtents(ptr, true).z()));
            if (mSplashes)
                updateSplashes(emitter, dt, shouldEmit);

            if (!shouldEmit)
            {
                emitter.mTimer = 0.f;
            }
            else if (mRipples || mWaves)
            {
                // Ripple simulation needs to continously apply impulses to keep simulation alive.
                // Adding a timer delay will introduce many smaller ripples around actor instead of a smooth wake
                currentPos.z() = static_cast<float>(mParticleNode->getPosition().z());
                emitRipple(currentPos);
            }
            else if (emitter.mTimer <= 0.f || (currentPos - emitter.mLastEmitPosition).length() > 10)
            {
                emitter.mLastEmitPosition = currentPos;
                emitter.mTimer = 1.5f;

                currentPos.z() = static_cast<float>(mParticleNode->getPosition().z());

                emitRipple(currentPos);
            }
        }
    }

    void RippleSimulation::updateSplashes(Emitter& emitter, float dt, bool touching)
    {
        if (dt <= 0.f)
            return;
        const MWBase::World* world = MWBase::Environment::get().getWorld();
        const osg::Vec3f position = emitter.mPtr.getRefData().getPosition().asVec3();
        const osg::Vec3f moved = position - emitter.mLastPosition;
        const bool below = !touching && world->isUnderwater(emitter.mPtr.getCell(), position);
        const bool wasTouching = emitter.mWasTouching, wasBelow = emitter.mWasBelow;
        // Not the first time, nor carried elsewhere by a door or a spell.
        const bool tracked = emitter.mTracked && moved.length() < 100 + 3000 * dt;
        emitter.mTracked = true;
        emitter.mLastPosition = position;
        emitter.mWasTouching = touching;
        emitter.mWasBelow = below;
        if (!tracked)
            return;
        constexpr float visible = 4000.f;
        const osg::Vec3f player = world->getPlayerConstPtr().getRefData().getPosition().asVec3();
        if ((position - player).length2() > visible * visible)
            return;
        const osg::Vec3f velocity = moved / dt;
        const osg::Vec3f surface(position.x(), position.y(), 0.f);
        const auto radius = [&] {
            const osg::Vec3f half = world->getHalfExtents(emitter.mPtr, true);
            return std::min(half.x(), half.y());
        };
        const bool wasAbove = !wasTouching && !wasBelow;
        if (wasAbove != (!touching && !below) || (touching && wasBelow))
        {
            // Into the water, out of it, or up through the surface; stepping in or bobbing makes none.
            const float speed = std::abs(velocity.z());
            if (speed > 100.f)
            {
                const float strength = std::min(speed / 700.f, 1.f);
                splash(surface, radius(), wasAbove ? strength : strength * .6f);
                emitter.mTravelled = 0.f;
            }
            return;
        }
        if (!touching)
            return;
        // Along the surface: every stride in the shallows, every stroke in deep water.
        const float way = std::hypot(moved.x(), moved.y());
        if (way < 40.f * dt)
            return;
        emitter.mTravelled += way;
        if (emitter.mTravelled < (world->isSwimming(emitter.mPtr) ? 65.f : 38.f))
            return;
        emitter.mTravelled = 0.f;
        mSplashes->spray(surface, radius(), velocity);
    }

    void RippleSimulation::addEmitter(const MWWorld::ConstPtr& ptr, float scale, float force)
    {
        Emitter newEmitter;
        newEmitter.mPtr = ptr;
        newEmitter.mScale = scale;
        newEmitter.mForce = force;
        newEmitter.mLastEmitPosition = osg::Vec3f(0, 0, 0);
        newEmitter.mTimer = 0.f;
        mEmitters.push_back(newEmitter);
    }

    void RippleSimulation::removeEmitter(const MWWorld::ConstPtr& ptr)
    {
        for (std::vector<Emitter>::iterator it = mEmitters.begin(); it != mEmitters.end(); ++it)
        {
            if (it->mPtr == ptr)
            {
                mEmitters.erase(it);
                return;
            }
        }
    }

    void RippleSimulation::updateEmitterPtr(const MWWorld::ConstPtr& old, const MWWorld::ConstPtr& ptr)
    {
        for (std::vector<Emitter>::iterator it = mEmitters.begin(); it != mEmitters.end(); ++it)
        {
            if (it->mPtr == old)
            {
                it->mPtr = ptr;
                return;
            }
        }
    }

    void RippleSimulation::removeCell(const MWWorld::CellStore* store)
    {
        for (std::vector<Emitter>::iterator it = mEmitters.begin(); it != mEmitters.end();)
        {
            if ((it->mPtr.isInCell() && it->mPtr.getCell() == store) && it->mPtr != MWMechanics::getPlayer())
            {
                it = mEmitters.erase(it);
            }
            else
                ++it;
        }
    }

    void RippleSimulation::emitRipple(const osg::Vec3f& pos)
    {
        if (std::abs(pos.z() - mParticleNode->getPosition().z()) < 20)
        {
            if (mRipples || mWaves)
            {
                constexpr float particleRippleSizeInUnits = 12.f;
                if (mRipples)
                    mRipples->emit(osg::Vec3f(pos.x(), pos.y(), 0.f), particleRippleSizeInUnits);
                else
                    mWaves->emit(pos, particleRippleSizeInUnits);
            }
            else
            {
                if (mMaxNumberRipples <= 0)
                    return;

                osgParticle::ParticleSystem::ScopedWriteLock lock(*mParticleSystem->getReadWriteMutex());
                if (mParticleSystem->numParticles() - mParticleSystem->numDeadParticles() > mMaxNumberRipples)
                {
                    // osgParticle::ParticleSystem design requires this to be O(N)
                    // However, the number of particles we'll have to go through is not large
                    // If the user makes the limit absurd and manages to actually hit it this could be a problem
                    const int oldest = findOldestParticleAlive(mParticleSystem);
                    if (oldest != -1)
                        mParticleSystem->reuseParticle(oldest);
                }
                osgParticle::Particle* p = mParticleSystem->createParticle(nullptr);
                p->setPosition(osg::Vec3f(pos.x(), pos.y(), 0.f));
                p->setAngle(osg::Vec3f(0, 0, Misc::Rng::rollProbability() * osg::PIf * 2 - osg::PIf));
            }
        }
    }

    void RippleSimulation::emitImpact(const osg::Vec3f& pos)
    {
        emitRipple(pos);
        if (mSplashes && std::abs(pos.z() - mParticleNode->getPosition().z()) < 20)
            splash(osg::Vec3f(pos.x(), pos.y(), 0.f), 4.f, .35f);
    }

    void RippleSimulation::splash(const osg::Vec3f& surface, float radius, float strength)
    {
        mSplashes->burst(surface, radius, strength);
        osg::Vec4f& strongest = RainState::current().mSplash;
        if (strength > strongest.w())
            strongest = osg::Vec4f(surface + mParticleNode->getPosition(), strength);
    }

    void RippleSimulation::setWaves(RippleWaves* waves)
    {
        mWaves = waves;
        mSplashes.reset();
        if (mWaves)
            mSplashes = std::make_unique<WaterSplashes>(mParticleNode, mResourceSystem);
    }

    void RippleSimulation::setLight(const osg::Vec3f& light)
    {
        if (mSplashes)
            mSplashes->setLight(light);
    }

    void RippleSimulation::setWaterHeight(float height)
    {
        mParticleNode->setPosition(osg::Vec3f(0, 0, height));
    }

    void RippleSimulation::clear()
    {
        for (int i = 0; i < mParticleSystem->numParticles(); ++i)
            mParticleSystem->destroyParticle(i);
        if (mSplashes)
            mSplashes->clear();
    }

}
