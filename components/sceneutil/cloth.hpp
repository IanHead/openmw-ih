#ifndef OPENMW_COMPONENTS_SCENEUTIL_CLOTH_H
#define OPENMW_COMPONENTS_SCENEUTIL_CLOTH_H

#include <osg/BoundingBox>
#include <osg/Geometry>
#include <osg/Matrixd>
#include <osg/Vec2f>
#include <osg/Vec3f>

#include <array>
#include <atomic>
#include <functional>
#include <memory>
#include <optional>
#include <vector>

namespace SceneUtil
{
    // [Shaders] vulkan cloth: flags and banners that hang from their upper edge
    // blow in the wind as cloth does, in place of the few swings the game's
    // models repeat. A thread of
    // their own moves them; all else belongs to the thread that culls.

    // The wind that blows on all of them. In game units and seconds.
    class ClothWind
    {
    public:
        // way: where it blows to, level and of length 1. speed: its mean.
        void advance(double time, const osg::Vec3d& way, double speed);
        double speed() const { return mSpeed; }
        const osg::Vec3d& way() const { return mWay; }
        // Gusts that cross the land with the wind.
        osg::Vec3f gustAt(const osg::Vec3d& place) const;
        // With the small whirls within such a gust.
        osg::Vec3f at(const osg::Vec3d& place, const osg::Vec3f& gust) const;

    private:
        double mTime = -1, mSpeed = 0, mBlown = 0;
        osg::Vec3d mWay{ 0, 1, 0 };
    };

    // How a flag is cut, read from the model: a rectangle whose upper edge is held.
    struct ClothPattern
    {
        osg::Vec3f mCorner, mAcross, mDown; // An upper corner; the two edges from there.
        struct Side
        {
            float mFacing = 1; // Along or against mAcross ^ mDown.
            // For each set of texture coordinates: at the corner, along both edges.
            std::vector<std::optional<std::array<osg::Vec2f, 3>>> mUV;
        };
        std::vector<Side> mSides;

        // rest: where the vertices of the source are when nothing moves them,
        // turned as in the world; down: where its lower edge is from there.
        // None if it isn't a flat rectangle that hangs.
        static std::shared_ptr<const ClothPattern> read(
            const osg::Geometry& source, const std::vector<osg::Vec3f>& rest, osg::Vec3f down);
    };

    class Cloth
    {
    public:
        static constexpr int Columns = 11, Rows = 17, Count = Columns * Rows;

        // Edges in the world, and where the corner is.
        Cloth(const osg::Vec3d& corner, const osg::Vec3f& across, const osg::Vec3f& down, const ClothWind& wind);

        // How far until something solid, from a place, at most to another; 0 to 1.
        using Probe = std::function<float(const osg::Vec3f& from, const osg::Vec3f& to)>;
        void probe(const Probe& probe);

        // False if no time has passed. coarse: far away, half the steps do.
        bool advance(double time, const ClothWind& wind, bool coarse);

        const osg::Vec3d& corner() const { return mCorner; }
        // From the corner, in the world.
        osg::Vec3f position(int index) const { return { mX[index], mY[index], mZ[index] }; }
        osg::Vec3f normal(int index) const { return { mNX[index], mNY[index], mNZ[index] }; }

    private:
        using Values = std::array<float, Count>;
        void step(float h);
        void normals();
        void keepClear();

        osg::Vec3d mCorner;
        osg::Vec3f mAcrossWay, mDownWay, mFront;
        float mWidth, mHeight, mCellX, mCellY;
        alignas(32) Values mX, mY, mZ, mPX, mPY, mPZ, mNX, mNY, mNZ, mWX, mWY, mWZ;
        double mTime = -1, mLeft = 0;

        // Room to both faces of it at 3 by 5 places, and past its two edges.
        static constexpr int Across = 3, Heights = 5;
        std::array<std::array<float, Across * Heights>, 2> mRoom{};
        std::array<std::array<float, Heights>, 2> mBeside{};
        bool mFree = true;
        float mOpen = 1; // How freely the wind blows through it: less by a wall.
    };

    // One flag as it is drawn, in place of the model's own shape.
    class ClothBody
    {
    public:
        // The wind, whether there are any, and what tells them of walls: set
        // before each cull.
        static ClothWind& wind();
        static void setEnabled(bool enabled);
        static bool enabled();
        static void setProbe(Cloth::Probe probe);

        ClothBody(std::shared_ptr<const ClothPattern> pattern, const osg::Vec3d& origin,
            const osg::Matrixd& worldFromLocal, const osg::Geometry& source);
        ~ClothBody();

        const osg::Matrixd& worldFromLocal() const { return mWorldFromLocal; }
        // All it can reach, in its own space.
        const osg::BoundingBox& reach() const { return mReach; }
        // Once each frame. The one before stays as it was for as long as that
        // is still being drawn.
        osg::Geometry& next(double time, double distance);
        osg::Geometry& current();

    private:
        struct Shared;
        std::shared_ptr<Shared> mShared;
        osg::Matrixd mWorldFromLocal;
        osg::BoundingBox mReach;
        unsigned mCurrent = 0;
        bool mWritten = false;
        double mProbed = -1;
        unsigned mProbes = 0;
    };
}

#endif
