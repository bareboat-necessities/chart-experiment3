#pragma once

#include "chart.hpp"

#include <filesystem>
#include <optional>
#include <span>
#include <stop_token>

namespace chart {

enum class ReliefMaterial : std::uint32_t { inferred, land, water };

struct ReliefVertex {
    // Local Web Mercator east and north coordinates, with signed elevation in metres.
    float x, y, elevation;
    // Normal in east, north, up order.
    float nx, ny, nz;
    ReliefMaterial material{ReliefMaterial::inferred};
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

struct ReliefSurfaceMask {
    std::span<const unsigned char> landWkb;
    std::span<const unsigned char> waterWkb;
};

// Charted depth samples hold their encoded elevations. Between samples,
// local regional bathymetry shape can soften charted interpolation. The DEM
// supplies inland heights, with the charted shoreline tied to nominal zero.
// Sources should include two mesh intervals of padding around the tile.
ReliefMesh prepareReliefMesh(Bounds tile, std::span<const ReliefRaster> rasters,
                             int gridIntervals, std::stop_token stop = {},
                             std::span<const ReliefControl> controls = {},
                             std::span<const ReliefContourSegment> shorelines = {},
                             std::span<const ReliefSurfaceMask> surfaceMasks = {});

// Relief meshes are stored by a key over all their inputs. A missing,
// damaged or foreign file reads as nothing; writes are atomic.
std::optional<ReliefMesh> readReliefMesh(const std::filesystem::path& path);
void writeReliefMesh(const std::filesystem::path& path, const ReliefMesh& mesh);

} // namespace chart
