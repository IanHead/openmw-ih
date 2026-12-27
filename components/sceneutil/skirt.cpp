#include "skirt.hpp"

#include "skeleton.hpp"

#include <algorithm>
#include <cmath>

namespace SceneUtil
{
    namespace
    {
        // Half the distance between the legs, and how thick they are with some cloth around them.
        constexpr float sApart = 5.f;
        constexpr float sThigh = 6.5f;
        constexpr float sKnee = 5.f;
        constexpr float sAnkle = 4.5f;
        constexpr float sLeg = 46.f;

        float smooth(float x)
        {
            x = std::clamp(x, 0.f, 1.f);
            return x * x * (3.f - 2.f * x);
        }

        // Relative to the hips, level.
        osg::Vec3f outwards(int strand)
        {
            const float angle = strand * 2.f * osg::PIf / Skirt::sStrands;
            return osg::Vec3f(std::sin(angle), std::cos(angle), 0);
        }

        // Around both legs of someone who stands, a little wider towards the hem.
        const osg::Vec3f& restNode(int strand, int node)
        {
            static const auto nodes = [] {
                std::array<std::array<osg::Vec3f, Skirt::sPieces + 1>, Skirt::sStrands> result;
                for (int i = 0; i < Skirt::sStrands; ++i)
                    for (int j = 0; j <= Skirt::sPieces; ++j)
                    {
                        const osg::Vec3f out = outwards(i);
                        const float depth = Skirt::sTop + j * Skirt::sPiece;
                        const float leg = sThigh + (sAnkle - sThigh) * std::min(depth / sLeg, 1.f);
                        result[i][j] = out * (std::abs(out.x()) * sApart + leg + 1.f + depth * 0.08f)
                            - osg::Vec3f(0, 0, depth);
                    }
                return result;
            }();
            return nodes[strand][node];
        }

        // Rows: across, outwards, up, place. node: where each one is, by strand and number.
        template <class Nodes>
        osg::Matrixf piece(const Nodes& node, int strand, int number)
        {
            const osg::Vec3f from = node(strand, number);
            const osg::Vec3f to = node(strand, number + 1);
            osg::Vec3f up = from - to;
            up.normalize();
            // Out is away from the cloth between its neighbours, so that it turns with them.
            osg::Vec3f out = up
                ^ (node((strand + 1) % Skirt::sStrands, number + 1)
                    - node((strand + Skirt::sStrands - 1) % Skirt::sStrands, number + 1));
            if (out.length2() < 1.f || out * to < 0.f)
                out = to;
            out -= up * (out * up);
            out.normalize();
            const osg::Vec3f side = out ^ up;
            return osg::Matrixf(side.x(), side.y(), side.z(), 0, out.x(), out.y(), out.z(), 0, up.x(), up.y(), up.z(), 0,
                from.x(), from.y(), from.z(), 1);
        }
    }

    Skirt::Skirt(Skeleton& skeleton)
    {
        const char* const names[]
            = { "bip01 l thigh", "bip01 l calf", "bip01 l foot", "bip01 r thigh", "bip01 r calf", "bip01 r foot" };
        for (std::size_t i = 0; i < mBones.size(); ++i)
            mBones[i] = skeleton.getBone(names[i]);
        mValid = std::ranges::all_of(mBones, [](const Bone* bone) { return bone != nullptr; });
    }

    osg::Matrixf Skirt::hips(const osg::Vec3f& left, const osg::Vec3f& right, const osg::Vec3f& down)
    {
        osg::Vec3f side = right - left;
        side -= down * (side * down);
        side.normalize();
        const osg::Vec3f front = side ^ down;
        const osg::Vec3f middle = (left + right) * 0.5f;
        return osg::Matrixf(side.x(), side.y(), side.z(), 0, front.x(), front.y(), front.z(), 0, -down.x(), -down.y(),
            -down.z(), 0, middle.x(), middle.y(), middle.z(), 1);
    }

    osg::Matrixf Skirt::rest(int strand, int number)
    {
        return piece(restNode, strand, number);
    }

