#ifndef OPENMW_APPS_OPENMW_MWWORLD_POSITIONCELLGRID_H
#define OPENMW_APPS_OPENMW_MWWORLD_POSITIONCELLGRID_H

#include <span>
#include <vector>

#include <osg/Vec3f>
#include <osg/Vec4i>

#include <components/esm/refid.hpp>

namespace MWWorld
{
    struct PositionCellGrid
    {
        osg::Vec3f mPosition;
        osg::Vec4i mCellBounds;
    };

    /// Positions closer than this share one preload.
    constexpr float terrainPreloadMergeDistance = 128.f;

    /// @return Primary and detached camera positions.
    std::vector<PositionCellGrid> terrainPreloadPositions(const osg::Vec3f& primary, const osg::Vec3f& playerPos,
        const osg::Vec3f& cameraPos, bool cameraDetached, const osg::Vec4i& grid, ESM::RefId worldspace);

    // The two below come from the Clockwork branch of OpenMW by OursCodeur (GPL 3).

    /// Goes on preparing the grid that is drawn while the next one is prepared.
    void keepDrawnGrid(std::vector<PositionCellGrid>& positions, const osg::Vec4i& drawn);
    /// @return Whether a running preload is still of use.
    bool keepsRunningPreload(std::span<const PositionCellGrid> running, std::span<const PositionCellGrid> requested);
}

#endif
