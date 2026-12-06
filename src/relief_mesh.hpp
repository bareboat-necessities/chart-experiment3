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
    // Consecutive pairs of charted shoreline endpoints at nominal elevation zero.
    std::vector<ReliefVertex> shorelines{};
};

enum class ReliefRasterKind { regional, encDepth, landDem };

struct ReliefRaster {
    std::filesystem::path path;
    double offsetMeters{};
    bool landOnly{};
    ReliefRasterKind kind{ReliefRasterKind::regional};
};

enum class ReliefControlKind { depth, depthLimit };

// Positions are global Web Mercator coordinates. Elevations are signed metres.
struct ReliefControl {
    Point position;
    float elevation;
    ReliefControlKind kind;
};

struct ReliefContourSegment {
    Point start;
    Point end;
    float elevation;
};

struct ReliefLandMask {
    std::span<const unsigned char> polygonWkb;
    std::size_t firstExcludedRaster;
};

// Charted depth samples hold their encoded elevations. Between samples,
// local regional bathymetry shape can soften charted interpolation. The DEM
// supplies inland heights, with the charted shoreline tied to nominal zero.
// Sources should include two mesh intervals of padding around the tile.
ReliefMesh prepareReliefMesh(Bounds tile, std::span<const ReliefRaster> rasters,
                             int gridIntervals, std::stop_token stop = {},
                             std::span<const ReliefControl> controls = {},
                             std::span<const ReliefContourSegment> shorelines = {},
                             std::span<const ReliefLandMask> landMasks = {});

} // namespace chart
