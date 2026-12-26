#include "swing.hpp"

#include "riggeometry.hpp"

#include <components/misc/strings/algorithm.hpp>

#include <osg/MatrixTransform>
#include <osg/NodeVisitor>
#include <osg/observer_ptr>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <map>
#include <mutex>
#include <optional>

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

        // Level with the hips, with the legs downwards.
        struct Hips
        {
            osg::Vec3f mMiddle;
            osg::Vec3f mSide;
            osg::Vec3f mFront;
            osg::Vec3f mDown;

            Hips(const osg::Vec3f& left, const osg::Vec3f& right, const osg::Vec3f& down)
                : mMiddle((left + right) * 0.5f)
                , mSide(right - left)
                , mDown(down)
            {
                mSide -= mDown * (mSide * mDown);
                mSide.normalize();
                mFront = mSide ^ mDown;
            }
        };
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
        std::optional<Hips> hips;
        if (const auto *left = bone(data.mLeftHip), *right = bone(data.mRightHip); left && right)
            hips.emplace(left->getTrans(), right->getTrans(), osg::Vec3f(0, 0, -1));

        const osg::Matrixd skeletonFromWorld = osg::Matrixd::inverse(worldFromSkeleton);
        const float size = static_cast<float>(worldFromSkeleton.getScale().z());
        bool changed = false;
        for (std::size_t i = 0; i < data.mWeights.size(); ++i)
        {
            const SwingWeights::Weight& weight = data.mWeights[i];
            State& state = mStates[i];
            osg::Vec3f tip = weight.mTip;
            osg::Vec3f out = weight.mOut;
            if (weight.mBone == -1)
            {
                if (!hips)
                    continue;
                const auto place
                    = [&](const osg::Vec3f& v) { return hips->mSide * v.x() + hips->mFront * v.y() - hips->mDown * v.z(); };
                tip = hips->mMiddle + place(weight.mTip);
                out = place(weight.mOut);
            }
            else if (weight.mBone >= 0)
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
                // In a fall the air gets under a skirt and opens it.
                if (weight.mBone == -1 && shift.z() > 0.f)
                    shift += outwards * (shift.z() * 0.5f);
            }
            const osg::Vec3f local(osg::Matrixd::transform3x3(osg::Vec3d(shift * strength), skeletonFromWorld));
            changed |= local != mShifts[i];
            mShifts[i] = local;
        }
        return changed;
    }

    std::shared_ptr<const SwingWeights> findLooseGarment(const osg::Geometry& geometry, std::span<const SwingBone> bones,
        std::span<const std::vector<std::pair<std::size_t, float>>> influences)
    {
        const auto* vertices = dynamic_cast<const osg::Vec3Array*>(geometry.getVertexArray());
        if (!vertices || vertices->size() != influences.size())
            return nullptr;
        const auto find = [&](std::string_view name) {
            const auto it
                = std::find_if(bones.begin(), bones.end(), [&](const SwingBone& bone) { return bone.mName == name; });
            return it == bones.end() ? -1 : static_cast<int>(it - bones.begin());
        };
        auto result = std::make_shared<SwingWeights>();

        result->mLeftHip = find("bip01 l thigh");
        result->mRightHip = find("bip01 r thigh");
        if (result->mLeftHip >= 0 && result->mRightHip >= 0)
        {
            const osg::Matrixf left = osg::Matrixf::inverse(bones[result->mLeftHip].mInvBind);
            const osg::Matrixf right = osg::Matrixf::inverse(bones[result->mRightHip].mInvBind);
            osg::Vec3f down = axis(left) + axis(right);
            down.normalize();
            const Hips hips(left.getTrans(), right.getTrans(), down);
            // From hip to ankle. The same for all parts of a garment, so that they stay together.
            constexpr float leg = 46.f;

            std::vector<bool> legs(bones.size());
            for (std::size_t i = 0; i < bones.size(); ++i)
                for (std::string_view part : { "thigh", "calf", "foot", "toe", "pelvis" })
                    legs[i] = legs[i] || bones[i].mName.find(part) != std::string::npos;

            bool found = false;
            const std::uint32_t first = 0;
            for (std::size_t i = 0; i < vertices->size(); ++i)
            {
                float share = 0;
                for (const auto& [bone, weight] : influences[i])
                    if (legs[bone])
                        share += weight;
                const osg::Vec3f from = (*vertices)[i] - hips.mMiddle;
                const float depth = from * hips.mDown;
                if (share < 0.5f || depth < 4.f)
                    continue;
                float apart = 1e6f;
                for (const osg::Matrixf* hip : { &left, &right })
                {
                    const osg::Vec3f way = (*vertices)[i] - hip->getTrans();
                    const osg::Vec3f along = axis(*hip);
                    apart = std::min(apart, (way - along * (way * along)).length());
                }
                const float loose = std::min((depth - 4.f) / (leg - 4.f), 1.1f) * std::sqrt(smooth((apart - 3.f) / 6.f))
                    * smooth((share - 0.5f) / 0.4f);
                if (loose < 0.02f)
                    continue;
                // Four weights around the hem: one behind, one in front, one at each side.
                const float side = from * hips.mSide;
                const float front = from * hips.mFront;
                const float around = std::max(side * side + front * front, 1e-4f);
                const std::pair<std::uint32_t, float> shares[]
                    = { { side > 0 ? 0u : 1u, side * side / around }, { front > 0 ? 2u : 3u, front * front / around } };
                for (const auto& [weight, part] : shares)
                    if (part * loose > 0.01f)
                        result->mInfluences.push_back({ static_cast<std::uint32_t>(i), first + weight, part * loose });
                found = true;
            }
            if (found)
                for (const osg::Vec3f& out :
                    { osg::Vec3f(1, 0, 0), osg::Vec3f(-1, 0, 0), osg::Vec3f(0, 1, 0), osg::Vec3f(0, -1, 0) })
                {
                    SwingWeights::Weight weight;
                    weight.mBone = -1;
                    weight.mTip = out * 13.f - osg::Vec3f(0, 0, leg);
                    weight.mOut = out;
                    weight.mReach = 22.f;
                    weight.mInwards = 2.5f;
                    weight.mFrequency = 1.25f;
                    weight.mDamping = 0.3f;
                    weight.mDrag = 2.4f;
                    result->mWeights.push_back(weight);
                }
        }

        for (std::string_view name : { "bip01 l forearm", "bip01 r forearm" })
        {
            const int forearm = find(name);
            if (forearm < 0)
                continue;
            const int hand = find(std::string(name.substr(0, 8)) + "hand");
            // Bones point along their first axis.
            const osg::Matrixf& local = bones[forearm].mInvBind;
            const auto index = static_cast<std::uint32_t>(result->mWeights.size());
            constexpr float length = 17.f;
            bool found = false;
            for (std::size_t i = 0; i < vertices->size(); ++i)
            {
                float share = 0;
                for (const auto& [bone, weight] : influences[i])
                    if (static_cast<int>(bone) == forearm || static_cast<int>(bone) == hand)
                        share += weight;
                if (share < 0.3f)
                    continue;
                const osg::Vec3f place = (*vertices)[i] * local;
                const float apart = std::sqrt(place.y() * place.y() + place.z() * place.z());
                const float loose = smooth((apart - 3.f) / 4.5f) * std::clamp(place.x() / length, 0.f, 1.1f)
                    * smooth((share - 0.3f) / 0.5f);
                if (loose < 0.02f)
                    continue;
                result->mInfluences.push_back({ static_cast<std::uint32_t>(i), index, loose });
                found = true;
            }
            if (!found)
                continue;
            SwingWeights::Weight weight;
            weight.mBone = forearm;
            weight.mTip = osg::Vec3f(length, 0, 0);
            weight.mReach = 9.f;
            weight.mFrequency = 1.6f;
            weight.mDamping = 0.28f;
            weight.mDrag = 2.2f;
            result->mWeights.push_back(weight);
        }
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
