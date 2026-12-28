#ifndef OPENMW_COMPONENTS_SCENEUTIL_SWING_H
#define OPENMW_COMPONENTS_SCENEUTIL_SWING_H

#include <osg/Geometry>
#include <osg/Matrixd>
#include <osg/Matrixf>
#include <osg/Vec3d>
#include <osg/Vec3f>

#include <array>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace SceneUtil
{
    /// Hair, robes, skirts and wide sleeves that lag behind and swing as their wearer moves. No cloth is simulated:
    /// a few weights on damped springs move what hangs free, the more the further it hangs. How free a vertex hangs
    /// is worked out from the shape of the model.
    ///
    /// What hangs around the legs follows a Skirt; the rest is moved by weights.
    ///
    /// Each weight acts as one more bone in the skinning, one that only shifts: its matrix has no rotation, so its
    /// share comes on top of those of the real bones, which already add up to 1.
    struct SwingWeights
    {
        struct Weight
        {
            // At the joint of this bone; -1 is the space of the model itself.
            int mBone = -1;
            osg::Vec3f mTip;
            // Away from the body, where it has room. Zero if any way is as good.
            osg::Vec3f mOut;
            // How far it may swing, and how far of that towards the body.
            float mReach = 1;
            float mInwards = 1;
            // Per second, share of critical damping, pull of the air per second.
            float mFrequency = 1.5f;
            float mDamping = 0.35f;
            float mDrag = 1;
            // How much it goes on hanging down when the body leans.
            float mGravity = 0;
        };
        struct Influence
        {
            // One of all(): of the weights, then of the legs, then of the pieces of a Skirt, then of the sleeves.
            std::uint32_t mVertex;
            std::uint32_t mWeight;
            float mShare;
        };

        std::vector<Weight> mWeights;
        std::vector<Influence> mInfluences;

        // A robe or skirt. As much as a vertex hangs free, it follows the strands of a Skirt instead of its own bones.
        // Its share of each of those is taken away again by one that is their opposite.
        std::vector<std::uint32_t> mLegs;
        // From the model to each piece as it hangs at rest. Empty if this isn't a skirt.
        std::vector<osg::Matrixf> mPieces;

        // A tube around a forearm, in two stiff pieces from the elbow to the cuff. As with a skirt, it takes the place
        // of the bones as far as it is loose. Four influences each: the opposites of the two bones, the two pieces.
        struct Sleeve
        {
            static constexpr std::size_t sInfluences = 4;
            int mForearm = -1;
            int mHand = -1;
            // At the elbow, halfway and at the cuff: along the forearm, the middle of the tube off the bone, and how
            // far it can move before it meets the arm.
            std::array<float, 3> mAlong{};
            std::array<osg::Vec3f, 3> mMiddle{};
            std::array<float, 3> mRoom{};
            // From the model to each piece.
            std::array<osg::Matrixf, 2> mPieces;
        };
        std::vector<Sleeve> mSleeves;

        std::size_t firstSleeve() const { return mWeights.size() + mLegs.size() + mPieces.size(); }
        std::size_t all() const { return firstSleeve() + mSleeves.size() * Sleeve::sInfluences; }
    };

    struct SwingBone
    {
        std::string mName;
        osg::Matrixf mInvBind;
    };

    /// A robe, a skirt or wide sleeves. influences: bone and share for each vertex. Null if nothing hangs free.
    std::shared_ptr<const SwingWeights> findLooseGarment(const osg::Geometry& geometry, std::span<const SwingBone> bones,
        std::span<const std::vector<std::pair<std::size_t, float>>> influences);

    /// Hair, which is one stiff piece on the head. Null if it is short.
    std::shared_ptr<const SwingWeights> findLooseHair(const osg::Geometry& geometry, const osg::Matrixf& headFromModel);

    /// Puts those that swing in place of the parts of a hair model that hang free.
    /// @param mask for the parts, which no longer have the actor as a parent when they are drawn as they are.
    /// @return the node to use from now on, as the model may be such a part itself.
    osg::ref_ptr<osg::Node> loosenHair(osg::ref_ptr<osg::Node> hair, unsigned int mask);

    class Swing
    {
    public:
        // Once a frame, before anything is culled. wind: in units a second.
        static void beginFrame(bool enabled, double time, const osg::Vec3d& eye, const osg::Vec3f& wind);
        static double time();
        static const osg::Vec3f& wind();
        /// Share of the swing at this place: 1 close to the viewer, 0 from a little further on.
        static float strength(const osg::Vec3d& place);

        explicit Swing(std::shared_ptr<const SwingWeights> weights);

        /// Once a frame. bones: matrices of the joints in the space of the skeleton (or null).
        /// @return whether the shifts changed.
        bool advance(std::span<const osg::Matrixf* const> bones, const osg::Matrixd& worldFromSkeleton, float strength);
        /// To the plain pose.
        bool rest();

        const std::vector<osg::Vec3f>& shifts() const { return mShifts; }

        struct SleevePose
        {
            // From the model to the skeleton, and how much of it to use.
            std::array<osg::Matrixf, 2> mPieces;
            float mShare = 0;
        };
        const std::vector<SleevePose>& sleeves() const { return mSleevePoses; }

    private:
        struct SleeveState
        {
            // Halfway and at the cuff. Off the bone, in the directions of the skeleton.
            struct Node
            {
                osg::Vec3d mPlace;
                osg::Vec3f mBoneSpeed;
                osg::Vec3f mOff;
                osg::Vec3f mSpeed;
            };
            std::array<Node, 2> mNodes;
            bool mFresh = true;
        };
        void advanceSleeve(std::size_t index, std::span<const osg::Matrixf* const> bones,
            const osg::Matrixd& worldFromSkeleton, const osg::Matrixd& skeletonFromWorld, float passed, bool fresh,
            float strength);

        struct State
        {
            osg::Vec3d mPlace;
            osg::Vec3f mSpeed;
            osg::Vec3f mShift;
            osg::Vec3f mShiftSpeed;
        };
        std::shared_ptr<const SwingWeights> mWeights;
        std::vector<State> mStates;
        std::vector<osg::Vec3f> mShifts;
        std::vector<SleeveState> mSleeves;
        std::vector<SleevePose> mSleevePoses;
        double mTime = -1;
    };
}

#endif
