#include "meshcache.hpp"

#include <components/debug/debuglog.hpp>

#include <smhasher/MurmurHash3.h>

#include <algorithm>
#include <chrono>
#include <climits>
#include <cstring>
#include <fstream>
#include <map>

namespace RenderAssets
{
    namespace
    {
        constexpr std::array<char, 8> Magic{ 'O', 'M', 'W', 'V', 'K', 'M', 'S', 'H' };
        constexpr std::uint32_t ByteOrder = 0x01020304;

        struct Header
        {
            std::array<char, 8> mMagic;
            std::uint32_t mVersion;
            std::uint32_t mHeaderSize;
            std::array<std::uint64_t, 2> mKey;
            std::uint32_t mVertexCount;
            std::uint32_t mIndexCount;
            std::uint32_t mVertexSize;
            std::uint32_t mByteOrder;
            // Over the header with this field zeroed, then the payload.
            std::array<std::uint64_t, 2> mChecksum;
        };
        static_assert(sizeof(Header) == 64);

        // Pack file: PackHeader, then records of { uint32 length, entry bytes }.
        // Each entry is exactly what encode() produces, including its key.
        constexpr std::array<char, 8> PackMagic{ 'O', 'M', 'W', 'V', 'K', 'P', 'A', 'K' };
        constexpr std::uint32_t PackVersion = 1;
        struct PackHeader
        {
            std::array<char, 8> mMagic;
            std::uint32_t mVersion;
            std::uint32_t mByteOrder;
        };
        static_assert(sizeof(PackHeader) == 16);

        std::array<std::uint64_t, 2> checksum(Header header, std::span<const std::byte> payload)
        {
            header.mChecksum = {};
            MeshHasher hasher;
            hasher.add(&header, sizeof(header));
            hasher.add(payload.data(), payload.size());
            return hasher.key().mHash;
        }

        std::int64_t now()
        {
            return std::filesystem::file_time_type::clock::now().time_since_epoch().count();
        }

        std::mutex sRegistryMutex;
        std::map<std::filesystem::path, std::weak_ptr<MeshDiskCache>> sRegistry;
    }

    std::string MeshCacheKey::name() const
    {
        static constexpr char digits[] = "0123456789abcdef";
        std::string result(32, '0');
        for (std::size_t word = 0; word < 2; ++word)
            for (std::size_t nibble = 0; nibble < 16; ++nibble)
                result[word * 16 + nibble] = digits[(mHash[word] >> (60 - nibble * 4)) & 0xf];
        return result;
    }

    std::optional<MeshCacheKey> MeshCacheKey::parse(std::string_view name)
    {
        if (name.size() != 32)
            return std::nullopt;
        MeshCacheKey key;
        for (std::size_t i = 0; i < 32; ++i)
        {
            const char c = name[i];
            std::uint64_t value;
            if (c >= '0' && c <= '9')
                value = c - '0';
            else if (c >= 'a' && c <= 'f')
                value = c - 'a' + 10;
            else
                return std::nullopt;
            key.mHash[i / 16] = (key.mHash[i / 16] << 4) | value;
        }
        return key;
    }

    void MeshHasher::add(const void* data, std::size_t size)
    {
        const auto* bytes = static_cast<const std::byte*>(data);
        // Chain fixed-size blocks so any length fits MurmurHash3's int.
        constexpr std::size_t block = 1 << 30;
        do
        {
            const std::size_t length = std::min(size, block);
            std::array<std::uint64_t, 2> out;
            MurmurHash3_x64_128(bytes, static_cast<int>(length), mState.data(), out.data());
            mState = out;
            bytes += length;
            size -= length;
        } while (size > 0);
    }

    std::shared_ptr<MeshDiskCache> MeshDiskCache::open(const std::filesystem::path& directory, std::uint64_t capacity)
    {
        std::lock_guard lock(sRegistryMutex);
        auto& slot = sRegistry[directory];
        if (auto existing = slot.lock())
            return existing;
        auto created = std::make_shared<MeshDiskCache>(directory, capacity);
        slot = created;
        return created;
    }

    MeshDiskCache::MeshDiskCache(
        std::filesystem::path directory, std::uint64_t capacity, std::uint64_t packedEntryBytes)
        : mDirectory(std::move(directory))
        , mCapacity(capacity)
        , mPackedEntryBytes(packedEntryBytes)
    {
        mThread = std::thread([this] { run(); });
    }

