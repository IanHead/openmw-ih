#include "swing.hpp"

#include "riggeometry.hpp"
#include "skirt.hpp"

#include <components/misc/strings/algorithm.hpp>

#include <osg/MatrixTransform>
#include <osg/NodeVisitor>
#include <osg/TriangleIndexFunctor>
#include <osg/observer_ptr>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <map>
#include <mutex>

namespace SceneUtil
{
    namespace
    {
        // Units from the viewer. 70 are a metre.
        constexpr double sFull = 700;
        constexpr double sGone = 1050;

        struct Frame
        {
            bool mEnabled = false;
            double mTime = 0;
            osg::Vec3d mEye;
            osg::Vec3f mWind;
        };
        Frame sFrame;

        float smooth(float x)
        {
            x = std::clamp(x, 0.f, 1.f);
            return x * x * (3.f - 2.f * x);
        }

        // Row vectors: the way the first axis of a bone points.
        osg::Vec3f axis(const osg::Matrixf& matrix)
        {
            osg::Vec3f result(matrix(0, 0), matrix(0, 1), matrix(0, 2));
            result.normalize();
            return result;
        }

        // Rows: along, two across, place.
        osg::Matrixf sleevePiece(const osg::Vec3f& from, const osg::Vec3f& to, osg::Vec3f across)
        {
            osg::Vec3f along = to - from;
            along.normalize();
            across -= along * (across * along);
            across.normalize();
            const osg::Vec3f other = along ^ across;
            return osg::Matrixf(along.x(), along.y(), along.z(), 0, across.x(), across.y(), across.z(), 0, other.x(),
                other.y(), other.z(), 0, from.x(), from.y(), from.z(), 1);
        }

        // Whether there is cloth between the legs, as in a robe but not in trousers.
        struct FindCloth
        {
            const std::vector<osg::Vec3f>* mPlaces = nullptr;
            bool mFound = false;

            void operator()(unsigned a, unsigned b, unsigned c)
            {
                const auto& places = *mPlaces;
                if (std::max({ a, b, c }) >= places.size())
                    return;
                const auto [left, right] = std::minmax({ places[a].x(), places[b].x(), places[c].x() });
                const float lowest = std::max({ places[a].z(), places[b].z(), places[c].z() });
                mFound |= left < -0.5f && right > 0.5f && lowest < -14.f;
            }
        };
    }

    double Swing::time()
    {
        return sFrame.mTime;
    }

    const osg::Vec3f& Swing::wind()
    {
        return sFrame.mWind;
    }

    void Swing::beginFrame(bool enabled, double time, const osg::Vec3d& eye, const osg::Vec3f& wind)
    {
        sFrame = { enabled, time, eye, wind };
    }

    float Swing::strength(const osg::Vec3d& place)
    {
        if (!sFrame.mEnabled)
            return 0.f;
        const double distance2 = (place - sFrame.mEye).length2();
        if (!(distance2 < sGone * sGone))
            return 0.f;
        return smooth(static_cast<float>((sGone - std::sqrt(distance2)) / (sGone - sFull)));
    }

    Swing::Swing(std::shared_ptr<const SwingWeights> weights)
        : mWeights(std::move(weights))
        , mStates(mWeights->mWeights.size())
        , mShifts(mWeights->mWeights.size())
        , mSleeves(mWeights->mSleeves.size())
        , mSleevePoses(mWeights->mSleeves.size())
    {
    }

    bool Swing::rest()
    {
        mTime = -1;
        bool changed = false;
        for (osg::Vec3f& shift : mShifts)
        {
            changed |= shift != osg::Vec3f();
            shift = osg::Vec3f();
        }
        for (SleevePose& pose : mSleevePoses)
        {
            changed |= pose.mShare != 0.f;
            pose.mShare = 0;
        }
        return changed;
    }