    const Skirt::Pose& Skirt::advance(
        double time, const osg::Matrixd& worldFromSkeleton, const osg::Vec3f& wind, float strength)
    {
        const std::lock_guard<std::mutex> lock(mMutex);
        if (time == mTime)
            return mPose;
        const float passed = static_cast<float>(time - mTime);
        bool fresh = mTime < 0 || passed < 0.f || passed > 0.25f;
        mTime = time;

        std::array<osg::Vec3f, 6> joints;
        for (std::size_t i = 0; i < joints.size(); ++i)
            joints[i] = mBones[i]->mMatrixInSkeletonSpace.getTrans();
        const osg::Vec3f middle = (joints[0] + joints[3]) * 0.5f;
        const osg::Matrixf hips = Skirt::hips(joints[0] - middle, joints[3] - middle, osg::Vec3f(0, 0, -1));
        // It hangs in the way that the model was made for if its wearer sits, swims or lies.
        float upright = 1;
        for (int i = 0; i < 2; ++i)
        {
            const osg::Vec3f* const leg = &joints[i * 3];
            mLimbs[i * 2] = { leg[0] - middle, leg[1] - middle, sThigh, sKnee };
            mLimbs[i * 2 + 1] = { leg[1] - middle, leg[2] - middle, sKnee, sAnkle };
            osg::Vec3f thigh = leg[1] - leg[0];
            thigh.normalize();
            upright = std::min(upright, smooth((-thigh.z() - 0.1f) / 0.35f));
        }

        // Units and directions of the skeleton, but at rest in the world.
        const osg::Matrixd skeletonFromWorld = osg::Matrixd::inverse(worldFromSkeleton);
        const auto direction = [&](const osg::Vec3d& v) {
            return osg::Vec3f(osg::Matrixd::transform3x3(v, skeletonFromWorld));
        };
        const osg::Vec3d place = osg::Vec3d(middle) * worldFromSkeleton;
        osg::Vec3d forwards = osg::Matrixd::transform3x3(osg::Vec3d(0, 1, 0), worldFromSkeleton);
        forwards.normalize();
        const osg::Vec3f moved = direction(place - mMiddle);
        fresh |= moved.length() > std::max(100.f, 3000.f * passed);
        // The wearer's own speed, steadied, as steps of the physics are not in time with the frames.
        osg::Vec3f gained;
        if (fresh)
        {
            mSpeed = osg::Vec3f();
            mUpright = upright;
            for (int i = 0; i < sStrands; ++i)
                for (int j = 0; j <= sPieces; ++j)
                    mNodes[i][j] = { osg::Matrixf::transform3x3(restNode(i, j), hips), osg::Vec3f() };
        }
        else
        {
            const osg::Vec3f before = mSpeed;
            mSpeed += (moved / passed - mSpeed) * (1.f - std::exp(-passed / 0.04f));
            gained = mSpeed - before;
            mUpright += (upright - mUpright) * (1.f - std::exp(-passed / 0.08f));
        }

        if (!fresh)
        {
            // It stays behind a little as its wearer turns, and carries on as it was going.
            const osg::Vec3f was = direction(mForwards);
            const float turn = std::clamp(std::atan2(was.x(), was.y()) * 0.4f, -0.3f, 0.3f);
            const float c = std::cos(turn), s = std::sin(turn);
            const auto turned
                = [&](const osg::Vec3f& v) { return osg::Vec3f(v.x() * c + v.y() * s, v.y() * c - v.x() * s, v.z()); };
            for (auto& strand : mNodes)
                for (Node& node : strand)
                {
                    node.mPlace = turned(node.mPlace);
                    node.mSpeed = turned(node.mSpeed) - gained * 0.6f;
                }
            osg::Vec3f air = direction(wind) - mSpeed;
            if (const float length = air.length(); length > 450.f)
                air *= 450.f / length;
            const int steps = std::clamp(static_cast<int>(std::ceil(passed * 120.f)), 1, 30);
            for (int i = 0; i < steps; ++i)
                step(passed / steps, hips, air);
        }
        mMiddle = place;
        mForwards = forwards;

        mPose.mShare = strength * smooth(mUpright);
        writePose(middle);
        ++mPose.mRevision;
        return mPose;
    }

