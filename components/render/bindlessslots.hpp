#ifndef OPENMW_COMPONENTS_RENDER_BINDLESSSLOTS_H
#define OPENMW_COMPONENTS_RENDER_BINDLESSSLOTS_H

#include <cstdint>
#include <deque>
#include <optional>
#include <stdexcept>

namespace Render
{
    // Stable indices into a fixed-capacity bindless descriptor array. Indices
    // below `reserved` are never handed out (fallback descriptors). A released
    // index becomes reusable only `delay` submissions after its release, so a
    // frame still in flight never samples a descriptor rewritten under it.
    // Recycled indices are preferred over fresh ones to bound the high-water
    // mark. All operations belong to the rendering thread.
    class BindlessSlots
    {
    public:
        BindlessSlots(std::uint32_t capacity, std::uint32_t reserved, std::uint64_t delay)
            : mCapacity(capacity)
            , mReserved(reserved)
            , mNext(reserved)
            , mDelay(delay)
        {
            if (reserved >= capacity)
                throw std::invalid_argument("Bindless slot capacity must exceed its reserved slots");
        }

        std::optional<std::uint32_t> allocate(std::uint64_t submission)
        {
            if (!mRetired.empty() && mRetired.front().mSubmission + mDelay <= submission)
            {
                const auto slot = mRetired.front().mSlot;
                mRetired.pop_front();
                return slot;
            }
            if (mNext < mCapacity)
                return mNext++;
            return std::nullopt;
        }

        // Submissions are nondecreasing, keeping the retired queue ordered.
        void release(std::uint32_t slot, std::uint64_t submission)
        {
            if (slot < mReserved || slot >= mNext)
                throw std::invalid_argument("Released bindless slot was never allocated");
            mRetired.push_back({ slot, submission });
        }

        std::uint32_t capacity() const { return mCapacity; }
        std::uint32_t live() const { return mNext - mReserved - static_cast<std::uint32_t>(mRetired.size()); }

    private:
        struct Retired
        {
            std::uint32_t mSlot;
            std::uint64_t mSubmission;
        };
        std::uint32_t mCapacity;
        std::uint32_t mReserved;
        std::uint32_t mNext;
        std::uint64_t mDelay;
        std::deque<Retired> mRetired;
    };
}

#endif