    MeshDiskCache::~MeshDiskCache()
    {
        {
            std::lock_guard lock(mMutex);
            mStopping = true;
        }
        mWake.notify_all();
        mThread.join();
    }

    std::filesystem::path MeshDiskCache::path(const MeshCacheKey& key) const
    {
        return mDirectory / (key.name() + Extension);
    }

    std::vector<std::byte> MeshDiskCache::encode(const MeshCacheKey& key, const MeshBuffers& mesh)
    {
        Header header{};
        header.mMagic = Magic;
        header.mVersion = MeshCacheFormatVersion;
        header.mHeaderSize = sizeof(Header);
        header.mKey = key.mHash;
        header.mVertexCount = static_cast<std::uint32_t>(mesh.mVertices.size());
        header.mIndexCount = static_cast<std::uint32_t>(mesh.mIndices.size());
        header.mVertexSize = sizeof(Render::Vertex);
        header.mByteOrder = ByteOrder;
        const std::size_t vertexBytes = mesh.mVertices.size() * sizeof(Render::Vertex);
        const std::size_t indexBytes = mesh.mIndices.size() * sizeof(std::uint32_t);
        std::vector<std::byte> result(sizeof(Header) + vertexBytes + indexBytes);
        if (vertexBytes)
            std::memcpy(result.data() + sizeof(Header), mesh.mVertices.data(), vertexBytes);
        if (indexBytes)
            std::memcpy(result.data() + sizeof(Header) + vertexBytes, mesh.mIndices.data(), indexBytes);
        header.mChecksum = checksum(header, std::span(result).subspan(sizeof(Header)));
        std::memcpy(result.data(), &header, sizeof(Header));
        return result;
    }

    std::optional<MeshBuffers> MeshDiskCache::decode(const MeshCacheKey& key, std::span<const std::byte> bytes)
    {
        Header header;
        if (bytes.size() < sizeof(Header))
            return std::nullopt;
        std::memcpy(&header, bytes.data(), sizeof(Header));
        if (header.mMagic != Magic || header.mVersion != MeshCacheFormatVersion || header.mHeaderSize != sizeof(Header)
            || header.mKey != key.mHash || header.mVertexSize != sizeof(Render::Vertex)
            || header.mByteOrder != ByteOrder || header.mVertexCount == 0 || header.mIndexCount == 0
            || header.mIndexCount % 3 != 0)
            return std::nullopt;
        const std::uint64_t vertexBytes = std::uint64_t(header.mVertexCount) * sizeof(Render::Vertex);
        const std::uint64_t indexBytes = std::uint64_t(header.mIndexCount) * sizeof(std::uint32_t);
        if (bytes.size() != sizeof(Header) + vertexBytes + indexBytes)
            return std::nullopt;
        const auto payload = bytes.subspan(sizeof(Header));
        if (checksum(header, payload) != header.mChecksum)
            return std::nullopt;
        MeshBuffers mesh;
        mesh.mVertices.resize(header.mVertexCount);
        mesh.mIndices.resize(header.mIndexCount);
        std::memcpy(mesh.mVertices.data(), payload.data(), vertexBytes);
        std::memcpy(mesh.mIndices.data(), payload.data() + vertexBytes, indexBytes);
        for (const auto index : mesh.mIndices)
            if (index >= header.mVertexCount)
                return std::nullopt;
        return mesh;
    }