    bool Swing::advance(
        std::span<const osg::Matrixf* const> bones, const osg::Matrixd& worldFromSkeleton, float strength)
    {
        const float passed = static_cast<float>(sFrame.mTime - mTime);
        if (mTime >= 0 && passed == 0.f)
            return false;
        const bool fresh = mTime < 0 || passed < 0.f || passed > 0.25f;
        mTime = sFrame.mTime;

        const SwingWeights& data = *mWeights;
        const auto bone = [&](int index) {
            return index >= 0 && static_cast<std::size_t>(index) < bones.size() ? bones[index] : nullptr;
        };

        const osg::Matrixd skeletonFromWorld = osg::Matrixd::inverse(worldFromSkeleton);
        const float size = static_cast<float>(worldFromSkeleton.getScale().z());
        bool changed = false;
        for (std::size_t i = 0; i < data.mWeights.size(); ++i)
        {
            const SwingWeights::Weight& weight = data.mWeights[i];
            State& state = mStates[i];
            osg::Vec3f tip = weight.mTip;
            osg::Vec3f out = weight.mOut;
            if (weight.mBone >= 0)
            {
                const osg::Matrixf* matrix = bone(weight.mBone);
                if (!matrix)
                    continue;
                tip = weight.mTip * *matrix;
                out = osg::Matrixf::transform3x3(weight.mOut, *matrix);
            }
            const osg::Vec3d place = osg::Vec3d(tip) * worldFromSkeleton;
            osg::Vec3f outwards(osg::Matrixd::transform3x3(osg::Vec3d(out), worldFromSkeleton));
            outwards.normalize();
            const float reach = weight.mReach * size;

            const osg::Vec3d moved = place - state.mPlace;
            if (fresh || moved.length() > std::max(100.f, 3000.f * passed))
                state = { place, osg::Vec3f(), osg::Vec3f(), osg::Vec3f() };
            else
            {
                // Its own weight carries on as it was going, and the air holds it back.
                constexpr float share = 0.6f;
                const osg::Vec3f before = state.mSpeed;
                state.mSpeed
                    += (osg::Vec3f(moved / passed) - state.mSpeed) * (1.f - std::exp(-passed / 0.03f));
                state.mShiftSpeed -= (state.mSpeed - before) * share;

                osg::Vec3f rest;
                if (weight.mGravity > 0.f)
                {
                    osg::Vec3f down(osg::Matrixd::transform3x3(osg::Vec3d(0, 0, -1), worldFromSkeleton));
                    down.normalize();
                    rest = (osg::Vec3f(0, 0, -1) - down) * (weight.mGravity * reach);
                }
                const float rate = 2.f * osg::PIf * weight.mFrequency;
                rest += (sFrame.mWind - state.mSpeed) * (weight.mDrag / (rate * rate));
                if (const float length = rest.length(); length > reach * 1.4f)
                    rest *= reach * 1.4f / length;

                const int steps = std::clamp(static_cast<int>(std::ceil(passed * 120.f)), 1, 30);
                const float step = passed / steps;
                for (int j = 0; j < steps; ++j)
                {
                    state.mShiftSpeed += (rest - state.mShift) * (rate * rate * step);
                    state.mShiftSpeed /= 1.f + 2.f * weight.mDamping * rate * step;
                    state.mShift += state.mShiftSpeed * step;
                }
                // The body is in the way.
                if (const float into = -(state.mShift * outwards) - weight.mInwards * size;
                    into > 0.f && weight.mOut != osg::Vec3f())
                {
                    state.mShift += outwards * into;
                    state.mShiftSpeed -= outwards * std::min(state.mShiftSpeed * outwards, 0.f);
                }
                if (const float length = state.mShift.length(); length > reach * 2.f)
                {
                    state.mShift *= reach * 2.f / length;
                    state.mShiftSpeed *= 0.5f;
                }
                state.mPlace = place;
            }

            osg::Vec3f shift = state.mShift;
            if (const float length = shift.length(); length > 1e-4f)
            {
                const float share = length / reach;
                shift /= std::cbrt(1.f + share * share * share);
                // On a circle, not a line: what swings out goes up a little.
                shift.z() += (shift.x() * shift.x() + shift.y() * shift.y()) / (4.f * reach);
            }
            const osg::Vec3f local(osg::Matrixd::transform3x3(osg::Vec3d(shift * strength), skeletonFromWorld));
            changed |= local != mShifts[i];
            mShifts[i] = local;
        }
        for (std::size_t i = 0; i < data.mSleeves.size(); ++i)
            advanceSleeve(i, bones, worldFromSkeleton, skeletonFromWorld, passed, fresh, strength);
        return changed || !data.mSleeves.empty();
    }

