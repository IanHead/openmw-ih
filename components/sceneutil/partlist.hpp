#ifndef OPENMW_COMPONENTS_SCENEUTIL_PARTLIST_H
#define OPENMW_COMPONENTS_SCENEUTIL_PARTLIST_H

#include <cstdint>
#include <vector>

#include <osg/BoundingSphere>
#include <osg/Matrix>
#include <osg/NodeVisitor>
#include <osg/ref_ptr>

namespace osg
{
    class Drawable;
    class Group;
    class StateSet;
}

namespace osgUtil
{
    class CullVisitor;
}

namespace SceneUtil
{
    class RigGeometry;

    /// What an actor consists of, gathered from its nodes once a frame. The main view, each shadow map and the
    /// reflection of that frame take the parts from here instead of walking all bones again: a walk works out the
    /// view volume anew for every single bone.
    ///
    /// Parts that do more than being drawn (particles, lights, hair, whatever has a cull callback) are walked as ever.
    class PartList
    {
    public:
        static void setEnabled(bool enabled);
        static bool enabled();

        /// Instead of traversing the children of `root` with a cull visitor that has already accepted it.
        void cull(osg::Group& root, osgUtil::CullVisitor& visitor);

        /// Ahead of it, once everything below `root` has been updated. For several actors at the same time: leaves
        /// alone what they may share.
        void gather(osg::Group& root, unsigned traversal);

    private:
        struct Joint
        {
            osg::Matrixd mPlace; // In the space of the root.
            osg::ref_ptr<osg::RefMatrix> mModelView; // In the current view.
            std::uint64_t mView = 0;
        };

        struct Part
        {
            osg::Node* mNode = nullptr;
            osg::Drawable* mDrawable = nullptr; // Drawn as it is.
            RigGeometry* mRig = nullptr; // Skinned; else, without either, walked.
            unsigned mJoint = 0;
            unsigned mFirstState = 0, mStates = 0;
            unsigned mFirstNode = 0, mNodes = 0; // Those above it.
            unsigned mFirstMask = 0, mMasks = 0;
            osg::BoundingSphere mBound; // In the space of the root.
            bool mBounded = false; // Whether that is known.
        };

        void add(osg::Node& node, unsigned joint);
        void addPart(Part part, osg::Node& node, unsigned joint);
        osg::RefMatrix* modelView(Joint& joint, const osg::RefMatrix& root);

        std::vector<Joint> mJoints;
        std::vector<Part> mParts;
        std::vector<osg::StateSet*> mStates;
        std::vector<osg::Node*> mNodes;
        std::vector<osg::Node::NodeMask> mMasks;

        // While gathering: what is above the current node.
        std::vector<osg::StateSet*> mStateStack;
        osg::NodePath mPath;
        std::vector<osg::Node::NodeMask> mMaskStack;

        unsigned mTraversal = 0;
        bool mGathered = false;
        std::uint64_t mView = 0;
    };
}

#endif