    std::optional<MeshBuffers> MeshDiskCache::load(const MeshCacheKey& key)
    {
        std::optional<PackEntry> packed;
        {
            // Pack entries are only reachable through the index; the startup
            // scan is one directory listing plus the pack's record headers.
            std::unique_lock lock(mMutex);
            mDrained.wait(lock, [&] { return mIndexed; });
            if (const auto it = mPackIndex.find(key); it != mPackIndex.end())
                packed = it->second;
            else if (!mIndex.contains(key))
            {
                // Known absent: no file open on the hot path.
                ++mStats.mMisses;
                return std::nullopt;
            }
        }
        if (packed)
        {
            auto bytes = readPack(*packed);
            auto mesh = bytes ? decode(key, *bytes) : std::nullopt;
            std::lock_guard lock(mMutex);
            if (!mesh)
            {
                // Dead space stays in the pack; the entry is rebuilt and re-appended.
                mPackIndex.erase(key);
                ++mStats.mCorrupt;
                ++mStats.mMisses;
                return std::nullopt;
            }
            ++mStats.mHits;
            return mesh;
        }
        std::vector<std::byte> bytes;
        {
            std::ifstream file(path(key), std::ios::binary | std::ios::ate);
            if (file)
            {
                const auto size = static_cast<std::streamoff>(file.tellg());
                if (size > 0)
                {
                    bytes.resize(static_cast<std::size_t>(size));
                    file.seekg(0);
                    if (!file.read(reinterpret_cast<char*>(bytes.data()), size))
                        bytes.clear();
                }
            }
        }
        if (bytes.empty())
        {
            std::lock_guard lock(mMutex);
            ++mStats.mMisses;
            return std::nullopt;
        }
        auto mesh = decode(key, bytes);
        if (!mesh)
        {
            {
                std::lock_guard lock(mMutex);
                ++mStats.mCorrupt;
                ++mStats.mMisses;
            }
            push({ JobType::Remove, key, {} });
            return std::nullopt;
        }
        {
            std::lock_guard lock(mMutex);
            ++mStats.mHits;
        }
        push({ JobType::Touch, key, {} });
        return mesh;
    }

    bool MeshDiskCache::contains(const MeshCacheKey& key)
    {
        {
            std::lock_guard lock(mMutex);
            if (mPendingWrites.contains(key) || mIndex.contains(key) || mPackIndex.contains(key))
                return true;
            if (mIndexed)
                return false;
        }
        std::error_code error;
        return std::filesystem::is_regular_file(path(key), error);
    }

    void MeshDiskCache::store(const MeshCacheKey& key, const MeshBuffers& mesh, bool wait)
    {
        {
            std::unique_lock lock(mMutex);
            if (mPendingWrites.contains(key) || mIndex.contains(key) || mPackIndex.contains(key))
                return;
            if (wait)
                mDrained.wait(lock, [&] { return mStopping || mPendingBytes < MaxPendingBytes; });
            else if (mPendingBytes >= MaxPendingBytes)
            {
                ++mStats.mDropped;
                return;
            }
            mPendingWrites.insert(key);
        }
        Job job{ JobType::Write, key, encode(key, mesh) };
        {
            std::lock_guard lock(mMutex);
            mPendingBytes += job.mBytes.size();
            mJobs.push_back(std::move(job));
        }
        mWake.notify_one();
    }

    void MeshDiskCache::push(Job job)
    {
        {
            std::lock_guard lock(mMutex);
            mJobs.push_back(std::move(job));
        }
        mWake.notify_one();
    }

    void MeshDiskCache::flush()
    {
        std::unique_lock lock(mMutex);
        mDrained.wait(lock, [&] { return mIndexed && mJobs.empty() && !mBusy; });
    }

    void MeshDiskCache::waitIndexed()
    {
        std::unique_lock lock(mMutex);
        mDrained.wait(lock, [&] { return mIndexed; });
    }

    void MeshDiskCache::compact(std::unordered_set<MeshCacheKey, MeshCacheKeyHash> live)
    {
        waitIndexed();
        {
            std::lock_guard lock(mMutex);
            std::uint64_t used = 0;
            for (const auto& [key, entry] : mPackIndex)
                if (live.contains(key))
                    used += entry.mSize;
            // Meshes from outside the pre-build are not listed as live: leave
            // the pack alone until it is worth it.
            if (mPackBytes < packCapacity() / 4 || used > mPackBytes / 4 * 3)
                return;
            mLive = std::move(live);
        }
        push({ JobType::Compact, {}, {} });
        flush();
    }

    bool MeshDiskCache::full() const
    {
        std::lock_guard lock(mMutex);
        return mBytes + mPackBytes + mPendingBytes > mCapacity - mCapacity / 32;
    }

