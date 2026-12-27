#ifndef OPENMW_COMPONENTS_SCENEUTIL_SKIRT_H
#define OPENMW_COMPONENTS_SCENEUTIL_SKIRT_H

#include <osg/Matrixd>
#include <osg/Matrixf>
#include <osg/Vec3f>

#include <array>
#include <cstdint>
#include <mutex>

namespace SceneUtil
{
    class Skeleton;
    class Bone;

    /// What a robe or skirt hangs from instead of the legs: strands around the hips, each of a few stiff pieces. The
    /// legs push them outwards, and they fall back. One for each skeleton, so that all parts of a garment, which are
    /// models of their own, stay together.
    class Skirt
    {
    public:
        static constexpr int sStrands = 8;
        static constexpr int sPieces = 3;
        static constexpr int sBones = sStrands * sPieces;
        // Below the hips: where the strands begin and how long a piece is.
        static constexpr float sTop = 4.f;
        static constexpr float sPiece = 14.f;

        /// Looks up its bones, so not while others use the skeleton.
        explicit Skirt(Skeleton& skeleton);

        /// Whether the skeleton has legs.
        bool valid() const { return mValid; }

        /// Where the hips are. Rows: right, forwards, up, place. down: level with the hips, along the legs.
        static osg::Matrixf hips(const osg::Vec3f& left, const osg::Vec3f& right, const osg::Vec3f& down);
        /// A piece while its wearer stands still, relative to the hips.
        static osg::Matrixf rest(int strand, int piece);

        struct Pose
        {
            // In the space of the skeleton.
            std::array<osg::Matrixf, sBones> mPieces;
            // How much of it to use: 0 far away, or if the legs are not below the body.
            float mShare = 0;
            // Changes with the pose. Never 0.
            std::uint64_t mRevision = 1;
        };

        /// Once a frame it moves, and then stays as it is for all who ask.
        const Pose& advance(double time, const osg::Matrixd& worldFromSkeleton, const osg::Vec3f& wind, float strength);

    private:
        struct Node
        {
            // From the middle of the hips, in the directions of the skeleton.
            osg::Vec3f mPlace;
            osg::Vec3f mSpeed;
        };
        // From the hip to the knee, or from the knee to the ankle.
        struct Limb
        {
            osg::Vec3f mFrom;
            osg::Vec3f mTo;
            float mFromRadius;
            float mToRadius;
        };

        void step(float passed, const osg::Matrixf& hips, const osg::Vec3f& air);
        void writePose(const osg::Vec3f& middle);

        std::array<const Bone*, 6> mBones{};
        bool mValid = false;
        std::mutex mMutex;
        double mTime = -1;
        osg::Vec3d mMiddle;
        osg::Vec3d mForwards;
        osg::Vec3f mSpeed;
        float mUpright = 1;
        std::array<Limb, 4> mLimbs{};
        // The first of each strand is fixed to the hips.
        std::array<std::array<Node, sPieces + 1>, sStrands> mNodes{};
        Pose mPose;
    };
}

#endif
