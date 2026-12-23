#include "spellvolume.hpp"

#include <algorithm>
#include <string>

#include <osg/BlendFunc>
#include <osg/StateSet>

#include <components/misc/strings/lower.hpp>

#include "nodecallback.hpp"

namespace SceneUtil
{
    namespace
    {
        class StartCallback : public NodeCallback<StartCallback, SpellVolume*>
        {
        public:
            void operator()(SpellVolume* node, osg::NodeVisitor* nv)
            {
                if (node->getStart() < 0 && nv->getFrameStamp())
                    node->setStart(nv->getFrameStamp()->getSimulationTime());
                traverse(node, nv);
            }
        };
    }

    std::optional<SpellVolume::Look> SpellVolume::lookOf(std::string_view model)
    {
        std::string name(model.substr(model.find_last_of("/\\") + 1));
        name.resize(std::min(name.size(), name.find_last_of('.')));
        Misc::StringUtils::lowerCaseInPlace(name);
        const auto has = [&](std::string_view word) { return name.find(word) != std::string::npos; };

        Look look;
        if (name == "fire_shield" || name == "frost_shield" || name == "lightning_shield")
            look.mPhase = Phase::Shield;
        else if (name == "lightning_area" || name.starts_with("magic_area"))
            look.mPhase = Phase::Area;
        else if (name.starts_with("magic_target"))
            look.mPhase = Phase::Bolt;
        else if (name.starts_with("magic_cast"))
            look.mPhase = Phase::Cast;
        else if (name.starts_with("magic_hit") || name == "lightningbolts" || name == "frost_hit" || name == "cure_hit"
            || name == "absorb" || name == "magic_reflect" || name == "magic_summon" || name == "soultraphit")
            look.mPhase = Phase::Hit;
        else
            return {};

        if (has("_dst") || has("fire"))
        {
            look.mSchool = School::Fire;
            look.mHue = { 1.f, 0.5f, 0.16f };
        }
        else if (has("frost"))
        {
            look.mSchool = School::Frost;
            look.mHue = { 0.45f, 0.75f, 1.f };
        }
        else if (has("lightning") || name.ends_with("_l"))
        {
            look.mSchool = School::Shock;
            look.mHue = { 0.42f, 0.52f, 1.f };
        }
        else if (has("poison"))
        {
            look.mSchool = School::Poison;
            look.mHue = { 0.6f, 0.85f, 0.15f };
        }
        else if (has("rest") || has("cure") || has("fortify"))
        {
            look.mSchool = School::Restoration;
            look.mHue = { 1.f, 0.72f, 0.28f };
        }
        else if (has("conjure") || has("summon"))
        {
            look.mSchool = School::Conjuration;
            look.mHue = { 1.f, 0.7f, 0.3f };
        }
        else if (has("_ill"))
        {
            look.mSchool = School::Illusion;
            look.mHue = { 0.3f, 1.f, 0.65f };
        }
        else if (has("drain") || has("absorb"))
        {
            look.mSchool = School::Drain;
            look.mHue = { 0.9f, 0.07f, 0.1f };
        }
        else if (has("myst") || has("soultrap"))
            look.mHue = { 1.f, 0.35f, 0.85f };
        else if (has("levitate"))
            look.mHue = { 0.7f, 0.65f, 1.f };
        else
            look.mHue = { 0.75f, 0.35f, 1.f };
        return look;
    }

    SpellVolume::SpellVolume(const Look& look, double duration, float strength)
        : mLook(look)
        , mDuration(duration)
        , mStrength(strength)
    {
        osg::ref_ptr<osg::Vec3Array> corners = new osg::Vec3Array(osg::Array::BIND_PER_VERTEX);
        for (unsigned i = 0; i < 8; ++i)
            corners->push_back(osg::Vec3f(i & 1 ? 1.f : -1.f, i & 2 ? 1.f : -1.f, i & 4 ? 1.f : -1.f));
        setVertexArray(corners);
        // Wound to be seen from inside: only its far sides are drawn, so that
        // it still shows when the viewer stands in it.
        osg::ref_ptr<osg::DrawElementsUShort> sides = new osg::DrawElementsUShort(osg::PrimitiveSet::TRIANGLES);
        for (const unsigned short i : { 0, 1, 3, 0, 3, 2, 4, 6, 7, 4, 7, 5, 0, 4, 5, 0, 5, 1, 2, 3, 7, 2, 7, 6, 0, 2, 6, 0,
                 6, 4, 1, 5, 7, 1, 7, 3 })
            sides->push_back(i);
        addPrimitiveSet(sides);
        setUseDisplayList(false);
        osg::StateSet* state = getOrCreateStateSet();
        state->setMode(GL_BLEND, osg::StateAttribute::ON);
        state->setAttributeAndModes(new osg::BlendFunc(osg::BlendFunc::ONE, osg::BlendFunc::ONE_MINUS_SRC_ALPHA));
        state->setMode(GL_CULL_FACE, osg::StateAttribute::ON);
        state->setRenderingHint(osg::StateSet::TRANSPARENT_BIN);
        addUpdateCallback(new StartCallback);
    }
}