    // Cache thread.
    void MeshDiskCache::compactPack()
    {
        std::unordered_set<MeshCacheKey, MeshCacheKeyHash> live;
        std::vector<std::pair<MeshCacheKey, PackEntry>> keep;
        std::uint64_t before = 0;
        {
            std::lock_guard lock(mMutex);
            live.swap(mLive);
            before = mPackBytes;
            for (const auto& [key, entry] : mPackIndex)
                if (live.contains(key))
                    keep.emplace_back(key, entry);
        }
        std::sort(keep.begin(), keep.end(), [](const auto& a, const auto& b) { return a.second.mOffset < b.second.mOffset; });
        const auto file = mDirectory / PackName;
        auto temporary = file;
        temporary += ".tmp";
        std::uint64_t offset = sizeof(PackHeader);
        std::error_code error;
        {
            std::ofstream out(temporary, std::ios::binary | std::ios::trunc);
            const PackHeader header{ PackMagic, PackVersion, ByteOrder };
            out.write(reinterpret_cast<const char*>(&header), sizeof(header));
            for (auto& [key, entry] : keep)
            {
                const auto bytes = readPack(entry);
                if (!bytes)
                    continue;
                const auto length = static_cast<std::uint32_t>(bytes->size());
                out.write(reinterpret_cast<const char*>(&length), sizeof(length));
                out.write(reinterpret_cast<const char*>(bytes->data()), static_cast<std::streamsize>(bytes->size()));
                entry.mOffset = offset + sizeof(length);
                offset += sizeof(length) + length;
            }
            out.flush();
            if (!out)
            {
                out.close();
                std::filesystem::remove(temporary, error);
                return;
            }
        }
        mPackWriter.close();
        std::lock_guard readers(mPackReadMutex);
        mPackReader.close();
        std::filesystem::rename(temporary, file, error);
        if (error)
        {
            std::filesystem::remove(temporary, error);
            return;
        }
        // A reader that looked its entry up before this finds another key
        // there and takes it for a miss.
        std::lock_guard lock(mMutex);
        mPackIndex.clear();
        for (const auto& [key, entry] : keep)
            mPackIndex[key] = entry;
        mPackBytes = offset;
        mPackFull = false;
        Log(Debug::Info) << "Vulkan mesh cache: removed unused meshes from the pack, " << before / 1048576 << " to "
                         << offset / 1048576 << " MiB";
    }

    MeshCacheStats MeshDiskCache::stats() const
    {
        std::lock_guard lock(mMutex);
        auto result = mStats;
        result.mEntries = mIndex.size() + mPackIndex.size();
        result.mBytes = mBytes + mPackBytes;
        result.mPendingBytes = mPendingBytes;
        result.mIndexed = mIndexed;
        return result;
    }

    void MeshDiskCache::scan()
    {
        std::error_code error;
        std::filesystem::create_directories(mDirectory, error);
        std::vector<std::pair<MeshCacheKey, Entry>> found;
        std::vector<std::filesystem::path> stale;
        for (std::filesystem::directory_iterator it(mDirectory, error), end; !error && it != end; it.increment(error))
        {
            const auto& file = it->path();
            std::error_code fileError;
            if (!it->is_regular_file(fileError))
                continue;
            // Interrupted writes leave temporaries behind; nothing else owns them.
            if (file.extension() == ".tmp")
            {
                stale.push_back(file);
                continue;
            }
            if (file.extension() != Extension)
                continue;
            const auto key = MeshCacheKey::parse(file.stem().string());
            const auto size = it->file_size(fileError);
            if (!key || fileError)
                continue;
            const auto time = it->last_write_time(fileError);
            found.emplace_back(*key, Entry{ size, fileError ? 0 : time.time_since_epoch().count() });
        }
        for (const auto& file : stale)
            std::filesystem::remove(file, error);
        scanPack();
        std::lock_guard lock(mMutex);
        for (const auto& [key, entry] : found)
            if (mIndex.emplace(key, entry).second)
                mBytes += entry.mSize;
        mIndexed = true;
    }

