#include "watersplashes.hpp"

#include <algorithm>
#include <cmath>
#include <random>
#include <vector>

#include <osg/Depth>
#include <osg/Group>
#include <osg/Image>
#include <osg/Texture2D>
#include <osgParticle/ParticleSystem>
#include <osgParticle/ParticleSystemUpdater>

#include <components/misc/rng.hpp>
#include <components/resource/resourcesystem.hpp>
#include <components/resource/scenemanager.hpp>
#include <components/sceneutil/depth.hpp>
#include <components/sceneutil/material.hpp>

#include "vismask.hpp"

namespace MWRender
{
    namespace
    {
        constexpr int maxParticles = 600;
        constexpr float gravity = 627.f;

        float random(float from, float to)
        {
            return from + (to - from) * Misc::Rng::rollProbability();
        }

        // White, with the shapes in the alpha channel. Left: fine drops flying close together; right: mist.
        osg::ref_ptr<osg::Image> createDrops()
        {
            constexpr int size = 128;
            std::minstd_rand generator(7);
            const auto next = [&](float from, float to) {
                return from + (to - from) * static_cast<float>(generator() % 10007) / 10007.f;
            };
            struct Drop
            {
                float mX, mY, mRadius, mStretch;
            };
            std::vector<Drop> drops;
            for (int i = 0; i < 48; ++i)
            {
                const float angle = next(0.f, 2 * osg::PIf);
                const float out = std::pow(next(0.f, 1.f), .8f);
                drops.push_back({ .5f * size + std::cos(angle) * out * 56, .5f * size + std::sin(angle) * out * 56,
                    next(2.f, 4.f) + (1 - out) * next(0.f, 9.f), next(.6f, 1.f) });
            }
            osg::ref_ptr<osg::Image> image(new osg::Image);
            image->allocateImage(2 * size, size, 1, GL_RGBA, GL_UNSIGNED_BYTE);
            for (int y = 0; y < size; ++y)
                for (int x = 0; x < 2 * size; ++x)
                {
                    float opacity = 0;
                    if (x < size)
                    {
                        for (const Drop& drop : drops)
                            opacity = std::max(opacity,
                                1.6f * (1 - std::hypot((x - drop.mX) / drop.mStretch, y - drop.mY) / drop.mRadius));
                    }
                    else
                    {
                        const float near = 1 - std::hypot(x - 1.5f * size, y - .5f * size) / (.48f * size);
                        opacity = near > 0 ? near * near * (3 - 2 * near) : 0;
                    }
                    unsigned char* texel = image->data(x, y);
                    texel[0] = texel[1] = texel[2] = 255;
                    texel[3] = static_cast<unsigned char>(std::clamp(opacity, 0.f, 1.f) * 255 + .5f);
                }
            return image;
        }
    }

    WaterSplashes::WaterSplashes(osg::Group* parent, Resource::ResourceSystem* resourceSystem)
        : mParent(parent)
        , mNode(new osg::Group)
        , mParticles(new osgParticle::ParticleSystem)
    {
        osg::ref_ptr<osgParticle::ParticleSystemUpdater> updater(new osgParticle::ParticleSystemUpdater);
        updater->addParticleSystem(mParticles);
        mNode->setName("Water Splashes");
        // Its bounds lag behind the drops, which are few and mostly in view.
        mParticles->setCullingActive(false);
        mNode->addChild(updater);
        mNode->addChild(mParticles);

        osg::ref_ptr<osg::StateSet> stateset(new osg::StateSet);
        stateset->setMode(GL_BLEND, osg::StateAttribute::ON);
        stateset->setMode(GL_CULL_FACE, osg::StateAttribute::OFF);
        osg::ref_ptr<osg::Texture2D> texture(new osg::Texture2D(createDrops()));
        texture->setWrap(osg::Texture::WRAP_S, osg::Texture::CLAMP_TO_EDGE);
        texture->setWrap(osg::Texture::WRAP_T, osg::Texture::CLAMP_TO_EDGE);
        resourceSystem->getSceneManager()->applyFilterSettings(texture);
        stateset->setTextureAttribute(0, texture, osg::StateAttribute::ON);
        osg::ref_ptr<osg::Depth> depth = new SceneUtil::AutoDepth;
        depth->setWriteMask(false);
        stateset->setAttributeAndModes(depth, osg::StateAttribute::ON);
        stateset->setRenderingHint(osg::StateSet::TRANSPARENT_BIN);
        osg::ref_ptr<SceneUtil::Material> material(new SceneUtil::Material);
        material->setAmbient(osg::Vec4f(1.f, 1.f, 1.f, 1.f));
        material->setDiffuse(osg::Vec4f(1.f, 1.f, 1.f, 1.f));
        material->setEmission(osg::Vec4f(0.f, 0.f, 0.f, 0.f));
        material->setSpecular(osg::Vec4f(0.f, 0.f, 0.f, 0.f));
        stateset->setAttributeAndModes(material, osg::StateAttribute::ON);
        mNode->setStateSet(stateset);
        resourceSystem->getSceneManager()->recreateShaders(mNode);
        mParent->addChild(mNode);
    }