    void Swing::advanceSleeve(std::size_t index, std::span<const osg::Matrixf* const> bones,
        const osg::Matrixd& worldFromSkeleton, const osg::Matrixd& skeletonFromWorld, float passed, bool fresh,
        float strength)
    {
        const SwingWeights::Sleeve& sleeve = mWeights->mSleeves[index];
        SleeveState& state = mSleeves[index];
        SleevePose& pose = mSleevePoses[index];
        const osg::Matrixf* const forearm
            = static_cast<std::size_t>(sleeve.mForearm) < bones.size() ? bones[sleeve.mForearm] : nullptr;
        pose.mShare = forearm ? strength : 0.f;
        if (!forearm)
        {
            state.mFresh = true;
            return;
        }
        const osg::Vec3f elbow = forearm->getTrans();
        const osg::Vec3f along = axis(*forearm);
        const auto direction
            = [&](const osg::Vec3d& v) { return osg::Vec3f(osg::Matrixd::transform3x3(v, skeletonFromWorld)); };
        const auto across = [&](const osg::Vec3f& v) { return v - along * (v * along); };
        const osg::Vec3f wind = direction(sFrame.mWind);

        std::array<osg::Vec3d, 2> places;
        for (int i = 0; i < 2; ++i)
        {
            places[i] = osg::Vec3d(elbow + along * sleeve.mAlong[i + 1]) * worldFromSkeleton;
            fresh |= (places[i] - state.mNodes[i].mPlace).length() > std::max(100.f, 3000.f * passed);
        }
        fresh |= state.mFresh;
        state.mFresh = false;

        std::array<osg::Vec3f, 2> rest;
        std::array<osg::Vec3f, 2> pull;
        for (int i = 0; i < 2; ++i)
        {
            auto& node = state.mNodes[i];
            rest[i] = across(osg::Matrixf::transform3x3(sleeve.mMiddle[i + 1], *forearm));
            if (fresh)
                node = { places[i], osg::Vec3f(), rest[i], osg::Vec3f() };
            else
            {
                // It carries on as it was going, and the air holds it back.
                const osg::Vec3f before = node.mBoneSpeed;
                node.mBoneSpeed += (direction(places[i] - node.mPlace) / passed - node.mBoneSpeed)
                    * (1.f - std::exp(-passed / 0.03f));
                node.mSpeed -= (node.mBoneSpeed - before) * 0.6f;
                node.mPlace = places[i];
            }
            osg::Vec3f air = wind - node.mBoneSpeed;
            if (const float length = air.length(); length > 400.f)
                air *= 400.f / length;
            constexpr float weight = 500.f;
            pull[i] = across(direction(osg::Vec3d(0, 0, -weight)) + air * 2.f);
        }

        const int steps = fresh ? 60 : std::clamp(static_cast<int>(std::ceil(passed * 120.f)), 1, 30);
        const float step = fresh ? 1.f / 60.f : passed / steps;
        for (int j = 0; j < steps; ++j)
            for (int i = 0; i < 2; ++i)
            {
                auto& node = state.mNodes[i];
                // Halfway it is held by the elbow, and pulled along by the cuff.
                const float stiff = i == 0 ? 130.f : 70.f;
                node.mSpeed += (pull[i] + (rest[i] - node.mOff) * stiff) * step;
                if (i == 0)
                    node.mSpeed += (state.mNodes[1].mOff * 0.55f - node.mOff) * (90.f * step);
                node.mSpeed /= 1.f + (0.6f * std::sqrt(stiff) + 2.f) * step;
                node.mOff = across(node.mOff + node.mSpeed * step);
                // The arm is inside.
                if (const float length = node.mOff.length(); length > sleeve.mRoom[i + 1])
                {
                    const osg::Vec3f out = node.mOff / length;
                    node.mOff = out * sleeve.mRoom[i + 1];
                    node.mSpeed -= out * std::max(node.mSpeed * out, 0.f);
                }
            }

        const osg::Vec3f side((*forearm)(1, 0), (*forearm)(1, 1), (*forearm)(1, 2));
        const std::array<osg::Vec3f, 3> nodes{ osg::Vec3f(sleeve.mAlong[0], 0, 0) * *forearm
                + osg::Matrixf::transform3x3(sleeve.mMiddle[0], *forearm),
            elbow + along * sleeve.mAlong[1] + state.mNodes[0].mOff,
            elbow + along * sleeve.mAlong[2] + state.mNodes[1].mOff };
        for (int i = 0; i < 2; ++i)
            pose.mPieces[i] = sleeve.mPieces[i] * sleevePiece(nodes[i], nodes[i + 1], side);
    }

