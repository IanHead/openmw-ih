#ifndef GAME_MWRENDER_VIEWBOB_H
#define GAME_MWRENDER_VIEWBOB_H

#include <osg/Vec3f>

namespace MWRender
{
    /// The view of somebody who walks, in first person: down on each footfall, and round a lying figure of
    /// eight in two steps. After the Lua mod "Smooth View Bob" by the author of this fork.
    class ViewBob
    {
    public:
        struct Walk
        {
            float mSpeed = 0;
            bool mOnGround = false;
            bool mSneaking = false;
        };

        /// A foot of the player's animation touches the ground.
        void footfall(bool left, const Walk& walk);

        void update(float duration, const Walk& walk);

        /// At once, as for another point of view.
        void reset();

        /// Up, in world units.
        float getHeight() const { return mHeight; }
        /// Pitch, roll and yaw in radians, as Camera has them.
        const osg::Vec3f& getTurn() const { return mTurn; }

    private:
        // Both steps are once round, a left footfall at 0 and a right one at pi.
        float mPhase = 0;
        float mStepInterval = 0.45f;
        float mSinceFootfall = 1e6f;
        float mSpeed = 0;
        float mWeight = 0;
        float mHeight = 0;
        osg::Vec3f mTurn;
    };
}

#endif
