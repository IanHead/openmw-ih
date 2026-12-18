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

    MeshDiskCache::MeshDiskCache(std::filesystem::path directory, std::uint64_t capacity)
        : mDirectory(std::move(directory))
        , mCapacity(capacity)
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
            if (mPendingWrites.contains(key) || mIndex.contains(key))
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
            if (mPendingWrites.contains(key) || mIndex.contains(key))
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

    MeshCacheStats MeshDiskCache::stats() const
    {
        std::lock_guard lock(mMutex);
        auto result = mStats;
        result.mEntries = mIndex.size();
        result.mBytes = mBytes;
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
        std::lock_guard lock(mMutex);
        for (const auto& [key, entry] : found)
            if (mIndex.emplace(key, entry).second)
                mBytes += entry.mSize;
        mIndexed = true;
    }

    void MeshDiskCache::write(Job& job)
    {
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
            if (mBytes <= mCapacity)
                return;
            // Hysteresis: one sort frees a tenth of the capacity.
            target = mCapacity - mCapacity / 10;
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