    static void findSkirt(SwingWeights& result, const osg::Geometry& geometry, const osg::Vec3Array& vertices,
        std::span<const SwingBone> bones, std::span<const std::vector<std::pair<std::size_t, float>>> influences)
    {
        const auto find = [&](std::string_view name) {
            return std::find_if(bones.begin(), bones.end(), [&](const SwingBone& bone) { return bone.mName == name; });
        };
        const auto leftHip = find("bip01 l thigh"), rightHip = find("bip01 r thigh");
        if (leftHip == bones.end() || rightHip == bones.end())
            return;
        const osg::Matrixf left = osg::Matrixf::inverse(leftHip->mInvBind);
        const osg::Matrixf right = osg::Matrixf::inverse(rightHip->mInvBind);
        osg::Vec3f down = axis(left) + axis(right);
        down.normalize();
        const osg::Matrixf hips = Skirt::hips(left.getTrans(), right.getTrans(), down);
        const osg::Matrixf hipsFromModel = osg::Matrixf::inverse(hips);

        std::vector<osg::Vec3f> places(vertices.size());
        for (std::size_t i = 0; i < places.size(); ++i)
            places[i] = vertices[i] * hipsFromModel;
        osg::TriangleIndexFunctor<FindCloth> cloth;
        cloth.mPlaces = &places;
        geometry.accept(cloth);
        if (!cloth.mFound)
            return;

        std::vector<int> legs(bones.size(), -1);
        const std::size_t firstLeg = result.mWeights.size();
        for (std::size_t i = 0; i < bones.size(); ++i)
            for (std::string_view part : { "thigh", "calf", "foot", "toe" })
                if (legs[i] < 0 && bones[i].mName.find(part) != std::string::npos)
                {
                    legs[i] = static_cast<int>(result.mLegs.size());
                    result.mLegs.push_back(static_cast<std::uint32_t>(i));
                }
        const std::size_t firstPiece = firstLeg + result.mLegs.size();

        for (std::size_t i = 0; i < places.size(); ++i)
        {
            const osg::Vec3f& place = places[i];
            // Close to the bone it is a leg.
            float apart = 1e6f;
            for (const osg::Matrixf* hip : { &left, &right })
            {
                const osg::Vec3f way = vertices[i] - hip->getTrans();
                const osg::Vec3f along = axis(*hip);
                apart = std::min(apart, (way - along * (way * along)).length());
            }
            const float depth = -place.z() - Skirt::sTop;
            const float loose = smooth(depth / 12.f) * smooth((apart - 2.5f) / 2.5f);
            if (loose < 0.02f)
                continue;
            float share = 0;
            for (const auto& [bone, weight] : influences[i])
                if (bone < legs.size() && legs[bone] >= 0)
                {
                    result.mInfluences.push_back({ static_cast<std::uint32_t>(i),
                        static_cast<std::uint32_t>(firstLeg + legs[bone]), weight * loose });
                    share += weight * loose;
                }
            if (share <= 0.f)
                continue;
            // Between two strands, and between the middles of two pieces.
            float around = std::atan2(place.x(), place.y()) / (2.f * osg::PIf) * Skirt::sStrands;
            if (around < 0.f)
                around += Skirt::sStrands;
            const int strand = static_cast<int>(around);
            const float next = around - strand;
            const float along = std::clamp(depth / Skirt::sPiece - 0.5f, 0.f, Skirt::sPieces - 1.f);
            const int piece = std::min(static_cast<int>(along), Skirt::sPieces - 2);
            const float below = along - piece;
            for (const auto& [side, sideShare] : { std::pair(0, 1.f - next), std::pair(1, next) })
                for (const auto& [lower, lowerShare] : { std::pair(0, 1.f - below), std::pair(1, below) })
                    if (sideShare * lowerShare > 0.001f)
                        result.mInfluences.push_back({ static_cast<std::uint32_t>(i),
                            static_cast<std::uint32_t>(
                                firstPiece + (strand + side) % Skirt::sStrands * Skirt::sPieces + piece + lower),
                            share * sideShare * lowerShare });
        }
        for (int i = 0; i < Skirt::sBones; ++i)
            result.mPieces.push_back(hipsFromModel
                * osg::Matrixf::inverse(Skirt::rest(i / Skirt::sPieces, i % Skirt::sPieces)));
    }