    void MeshDiskCache::scanPack()
    {
        const auto file = mDirectory / PackName;
        std::error_code error;
        const auto size = std::filesystem::file_size(file, error);
        if (error)
            return;
        const auto reset = [&](std::string_view reason) {
            Log(Debug::Info) << "Vulkan mesh cache: starting a new mesh pack (" << reason << ")";
            std::filesystem::remove(file, error);
        };
        if (size > packCapacity())
            return reset("the old one exceeds three quarters of the cache size limit");
        std::ifstream in(file, std::ios::binary);
        PackHeader header{};
        if (!in.read(reinterpret_cast<char*>(&header), sizeof(header)) || header.mMagic != PackMagic
            || header.mVersion != PackVersion || header.mByteOrder != ByteOrder)
            return reset("unknown or outdated format");
        std::vector<std::pair<MeshCacheKey, PackEntry>> found;
        std::uint64_t offset = sizeof(PackHeader);
        while (offset + sizeof(std::uint32_t) + sizeof(Header) <= size)
        {
            std::uint32_t length = 0;
            Header entry{};
            in.seekg(static_cast<std::streamoff>(offset));
            if (!in.read(reinterpret_cast<char*>(&length), sizeof(length)) || length < sizeof(Header)
                || offset + sizeof(length) + length > size
                || !in.read(reinterpret_cast<char*>(&entry), sizeof(entry)) || entry.mMagic != Magic
                || entry.mHeaderSize != sizeof(Header))
                break;
            // Entries of another format version stay unreachable dead space.
            if (entry.mVersion == MeshCacheFormatVersion)
                found.emplace_back(MeshCacheKey{ entry.mKey }, PackEntry{ offset + sizeof(length), length });
            offset += sizeof(length) + length;
        }
        in.close();
        if (offset != size)
        {
            // An interrupted append: drop the torn tail so new records follow valid ones.
            std::filesystem::resize_file(file, offset, error);
            if (error)
                return reset("could not repair an interrupted write");
        }
        std::lock_guard lock(mMutex);
        for (const auto& [key, entry] : found)
            mPackIndex[key] = entry;
        mPackBytes = offset;
    }

    bool MeshDiskCache::writePack(Job& job)
    {
        {
            std::lock_guard lock(mMutex);
            if (mPackFull)
                return false;
            if (mPackBytes + sizeof(std::uint32_t) + job.mBytes.size() > packCapacity())
            {
                mPackFull = true;
                Log(Debug::Info) << "Vulkan mesh cache: mesh pack reached " << mPackBytes / 1048576.0
                                 << " MiB (three quarters of vulkan mesh cache size); further small meshes use single files";
                return false;
            }
        }
        const auto file = mDirectory / PackName;
        if (!mPackWriter.is_open())
        {
            mPackWriter.open(file, std::ios::binary | std::ios::app);
            if (!mPackWriter)
                return false;
        }
        std::uint64_t start;
        {
            std::lock_guard lock(mMutex);
            start = mPackBytes;
        }
        if (start == 0)
        {
            const PackHeader header{ PackMagic, PackVersion, ByteOrder };
            mPackWriter.write(reinterpret_cast<const char*>(&header), sizeof(header));
            start = sizeof(header);
        }
        const auto length = static_cast<std::uint32_t>(job.mBytes.size());
        mPackWriter.write(reinterpret_cast<const char*>(&length), sizeof(length));
        mPackWriter.write(reinterpret_cast<const char*>(job.mBytes.data()), job.mBytes.size());
        // Readers use a separate handle: publish only flushed records.
        mPackWriter.flush();
        if (!mPackWriter)
        {
            mPackWriter.close();
            std::lock_guard lock(mMutex);
            mPackFull = true; // Disk full or read-only: stop trying this session.
            return false;
        }
        std::lock_guard lock(mMutex);
        mPackIndex[job.mKey] = { start + sizeof(length), length };
        mPackBytes = start + sizeof(length) + length;
        ++mStats.mWrites;
        mStats.mWriteBytes += job.mBytes.size();
        return true;
    }

