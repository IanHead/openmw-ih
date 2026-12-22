#ifndef OPENMW_COMPONENTS_RENDERASSETS_MESHCACHE_H
#define OPENMW_COMPONENTS_RENDERASSETS_MESHCACHE_H

#include "osgimporter.hpp"

#include <array>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace RenderAssets
{
    // Part of every cache key and entry header. Bump it whenever the entry
    // layout, Render::Vertex, the OSG importer's static mesh output or the
    // optimiser (including a meshoptimizer update) changes, so stale entries
    // stop matching instead of being decoded as current data.
    inline constexpr std::uint32_t MeshCacheFormatVersion = 1;
    // Sibling of vulkan-pipelines.bin in the user cache directory.
    inline constexpr std::string_view MeshCacheDirectoryName = "vulkan-meshes";

    struct MeshCacheKey
    {
        std::array<std::uint64_t, 2> mHash{};
        friend bool operator==(const MeshCacheKey&, const MeshCacheKey&) = default;
        // 32 lowercase hex digits; the entry file stem.
        std::string name() const;
        static std::optional<MeshCacheKey> parse(std::string_view name);
    };

    struct MeshCacheKeyHash
    {
        std::size_t operator()(const MeshCacheKey& key) const noexcept
        {
            return static_cast<std::size_t>(key.mHash[0] ^ (key.mHash[1] * 0x9e3779b97f4a7c15ull));
        }
    };

    // Streaming 128-bit content hash (chained MurmurHash3_x64_128).
    class MeshHasher
    {
    public:
        void add(const void* data, std::size_t size);
        template <class T>
        void addValue(const T& value)
        {
            add(&value, sizeof(value));
        }
        MeshCacheKey key() const { return { mState }; }

    private:
        std::array<std::uint64_t, 2> mState{ 0x6f6d772d6d657368ull, MeshCacheFormatVersion };
    };

    struct MeshCacheStats
    {
        std::uint64_t mHits = 0;
        std::uint64_t mMisses = 0;
        std::uint64_t mCorrupt = 0;
        std::uint64_t mWrites = 0;
        std::uint64_t mWriteBytes = 0;
        std::uint64_t mDropped = 0;
        std::uint64_t mEvictions = 0;
        std::uint64_t mEntries = 0;
        std::uint64_t mBytes = 0;
        std::uint64_t mPendingBytes = 0;
        bool mIndexed = false;
    };

    // Persistent store of converted (and optionally optimised) static meshes.
    // Large entries get one file each, <directory>/<key>.omesh; entries below
    // PackedEntryBytes are appended to one pack file, <directory>/meshes.ompack,
    // whose index is read once at startup, so a small mesh costs one read from
    // an already open file instead of a file open. Every entry carries a
    // header with its key, format version and a checksum over header and
    // payload; any mismatch is a miss and the entry is dropped.
    //
    // load() reads synchronously on the calling thread (a mesh preparation
    // worker). Writes, LRU touches, deletions, the startup directory scan and
    // eviction run on one background thread, so callers never wait for disk
    // writes. Eviction is least-recently-used by file modification time,
    // which a hit refreshes; it keeps the total under the capacity.
    class MeshDiskCache
    {
    public:
        static constexpr const char* Extension = ".omesh";
        static constexpr const char* PackName = "meshes.ompack";
        // Encoded entries smaller than this go to the pack file.
        static constexpr std::uint64_t PackedEntryBytes = 512ull << 10;
        // Queued write bytes above which store() drops (or blocks if asked).
        static constexpr std::uint64_t MaxPendingBytes = 64ull << 20;

        // One cache object per directory and process, shared by the frame
        // driver and the startup pre-build. The capacity of the first opener wins.
        static std::shared_ptr<MeshDiskCache> open(const std::filesystem::path& directory, std::uint64_t capacity);

        // packedEntryBytes: encoded entries below this size go to the pack
        // file (0 stores every entry as its own file).
        MeshDiskCache(std::filesystem::path directory, std::uint64_t capacity,
            std::uint64_t packedEntryBytes = PackedEntryBytes);
        ~MeshDiskCache();
        MeshDiskCache(const MeshDiskCache&) = delete;
        MeshDiskCache& operator=(const MeshDiskCache&) = delete;

        std::optional<MeshBuffers> load(const MeshCacheKey& key);
        // True if an entry exists or a write for it is queued. Does not
        // validate the entry; load() does.
        bool contains(const MeshCacheKey& key);
        // Copies the mesh into the write queue. Without wait, a full queue
        // drops the entry (counted); with wait, the caller blocks until the
        // queue drains below MaxPendingBytes (startup pre-build only).
        void store(const MeshCacheKey& key, const MeshBuffers& mesh, bool wait = false);
        // Blocks until all queued work is done (tests and shutdown).
        void flush();
        // Blocks until the startup directory scan has finished, after which
        // contains() answers from memory.
        void waitIndexed();
        // Rewrites the pack file with only these entries if much of it is
        // anything else (meshes of earlier builds and replaced mods: records
        // are only ever appended). Blocks until it is done.
        void compact(std::unordered_set<MeshCacheKey, MeshCacheKeyHash> live);
        // Storing more would soon evict what was stored before.
        bool full() const;
        MeshCacheStats stats() const;
        const std::filesystem::path& directory() const { return mDirectory; }

        static std::vector<std::byte> encode(const MeshCacheKey& key, const MeshBuffers& mesh);
        static std::optional<MeshBuffers> decode(const MeshCacheKey& key, std::span<const std::byte> bytes);

    private:
        enum class JobType
        {
            Write,
            Touch,
            Remove,
            Compact
        };
        struct Job
        {
            JobType mType;
            MeshCacheKey mKey;
            std::vector<std::byte> mBytes;
        };
        struct Entry
        {
            std::uint64_t mSize = 0;
            std::int64_t mStamp = 0;
        };
        struct PackEntry
        {
            std::uint64_t mOffset = 0;
            std::uint64_t mSize = 0;
        };

        std::filesystem::path path(const MeshCacheKey& key) const;
        void run();
        void scan();
        void write(Job& job);
        void scanPack();
        bool writePack(Job& job);
        void compactPack();
        std::optional<std::vector<std::byte>> readPack(const PackEntry& entry);
        std::uint64_t packCapacity() const { return mCapacity / 4 * 3; }
        void evict();
        void push(Job job);

        const std::filesystem::path mDirectory;
        const std::uint64_t mCapacity;
        const std::uint64_t mPackedEntryBytes;

        mutable std::mutex mMutex;
        std::condition_variable mWake;
        std::condition_variable mDrained;
        std::deque<Job> mJobs;
        std::unordered_set<MeshCacheKey, MeshCacheKeyHash> mPendingWrites;
        std::unordered_map<MeshCacheKey, Entry, MeshCacheKeyHash> mIndex;
        std::unordered_map<MeshCacheKey, PackEntry, MeshCacheKeyHash> mPackIndex;
        std::unordered_set<MeshCacheKey, MeshCacheKeyHash> mLive; // For JobType::Compact.
        std::uint64_t mPackBytes = 0; // Pack file size, including dead records.
        bool mPackFull = false;
        // Reads may come from any mesh worker; writes only from the cache thread.
        std::mutex mPackReadMutex;
        std::ifstream mPackReader;
        std::ofstream mPackWriter;
        std::uint64_t mBytes = 0;
        std::uint64_t mPendingBytes = 0;
        bool mIndexed = false;
        bool mBusy = false;
        bool mStopping = false;
        MeshCacheStats mStats;
        std::thread mThread;
    };
}

#endif
