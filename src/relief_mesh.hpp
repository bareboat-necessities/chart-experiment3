#pragma once

#include "chart.hpp"

#include <filesystem>
#include <span>
#include <stop_token>

namespace chart {

struct ReliefVertex {
    // Local Web Mercator east and north coordinates, with signed elevation in metres.
    float x, y, elevation;
    // Normal in east, north, up order.
    float nx, ny, nz;
};

struct ReliefMesh {
    Bounds bounds;
    Point origin;
    std::vector<ReliefVertex> vertices;
    std::vector<std::uint32_t> indices;
    float minimumElevation{}, maximumElevation{};
};

struct ReliefRaster {
    std::filesystem::path path;
    double offsetMeters{};
    bool landOnly{};
};

// The first valid sample wins within each source class. Land-only sources can
// refine the elevation but cannot replace negative bathymetry.
// Sources should include at least one mesh interval of padding around the tile.
ReliefMesh prepareReliefMesh(Bounds tile, std::span<const ReliefRaster> rasters,
                             int gridIntervals, std::stop_token stop = {});

} // namespace chart
