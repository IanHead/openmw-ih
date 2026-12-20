#ifndef OPENMW_COMPONENTS_RENDERASSETS_OSGIMPORTER_H
#define OPENMW_COMPONENTS_RENDERASSETS_OSGIMPORTER_H

#include "model.hpp"

#include <array>
#include <memory>
#include <optional>
#include <string_view>

#include <osg/Array>
#include <osg/Matrixf>
#include <osg/observer_ptr>

namespace osg
{
    class Node;
    class Image;
    class Geometry;
    class Texture;
}

namespace RenderAssets
{
    // The three texture-coordinate arrays imported into Render::Vertex: the
    // primary UV unit followed by the next distinct coordinate sets.
    std::array<const osg::Array*, 3> uvChannelArrays(const osg::Geometry& geometry, unsigned uvUnit);

    struct MeshBuffers
    {
        std::vector<Render::Vertex> mVertices;
        std::vector<std::uint32_t> mIndices;
    };

    struct MeshStream : MeshBuffers
    {
        // Packed primitive-set/source-vertex pairs preserve split channels.
        std::vector<std::uint64_t> mVertexSources;
        std::size_t mSourceVertexCount = 0;
        unsigned mUVUnit = 0;
        // Primary UV, mask/secondary UV, third UV, and vertex colours.
        std::array<osg::observer_ptr<const osg::Array>, 4> mStaticChannels;
        std::array<unsigned, 4> mStaticRevisions{};
    };

    // CPU import bridge for existing readers. It consumes raw, immutable
    // loader output before GL shader rewriting and never traverses live scenes.
    // View-dependent/animated nodes and unsupported material operations report
    // errors instead of freezing them into a misleading static asset.
    class OsgImporter
    {
    public:
        explicit OsgImporter(std::uint32_t traversalMask = ~std::uint32_t{ 0 });
        ~OsgImporter();
        OsgImporter(const OsgImporter&) = delete;
        OsgImporter& operator=(const OsgImporter&) = delete;

        std::shared_ptr<const Render::ModelAsset> import(const osg::Node& root, std::string_view name);
        // Live OSG textures upload rows verbatim regardless of origin metadata;
        // fonts, video and generated UI images depend on that convention.
        std::shared_ptr<const Render::ImageAsset> importImage(const osg::Image& image, bool preserveRows = false);
        // Borrow already uploadable, tightly packed byte/BC mip data. The
        // image and caller-owned level metadata must outlive the synchronous
        // backend upload call. Rows are preserved for live OSG images.
        // Other layouts return no view and use the normal conversion path.
        static bool canImportImageInParallel(const osg::Image& image);
        static std::optional<Render::TextureData> borrowTexture(
            const osg::Image& image, std::vector<Render::TextureLevel>& levels, bool mipmaps = true);
        // Import only changed geometry from a CPU cull result. GPU names and
        // GL programs are deliberately not part of this bridge.
        std::shared_ptr<const Render::MeshAsset> importMesh(
            const osg::Geometry& geometry, unsigned uvUnit = 0, const osg::Matrixf& uvTransform = {});
        // Resident draws already have OSG bounds and packed normals. Import
        // only GPU buffers, without constructing asset-only sidecars or bounds.
        // These CPU conversion helpers have no shared importer state. Callers
        // may run independent meshes concurrently while source arrays stay fixed.
        // Custom array/primitive implementations retain the owner-thread path;
        // their const accessors may have side effects or private mutable caches.
        static bool canImportInParallel(const osg::Geometry& geometry, unsigned uvUnit = 0);
        static MeshBuffers importMeshBuffers(const osg::Geometry& geometry, unsigned uvUnit = 0);
        // Animated streams retain the source mapping and triangle topology.
        // Reimport after changing indices, primitive modes or channel bindings.
        static MeshStream importMeshStream(const osg::Geometry& geometry, unsigned uvUnit = 0);
        static void updateMeshStream(const osg::Geometry& geometry, MeshStream& stream);
        // Hardware instancing, as OpenMW's groundcover sets it up: every
        // primitive set draws the same number of instances, placed by the
        // per-instance vertex attributes 6 (xyz offset, w uniform scale) and
        // 7 (XYZ Euler angles in radians). The mesh importers above return one
        // unplaced copy of such geometry. Zero for ordinary geometry.
        static std::size_t instanceCount(const osg::Geometry& geometry);
        // One placement per instance; throws std::invalid_argument for
        // instancing that does not follow the convention above.
        static std::vector<Render::MeshInstance> importInstances(const osg::Geometry& geometry);
        static Render::SamplerState importSampler(const osg::Texture& texture);
        void clear();

    private:
        class Impl;
        std::unique_ptr<Impl> mImpl;
    };
}

#endif