    void Skirt::step(float passed, const osg::Matrixf& hips, const osg::Vec3f& air)
    {
        // Per second squared: its weight brings it back, and close to the waist also how it is made.
        constexpr float stiff[] = { 0.f, 190.f, 90.f, 60.f };
        constexpr float drag = 1.5f;

        std::array<std::array<osg::Vec3f, sPieces + 1>, sStrands> before;
        for (int i = 0; i < sStrands; ++i)
            for (int j = 0; j <= sPieces; ++j)
            {
                Node& node = mNodes[i][j];
                const osg::Vec3f rest = osg::Matrixf::transform3x3(restNode(i, j), hips);
                if (j == 0)
                {
                    node = { rest, osg::Vec3f() };
                    continue;
                }
                before[i][j] = node.mPlace;
                node.mSpeed += ((rest - node.mPlace) * stiff[j] + air * drag) * passed;
                node.mSpeed /= 1.f + (0.5f * std::sqrt(stiff[j]) + drag) * passed;
                node.mPlace += node.mSpeed * passed;
            }

        for (int round = 0; round < 2; ++round)
        {
            // Cloth between two strands pulls once it is taut.
            for (int j = 1; j <= sPieces; ++j)
                for (int i = 0; i < sStrands; ++i)
                {
                    const int next = (i + 1) % sStrands;
                    const float longest = (restNode(i, j) - restNode(next, j)).length() * 1.3f;
                    osg::Vec3f& a = mNodes[i][j].mPlace;
                    osg::Vec3f& b = mNodes[next][j].mPlace;
                    const osg::Vec3f way = b - a;
                    if (const float length = way.length(); length > longest)
                    {
                        const osg::Vec3f correction = way * (0.5f * (length - longest) / length);
                        a += correction;
                        b -= correction;
                    }
                }
            for (int i = 0; i < sStrands; ++i)
                for (int j = 1; j <= sPieces; ++j)
                {
                    const osg::Vec3f& above = mNodes[i][j - 1].mPlace;
                    osg::Vec3f& place = mNodes[i][j].mPlace;
                    osg::Vec3f way = place - above;
                    if (way.normalize() > 1e-3f)
                        place = above + way * (restNode(i, j) - restNode(i, j - 1)).length();
                }
        }

        for (int i = 0; i < sStrands; ++i)
        {
            const osg::Vec3f out = osg::Matrixf::transform3x3(outwards(i), hips);
            for (int j = 1; j <= sPieces; ++j)
            {
                Node& node = mNodes[i][j];
                node.mSpeed = (node.mPlace - before[i][j]) / passed;
                // Outside of whatever part of the legs is at its height.
                float room = 2;
                for (const Limb& limb : mLimbs)
                {
                    constexpr float around = 4.f;
                    const float rise = limb.mTo.z() - limb.mFrom.z();
                    float first = 0, last = 1;
                    if (std::abs(rise) > 0.01f)
                    {
                        const float a = (node.mPlace.z() - around - limb.mFrom.z()) / rise;
                        const float b = (node.mPlace.z() + around - limb.mFrom.z()) / rise;
                        first = std::max(first, std::min(a, b));
                        last = std::min(last, std::max(a, b));
                    }
                    else if (std::abs(node.mPlace.z() - limb.mFrom.z()) > around)
                        continue;
                    if (first > last)
                        continue;
                    for (const float t : { first, last })
                        room = std::max(room,
                            (limb.mFrom + (limb.mTo - limb.mFrom) * t) * out + limb.mFromRadius
                                + (limb.mToRadius - limb.mFromRadius) * t);
                }
                if (const float into = room - node.mPlace * out; into > 0.f)
                {
                    node.mPlace += out * into;
                    node.mSpeed -= out * std::min(node.mSpeed * out, 0.f);
                }
                if (const float speed = node.mSpeed.length(); speed > 400.f)
                    node.mSpeed *= 400.f / speed;
            }
        }
    }

    void Skirt::writePose(const osg::Vec3f& middle)
    {
        const auto node = [&](int strand, int number) { return mNodes[strand][number].mPlace; };
        for (int i = 0; i < sStrands; ++i)
            for (int j = 0; j < sPieces; ++j)
            {
                osg::Matrixf& result = mPose.mPieces[i * sPieces + j];
                result = piece(node, i, j);
                result.setTrans(result.getTrans() + middle);
            }
    }
}