    static void findSleeves(SwingWeights& result, const osg::Vec3Array& vertices, std::span<const SwingBone> bones,
        std::span<const std::vector<std::pair<std::size_t, float>>> influences)
    {
        const auto find = [&](std::string_view name) {
            const auto it
                = std::find_if(bones.begin(), bones.end(), [&](const SwingBone& bone) { return bone.mName == name; });
            return it == bones.end() ? -1 : static_cast<int>(it - bones.begin());
        };
        for (std::string_view name : { "bip01 l forearm", "bip01 r forearm" })
        {
            SwingWeights::Sleeve sleeve;
            sleeve.mForearm = find(name);
            if (sleeve.mForearm < 0)
                continue;
            sleeve.mHand = find(std::string(name.substr(0, 8)) + "hand");
            // Bones point along their first axis.
            const osg::Matrixf& local = bones[sleeve.mForearm].mInvBind;

            struct Part
            {
                std::uint32_t mVertex;
                osg::Vec3f mPlace;
                float mLoose;
            };
            std::vector<Part> parts;
            float end = 0;
            for (std::size_t i = 0; i < vertices.size(); ++i)
            {
                float share = 0;
                for (const auto& [bone, weight] : influences[i])
                    if (static_cast<int>(bone) == sleeve.mForearm || static_cast<int>(bone) == sleeve.mHand)
                        share += weight;
                if (share < 0.05f)
                    continue;
                const osg::Vec3f place = vertices[i] * local;
                // The arm itself, or a tight sleeve.
                const float apart = std::sqrt(place.y() * place.y() + place.z() * place.z());
                const float loose = smooth((apart - 2.6f) / 1.8f);
                if (loose < 0.02f || place.x() < 0.5f)
                    continue;
                parts.push_back({ static_cast<std::uint32_t>(i), place, loose });
                end = std::max(end, place.x());
            }
            if (parts.size() < 3 || end < 8.f)
                continue;
            end = std::min(end, 22.f);

            for (int i = 0; i < 3; ++i)
            {
                sleeve.mAlong[i] = end * 0.5f * i;
                osg::Vec3f low(1e6f, 1e6f, 1e6f), high(-1e6f, -1e6f, -1e6f);
                for (const Part& part : parts)
                    if (std::abs(part.mPlace.x() - sleeve.mAlong[i]) < end * 0.3f)
                        for (int j = 1; j < 3; ++j)
                        {
                            low[j] = std::min(low[j], part.mPlace[j]);
                            high[j] = std::max(high[j], part.mPlace[j]);
                        }
                if (low.y() > high.y())
                    continue;
                sleeve.mMiddle[i] = osg::Vec3f(0, (low.y() + high.y()) * 0.5f, (low.z() + high.z()) * 0.5f);
                const float radius = (high.y() - low.y() + high.z() - low.z()) * 0.25f;
                constexpr float arm = 2.8f;
                // Where it was modelled there must be room for it.
                sleeve.mRoom[i] = std::clamp(std::max(radius - arm, sleeve.mMiddle[i].length()), 0.f, 9.f);
            }
            if (sleeve.mRoom[2] < 1.2f)
                continue;
            for (int i = 0; i < 2; ++i)
                sleeve.mPieces[i] = local
                    * osg::Matrixf::inverse(sleevePiece(osg::Vec3f(sleeve.mAlong[i], 0, 0) + sleeve.mMiddle[i],
                        osg::Vec3f(sleeve.mAlong[i + 1], 0, 0) + sleeve.mMiddle[i + 1], osg::Vec3f(0, 1, 0)));

            const auto first = static_cast<std::uint32_t>(result.all());
            for (const Part& part : parts)
            {
                const float loose = part.mLoose * smooth(part.mPlace.x() / (end * 0.45f));
                if (loose < 0.02f)
                    continue;
                float share = 0;
                for (const auto& [bone, weight] : influences[part.mVertex])
                {
                    const bool hand = static_cast<int>(bone) == sleeve.mHand;
                    if (!hand && static_cast<int>(bone) != sleeve.mForearm)
                        continue;
                    result.mInfluences.push_back({ part.mVertex, first + (hand ? 1u : 0u), weight * loose });
                    share += weight * loose;
                }
                const float cuff = smooth(part.mPlace.x() / end * 2.f - 0.5f);
                if (cuff < 0.999f)
                    result.mInfluences.push_back({ part.mVertex, first + 2, share * (1.f - cuff) });
                if (cuff > 0.001f)
                    result.mInfluences.push_back({ part.mVertex, first + 3, share * cuff });
            }
            result.mSleeves.push_back(sleeve);
        }
    }