    std::optional<std::vector<std::byte>> MeshDiskCache::readPack(const PackEntry& entry)
    {
        std::vector<std::byte> bytes(static_cast<std::size_t>(entry.mSize));
        std::lock_guard lock(mPackReadMutex);
        if (!mPackReader.is_open())
        {
            mPackReader.open(mDirectory / PackName, std::ios::binary);
            if (!mPackReader)
                return std::nullopt;
        }
        // Appends since the last read lie past the previous end of file.
        mPackReader.clear();
        mPackReader.seekg(static_cast<std::streamoff>(entry.mOffset));
        if (!mPackReader.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size())))
        {
            mPackReader.clear();
            return std::nullopt;
        }
        return bytes;
    }

    void MeshDiskCache::write(Job& job)
    {
        if (job.mBytes.size() < mPackedEntryBytes && writePack(job))
            return;
        const auto target = path(job.mKey);
        auto temporary = target;
        temporary += ".";
        temporary += std::to_string(std::hash<std::thread::id>{}(std::this_thread::get_id()) & 0xffff);
        temporary += ".tmp";
        std::error_code error;
        bool written = false;
        {
            std::ofstream file(temporary, std::ios::binary | std::ios::trunc);
            if (file)
            {
                file.write(reinterpret_cast<const char*>(job.mBytes.data()), job.mBytes.size());
                written = static_cast<bool>(file);
            }
        }
        if (written)
        {
            std::filesystem::rename(temporary, target, error);
            written = !error;
        }
        if (!written)
        {
            std::filesystem::remove(temporary, error);
            return;
        }
        std::lock_guard lock(mMutex);
        auto [it, inserted] = mIndex.try_emplace(job.mKey);
        if (!inserted)
            mBytes -= it->second.mSize;
        it->second = { job.mBytes.size(), now() };
        mBytes += job.mBytes.size();
        ++mStats.mWrites;
        mStats.mWriteBytes += job.mBytes.size();
    }

    void MeshDiskCache::evict()
    {
        std::vector<std::pair<std::int64_t, MeshCacheKey>> order;
        std::uint64_t target;
        {
            std::lock_guard lock(mMutex);
            // Single files get whatever the pack does not use.
            const std::uint64_t capacity = mCapacity - std::min(mPackBytes, mCapacity);
            if (mBytes <= capacity)
                return;
            // Hysteresis: one sort frees a tenth of the capacity.
            target = capacity - capacity / 10;
            order.reserve(mIndex.size());
            for (const auto& [key, entry] : mIndex)
                order.emplace_back(entry.mStamp, key);
        }
        std::sort(order.begin(), order.end(),
            [](const auto& a, const auto& b) { return a.first != b.first ? a.first < b.first : a.second.mHash < b.second.mHash; });
        for (const auto& [stamp, key] : order)
        {
            {
                std::lock_guard lock(mMutex);
                if (mBytes <= target)
                    break;
            }
            std::error_code error;
            std::filesystem::remove(path(key), error);
            std::lock_guard lock(mMutex);
            const auto it = mIndex.find(key);
            if (it == mIndex.end())
                continue;
            mBytes -= it->second.mSize;
            mIndex.erase(it);
            ++mStats.mEvictions;
        }
    }

    void MeshDiskCache::run()
    {
        scan();
        evict();
        mDrained.notify_all();
        while (true)
        {
            Job job;
            {
                std::unique_lock lock(mMutex);
                mWake.wait(lock, [&] { return mStopping || !mJobs.empty(); });
                // Shutdown still writes what is queued (bounded by MaxPendingBytes).
                if (mJobs.empty())
                    break;
                job = std::move(mJobs.front());
                mJobs.pop_front();
                mBusy = true;
            }
            try
            {
                switch (job.mType)
                {
                    case JobType::Write:
                        write(job);
                        break;
                    case JobType::Compact:
                        compactPack();
                        break;
                    case JobType::Touch:
                    {
                        std::error_code error;
                        std::filesystem::last_write_time(
                            path(job.mKey), std::filesystem::file_time_type::clock::now(), error);
                        std::lock_guard lock(mMutex);
                        if (const auto it = mIndex.find(job.mKey); it != mIndex.end())
                            it->second.mStamp = now();
                        break;
                    }
                    case JobType::Remove:
                    {
                        std::error_code error;
                        std::filesystem::remove(path(job.mKey), error);
                        std::lock_guard lock(mMutex);
                        if (const auto it = mIndex.find(job.mKey); it != mIndex.end())
                        {
                            mBytes -= it->second.mSize;
                            mIndex.erase(it);
                        }
                        mPackIndex.erase(job.mKey);
                        break;
                    }
                }
                if (job.mType == JobType::Write)
                    evict();
            }
            catch (const std::exception& error)
            {
                Log(Debug::Warning) << "Vulkan mesh cache: " << error.what();
            }
            {
                std::lock_guard lock(mMutex);
                if (job.mType == JobType::Write)
                {
                    mPendingWrites.erase(job.mKey);
                    mPendingBytes -= job.mBytes.size();
                }
                mBusy = false;
            }
            mDrained.notify_all();
        }
        std::lock_guard lock(mMutex);
        mBusy = false;
        mDrained.notify_all();
    }
}
