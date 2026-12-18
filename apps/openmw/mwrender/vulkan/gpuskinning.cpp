#include "gpuskinning.hpp"

#include <components/debug/debuglog.hpp>
#include <components/renderassets/osgimporter.hpp>
#include <components/settings/values.hpp>

#include <osg/Geometry>

#include <stdexcept>

namespace MWRender::Vulkan
{
    namespace
    {
        // Everything the bind-pose import reads from the source mesh.
        std::size_t sourceRevision(const osg::Geometry& geometry, unsigned uvUnit)
        {
            std::size_t result = 0;
            const auto add = [&](std::size_t value) { result ^= value + 0x9e3779b9u + (result << 6) + (result >> 2); };
            const auto array = [&](const osg::Array* data) {
                add(reinterpret_cast<std::uintptr_t>(data));
                if (data)
                {
                    add(data->getModifiedCount());
                    add(data->getNumElements());
                    add(static_cast<std::size_t>(data->getBinding()));
                }
            };
            array(geometry.getVertexArray());
            array(geometry.getNormalArray());
            array(geometry.getColorArray());
            array(geometry.getTexCoordArray(uvUnit));
            array(geometry.getTexCoordArray(0));
            for (const auto& primitive : geometry.getPrimitiveSetList())
            {
                add(reinterpret_cast<std::uintptr_t>(primitive.get()));
                if (primitive)
                {
                    add(primitive->getModifiedCount());
                    add(primitive->getMode());
                    add(primitive->getNumIndices());
                }
            }
            return result;
        }
    }

    GpuSkinning::Skin::~Skin()
    {
        if (mHandle)
            mBackend.releaseSkin(mHandle);
    }

    GpuSkinning::GpuSkinning(Render::Backend& backend)
        : mBackend(backend)
    {
    }

    GpuSkinning::~GpuSkinning()
    {
        if (mActive)
            SceneUtil::RigGeometry::setGpuSkinningEnabled(false);
        clear();
    }

    void GpuSkinning::release(Instance& instance)
    {
        if (instance.mOutput)
            mBackend.releaseMesh(instance.mOutput);
        instance.mOutput = {};
        instance.mSkin.reset();
        instance.mPosed = false;
    }

    void GpuSkinning::clear()
    {
        for (auto& [key, instance] : mInstances)
            release(instance);
        mInstances.clear();
        mSkins.clear();
    }

    void GpuSkinning::beginFrame(std::uint64_t serial)
    {
        mSerial = serial;
        mDispatches = 0;
        const bool wanted = Settings::shaders().mGpuSkinning;
        if (wanted && !mSupportChecked)
        {
            mSupportChecked = true;
            mSupported = mBackend.supportsSkinning();
            Log(Debug::Info) << "Vulkan GPU skinning: " << (mSupported ? "enabled" : "unsupported, using the CPU");
        }
        const bool active = wanted && mSupported;
        if (active == mActive)
            return;
        mActive = active;
        // Disabling resumes CPU skinning on the next cull: rigs re-skin
        // their stale arrays before drawing them.
        SceneUtil::RigGeometry::setGpuSkinningEnabled(active);
        if (!active)
            clear();
    }

    bool GpuSkinning::handles(const osg::Geometry& geometry) const
    {
        if (!mActive)
            return false;
        const auto* render = dynamic_cast<const SceneUtil::RigGeometry::RenderGeometry*>(&geometry);
        if (!render || !render->getRig())
            return false;
        // Rejected rigs plan their CPU stream like any animated mesh.
        const SceneUtil::RigGeometry* rig = render->getRig();
        for (auto it = mInstances.lower_bound({ rig, 0u }); it != mInstances.end() && it->first.first == rig; ++it)
            if (it->second.mRejected && it->second.mRig.get() == rig)
                return false;
        return true;
    }