    std::shared_ptr<const SwingWeights> findLooseGarment(const osg::Geometry& geometry, std::span<const SwingBone> bones,
        std::span<const std::vector<std::pair<std::size_t, float>>> influences)
    {
        const auto* vertices = dynamic_cast<const osg::Vec3Array*>(geometry.getVertexArray());
        if (!vertices || vertices->size() != influences.size())
            return nullptr;
        auto result = std::make_shared<SwingWeights>();

        findSkirt(*result, geometry, *vertices, bones, influences);
        findSleeves(*result, *vertices, bones, influences);
        return result->mInfluences.empty() ? nullptr : result;
    }

    std::shared_ptr<const SwingWeights> findLooseHair(const osg::Geometry& geometry, const osg::Matrixf& headFromModel)
    {
        const auto* vertices = dynamic_cast<const osg::Vec3Array*>(geometry.getVertexArray());
        if (!vertices || vertices->empty() || vertices->size() > 65535)
            return nullptr;
        // Heads are all modelled alike: up is z, back is y, and the skull reaches 8 to the back, 9 up and about 3 down.
        auto result = std::make_shared<SwingWeights>();
        osg::Vec3f middle;
        float sum = 0, longest = 0;
        for (std::size_t i = 0; i < vertices->size(); ++i)
        {
            const osg::Vec3f place = (*vertices)[i] * headFromModel;
            const float below = -3.f - place.z();
            const float behind = place.y() - 8.3f;
            const float above = (place.z() - 10.f) * 0.6f;
            const float hangs = std::max({ below, behind, above });
            if (hangs <= 0.f)
                continue;
            // A beard has the chest close below it.
            const float loose = hangs * (place.y() < -2.f ? 0.4f : 1.f);
            result->mInfluences.push_back({ static_cast<std::uint32_t>(i), 0, loose });
            middle += place * loose;
            sum += loose;
            longest = std::max(longest, hangs);
        }
        if (longest < 2.f)
            return nullptr;
        middle /= sum;
        // From the scalp to the tip, slowly at first.
        for (SwingWeights::Influence& influence : result->mInfluences)
        {
            const float share = influence.mShare / longest;
            influence.mShare = share * (0.65f + 0.35f * std::min(share, 1.f));
        }

        const osg::Matrixf modelFromHead = osg::Matrixf::inverse(headFromModel);
        SwingWeights::Weight weight;
        weight.mTip = middle * modelFromHead;
        osg::Vec3f out(middle.x(), middle.y() - 1.f, 0);
        if (out.normalize() > 1.f)
            weight.mOut = osg::Matrixf::transform3x3(out, modelFromHead);
        weight.mReach = std::min(longest * 0.85f, 9.f);
        weight.mInwards = std::min(longest * 0.08f, 0.8f);
        // Long hair swings slower.
        weight.mFrequency = std::clamp(2.6f - 0.09f * longest, 1.5f, 2.4f);
        weight.mDamping = 0.22f;
        weight.mDrag = 2.2f;
        weight.mGravity = 0.5f;
        result->mWeights.push_back(weight);
        return result;
    }