    WaterSplashes::~WaterSplashes()
    {
        mParent->removeChild(mNode);
    }

    void WaterSplashes::add(const osg::Vec3f& position, const osg::Vec3f& velocity, float size, float growth,
        float alpha, float life, bool mist)
    {
        if (mParticles->numParticles() - mParticles->numDeadParticles() >= maxParticles)
            return;
        osgParticle::Particle* particle = mParticles->createParticle(nullptr);
        if (!particle)
            return;
        particle->setPosition(position);
        particle->setVelocity(velocity);
        particle->setSizeRange(osgParticle::rangef(size, size * growth));
        particle->setAlphaRange(osgParticle::rangef(alpha, 0.f));
        const osg::Vec4f color(mLight, 1.f);
        particle->setColorRange(osgParticle::rangev4(color, color));
        particle->setLifeTime(life);
        particle->setTextureTileRange(2, 1, mist ? 1 : 0, mist ? 2 : 1);
        particle->setAngle(osg::Vec3f(0, 0, random(-osg::PIf, osg::PIf)));
    }

    void WaterSplashes::burst(const osg::Vec3f& position, float radius, float strength)
    {
        osgParticle::ParticleSystem::ScopedWriteLock lock(*mParticles->getReadWriteMutex());
        const float wide = std::clamp(radius, 3.f, 80.f);
        const int drops = static_cast<int>(14 + 50 * strength * std::min(wide / 25.f, 1.5f));
        for (int i = 0; i < drops; ++i)
        {
            const float angle = random(-osg::PIf, osg::PIf);
            const osg::Vec3f out(std::cos(angle), std::sin(angle), 0.f);
            const float up = random(.3f, 1.f) * (120 + 260 * strength);
            add(position + out * (wide * random(.3f, 1.f)),
                out * (random(.2f, 1.f) * (30 + 100 * strength)) + osg::Vec3f(0, 0, up),
                random(6.f, 11.f) + std::min(wide, 30.f) * strength * random(.2f, .5f), 2.f, random(.8f, 1.f),
                2 * up / gravity + .15f, false);
        }
        for (int i = 0; i < drops / 3; ++i)
        {
            const float angle = random(-osg::PIf, osg::PIf);
            const osg::Vec3f out(std::cos(angle), std::sin(angle), 0.f);
            const float up = random(50.f, 90 + 170 * strength);
            add(position + out * (wide * random(0.f, .9f)), out * random(10.f, 60.f) + osg::Vec3f(0, 0, up),
                wide * .4f + 6, 2.4f, .3f + .25f * strength, 2 * up / gravity + .3f, true);
        }
    }

    void WaterSplashes::spray(const osg::Vec3f& position, float radius, const osg::Vec3f& velocity)
    {
        osgParticle::ParticleSystem::ScopedWriteLock lock(*mParticles->getReadWriteMutex());
        osg::Vec3f along(velocity.x(), velocity.y(), 0.f);
        const float speed = along.normalize();
        const float strength = std::min(speed / 350.f, 1.f);
        const osg::Vec3f side(-along.y(), along.x(), 0.f);
        const float wide = std::clamp(radius, 5.f, 60.f);
        const int drops = 5 + static_cast<int>(11 * strength);
        for (int i = 0; i < drops; ++i)
        {
            const float across = random(-1.f, 1.f);
            const float up = random(.3f, 1.f) * (70 + 130 * strength);
            // Every fourth is mist.
            const bool mist = i % 4 == 3;
            add(position + side * (across * wide * .7f) + along * (wide * random(-.2f, .6f)),
                along * (speed * random(.2f, .7f)) + side * (across * 70 * strength) + osg::Vec3f(0, 0, up),
                mist ? 8 + 6 * strength : random(5.f, 8.f + 4 * strength), 2.f, mist ? .35f : random(.7f, 1.f),
                2 * up / gravity + .1f, mist);
        }
    }

    void WaterSplashes::update(float dt)
    {
        if (mParticles->numParticles() == mParticles->numDeadParticles())
            return;
        osgParticle::ParticleSystem::ScopedWriteLock lock(*mParticles->getReadWriteMutex());
        for (int i = 0; i < mParticles->numParticles(); ++i)
        {
            osgParticle::Particle* particle = mParticles->getParticle(i);
            if (!particle->isAlive())
                continue;
            if (particle->getPosition().z() < -4.f)
                particle->kill();
            else
                particle->setVelocity(particle->getVelocity() - osg::Vec3f(0, 0, gravity * dt));
        }
    }

    void WaterSplashes::clear()
    {
        osgParticle::ParticleSystem::ScopedWriteLock lock(*mParticles->getReadWriteMutex());
        for (int i = 0; i < mParticles->numParticles(); ++i)
            if (mParticles->getParticle(i)->isAlive())
                mParticles->getParticle(i)->kill();
    }
}