    std::shared_ptr<GpuSkinning::Skin> GpuSkinning::skin(const SceneUtil::RigGeometry& rig, unsigned uvUnit)
    {
        const osg::ref_ptr<osg::Geometry> source = rig.getSourceGeometry();
        if (!source || !source->getVertexArray())
            throw std::invalid_argument("Skinned mesh has no source vertices");
        auto influenceKey = rig.getInfluenceKey();
        auto& slot = mSkins[{ source.get(), influenceKey.get(), uvUnit }];
        if (slot && slot->mSeen == mSerial)
            return slot;
        const auto revision = sourceRevision(*source, uvUnit);
        if (slot && slot->mRevision == revision && slot->mInfluences == influenceKey)
        {
            slot->mSeen = mSerial;
            return slot;
        }

        const auto* positions = dynamic_cast<const osg::Vec3Array*>(source->getVertexArray());
        const auto* normals = source->getNormalArray();
        if (!positions)
            throw std::invalid_argument("GPU skinning requires float positions");
        if (normals
            && (!dynamic_cast<const osg::Vec3Array*>(normals) || normals->getBinding() != osg::Array::BIND_PER_VERTEX
                || normals->getNumElements() != positions->getNumElements()))
            throw std::invalid_argument("GPU skinning requires per-vertex float normals");
        const std::size_t sourceVertices = positions->getNumElements();
        if (!rig.getInfluences(sourceVertices, mSourceOffsets, mSourceInfluences))
            throw std::invalid_argument("Skinned mesh influences do not match its vertices");

        // The importer may split source vertices (per-primitive channels).
        // Every imported vertex inherits its source vertex's influences.
        const auto stream = RenderAssets::OsgImporter::importMeshStream(*source, uvUnit);
        if (stream.mVertexSources.size() != stream.mVertices.size())
            throw std::invalid_argument("Skinned mesh import lost its vertex mapping");
        mOffsets.resize(stream.mVertices.size() + 1);
        mInfluences.clear();
        mOffsets[0] = 0;
        for (std::size_t i = 0; i < stream.mVertices.size(); ++i)
        {
            const auto vertex = static_cast<std::uint32_t>(stream.mVertexSources[i]);
            if (vertex >= sourceVertices)
                throw std::invalid_argument("Skinned mesh import references a missing vertex");
            for (auto j = mSourceOffsets[vertex]; j < mSourceOffsets[vertex + 1]; ++j)
                mInfluences.push_back({ mSourceInfluences[j].first, mSourceInfluences[j].second });
            mOffsets[i + 1] = static_cast<std::uint32_t>(mInfluences.size());
        }
        Render::SkinData data;
        data.mVertices = stream.mVertices;
        data.mIndices = stream.mIndices;
        data.mInfluenceOffsets = mOffsets;
        data.mInfluences = mInfluences;
        data.mBoneCount = static_cast<std::uint32_t>(rig.getNumBones());

        auto created = std::make_shared<Skin>(mBackend);
        created->mHandle = mBackend.createSkin(data);
        created->mSource = source;
        created->mInfluences = std::move(influenceKey);
        created->mRevision = revision;
        created->mBones = rig.getNumBones();
        created->mSeen = mSerial;
        // Instances of the previous generation keep it until they re-skin.
        slot = std::move(created);
        return slot;
    }

    Render::MeshHandle GpuSkinning::mesh(const osg::Geometry& geometry, unsigned uvUnit)
    {
        if (!mActive)
            return {};
        const auto* render = dynamic_cast<const SceneUtil::RigGeometry::RenderGeometry*>(&geometry);
        if (!render || !render->getRig())
            return {};
        SceneUtil::RigGeometry& rig = *render->getRig();
        auto& instance = mInstances[{ &rig, uvUnit }];
        if (instance.mRig.get() != &rig)
        {
            release(instance);
            instance = {};
            instance.mRig = &rig;
        }
        instance.mSeen = mSerial;
        // Shadow, reflection and main views of one frame share the result.
        if (instance.mFrame == mSerial)
            return instance.mOutput;
        instance.mFrame = mSerial;
        if (!instance.mRejected)
        {
            try
            {
                auto shared = skin(rig, uvUnit);
                if (instance.mSkin != shared)
                {
                    release(instance);
                    instance.mOutput = mBackend.createSkinnedMesh(shared->mHandle);
                    instance.mSkin = std::move(shared);
                }
                const auto revision = rig.getPoseRevision();
                if (!instance.mPosed || revision != instance.mPoseRevision)
                {
                    Render::SkinMatrix transform;
                    if (!rig.getGpuPose(mBones, transform) || mBones.size() != instance.mSkin->mBones)
                        throw std::invalid_argument("Skinned mesh has no complete pose");
                    mBackend.skinMesh(instance.mOutput, instance.mSkin->mHandle, mBones, transform);
                    instance.mPoseRevision = revision;
                    instance.mPosed = true;
                    ++mDispatches;
                }
                // From the next cull on, the rig computes only its pose.
                rig.setGpuSkinned(true);
                return instance.mOutput;
            }
            catch (const std::exception& error)
            {
                if (mWarnings.insert(error.what()).second)
                    Log(Debug::Warning) << "Vulkan GPU skinning, using the CPU for " << rig.getName() << ": "
                                        << error.what();
                release(instance);
                instance.mRejected = true;
            }
        }
        // CPU fallback: this frame's cull may have skipped vertex skinning.
        rig.setGpuSkinned(false);
        rig.skinOnCpu();
        return {};
    }

    void GpuSkinning::collect()
    {
        if (mSerial % 64 != 0)
            return;
        for (auto it = mInstances.begin(); it != mInstances.end();)
        {
            auto& instance = it->second;
            if (!instance.mRig.valid() || instance.mSeen + 120 < mSerial)
            {
                // A rig drawn again later starts with CPU skinning for a frame.
                osg::ref_ptr<SceneUtil::RigGeometry> rig;
                if (instance.mRig.lock(rig))
                    rig->setGpuSkinned(false);
                release(instance);
                it = mInstances.erase(it);
            }
            else
                ++it;
        }
        for (auto it = mSkins.begin(); it != mSkins.end();)
        {
            if (!it->second || (it->second.use_count() == 1 && it->second->mSeen + 600 < mSerial))
                it = mSkins.erase(it);
            else
                ++it;
        }
    }
}
