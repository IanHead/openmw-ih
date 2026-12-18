#include <components/render/bindlessslots.hpp>
#include <gtest/gtest.h>

namespace
{
    TEST(RenderBindlessSlots, SkipsReservedSlotsAndStopsAtCapacity)
    {
        Render::BindlessSlots slots(4, 1, 3);
        EXPECT_EQ(slots.allocate(0), 1u);
        EXPECT_EQ(slots.allocate(0), 2u);
        EXPECT_EQ(slots.allocate(0), 3u);
        EXPECT_EQ(slots.allocate(0), std::nullopt);
        EXPECT_EQ(slots.live(), 3u);
    }

    TEST(RenderBindlessSlots, ReusesReleasedSlotsOnlyAfterTheDelay)
    {
        Render::BindlessSlots slots(8, 1, 3);
        const auto first = slots.allocate(10);
        ASSERT_TRUE(first);
        slots.release(*first, 10);
        // Frames up to submission 12 may still sample the old descriptor.
        EXPECT_NE(slots.allocate(12), first);
        EXPECT_EQ(slots.allocate(13), first);
    }

    TEST(RenderBindlessSlots, PrefersRecycledSlotsInReleaseOrder)
    {
        Render::BindlessSlots slots(8, 1, 1);
        const auto a = *slots.allocate(0);
        const auto b = *slots.allocate(0);
        slots.release(b, 1);
        slots.release(a, 2);
        EXPECT_EQ(slots.allocate(3), b);
        EXPECT_EQ(slots.allocate(3), a);
        EXPECT_EQ(slots.allocate(3), 3u);
    }

    TEST(RenderBindlessSlots, RejectsInvalidReleases)
    {
        Render::BindlessSlots slots(4, 1, 1);
        EXPECT_THROW(slots.release(0, 0), std::invalid_argument);
        EXPECT_THROW(slots.release(2, 0), std::invalid_argument);
        EXPECT_THROW(Render::BindlessSlots(1, 1, 1), std::invalid_argument);
    }
}