    osg::ref_ptr<osg::Node> loosenHair(osg::ref_ptr<osg::Node> hair, unsigned int mask)
    {
        class FindParts : public osg::NodeVisitor
        {
        public:
            FindParts()
                : osg::NodeVisitor(TRAVERSE_ALL_CHILDREN)
            {
            }
            void apply(osg::Transform& node) override
            {
                const osg::Matrix before = mPlace;
                node.computeLocalToWorldMatrix(mPlace, nullptr);
                traverse(node);
                mPlace = before;
            }
            void apply(osg::Geometry& geometry) override
            {
                if (typeid(geometry) == typeid(osg::Geometry) && !geometry.getUpdateCallback()
                    && !geometry.getCullCallback())
                    mParts.emplace_back(&geometry, mPlace);
            }
            osg::Matrix mPlace;
            std::vector<std::pair<osg::ref_ptr<osg::Geometry>, osg::Matrixf>> mParts;
        };
        FindParts visitor;
        hair->accept(visitor);

        // The same for all who wear it.
        struct Known
        {
            osg::observer_ptr<const osg::Array> mVertices;
            std::shared_ptr<const SwingWeights> mWeights;
            std::shared_ptr<RigGeometry::InfluenceData> mData;
        };
        static std::map<const osg::Array*, Known> known;
        static std::mutex mutex;
        const std::lock_guard<std::mutex> lock(mutex);
        std::erase_if(known, [](const auto& entry) { return !entry.second.mVertices.valid(); });

        for (const auto& [geometry, place] : visitor.mParts)
        {
            const osg::Array* vertices = geometry->getVertexArray();
            if (!vertices || Misc::StringUtils::ciFind(geometry->getName(), "ear") != std::string_view::npos)
                continue;
            auto [it, added] = known.try_emplace(vertices);
            if (added)
            {
                it->second.mVertices = vertices;
                it->second.mWeights = findLooseHair(*geometry, place);
                if (it->second.mWeights)
                    it->second.mData = RigGeometry::makeHairData(vertices->getNumElements(), it->second.mWeights);
            }
            if (!it->second.mData)
                continue;
            osg::ref_ptr<RigGeometry> rig = new RigGeometry;
            rig->setName(geometry->getName());
            rig->setHair(geometry, it->second.mData);
            // Copied, as each replacement changes the list.
            const osg::Node::ParentList parents = geometry->getParents();
            for (osg::Group* parent : parents)
                parent->replaceChild(geometry, rig);
            geometry->setNodeMask(mask);
            if (geometry == hair)
                hair = rig;
        }
        return hair;
    }
}
