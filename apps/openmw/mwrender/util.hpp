#ifndef OPENMW_MWRENDER_UTIL_H
#define OPENMW_MWRENDER_UTIL_H

#include <components/vfs/pathutil.hpp>

#include <osg/NodeCallback>

#include <string_view>

namespace osg
{
    class Group;
    class Node;
}

namespace Resource
{
    class ResourceSystem;
}

namespace MWRender
{
    // Overrides the texture of nodes in the mesh that had the same NiTexturingProperty as the first NiTexturingProperty
    // of the .NIF file's root node, if it had a NiTexturingProperty. Used for applying "particle textures" to magic
    // effects.
    void overrideFirstRootTexture(
        VFS::Path::NormalizedView texture, Resource::ResourceSystem* resourceSystem, osg::Node& node);

    void overrideTexture(VFS::Path::NormalizedView texture, Resource::ResourceSystem* resourceSystem, osg::Node& node);

    // Node callback to entirely skip the traversal.
    class NoTraverseCallback : public osg::NodeCallback
    {
    public:
        void operator()(osg::Node* node, osg::NodeVisitor* nv) override
        {
            // no traverse()
        }
    };

    bool shouldAddMSAAIntermediateTarget();

    // Hides one of the game's spell models and has a shader draw a new effect in its place (SceneUtil::SpellVolume).
    // Any other model stays. length: how long the original lasts in seconds; scale: that of the parent;
    // worn: stays on somebody for as long as an effect works on them.
    // Returns whether it did.
    bool replaceSpellModel(osg::Group& parent, osg::Node& original, std::string_view model, double length, bool loop,
        float scale = 1.f, bool worn = false);
}

#endif
