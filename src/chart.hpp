#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace chart {

struct Point {
    double x{};
    double y{};
};

struct Bounds {
    double west{std::numeric_limits<double>::infinity()};
    double south{std::numeric_limits<double>::infinity()};
    double east{-std::numeric_limits<double>::infinity()};
    double north{-std::numeric_limits<double>::infinity()};

    [[nodiscard]] bool valid() const {
        return std::isfinite(west) && std::isfinite(south) && std::isfinite(east) &&
               std::isfinite(north) && west <= east && south <= north;
    }
    void include(Point point) {
        west = std::min(west, point.x);
        south = std::min(south, point.y);
        east = std::max(east, point.x);
        north = std::max(north, point.y);
    }
    void merge(Bounds other) {
        if (other.valid()) {
            include({other.west, other.south});
            include({other.east, other.north});
        }
    }
    [[nodiscard]] bool intersects(Bounds other) const {
        return west <= other.east && east >= other.west && south <= other.north && north >= other.south;
    }
    [[nodiscard]] Point center() const {
        return {(west + east) * 0.5, (south + north) * 0.5};
    }
};

constexpr double worldWidth = 40075016.68557849;
constexpr double metersPerDegree = worldWidth / 360.0;
constexpr double maximumLatitude = 85.0511287798066;

inline Point mercator(double longitude, double latitude) {
    constexpr double radians = 0.017453292519943295;
    return {longitude * metersPerDegree,
            std::asinh(std::tan(std::clamp(latitude, -maximumLatitude, maximumLatitude) * radians)) *
                metersPerDegree / radians};
}

// World coordinates are local to the tile in projected metres. The offsets
// point up along Y and use logical pixels at the symbol's reference size.
struct Vertex {
    float x{};
    float y{};
    float offsetX{};
    float offsetY{};
    std::uint32_t rgba{};
    float u{-1}; // -1 for a solid vertex, otherwise normalized atlas coordinates.
    float v{};
    // Projected metres per reference pixel. Zero fixes the size in pixels;
    // a negative value limits the size to reference pixels when zooming in.
    float offsetScale{};
};
static_assert(sizeof(Vertex) == 32);

constexpr std::uint32_t color(unsigned r, unsigned g, unsigned b, unsigned a = 255) {
    return (a << 24U) | (b << 16U) | (g << 8U) | r;
}

enum class ReliefKind : std::uint8_t { area, geographicLabel, buoy };

struct ReliefRange {
    ReliefKind kind;
    std::uint32_t firstVertex;
    std::uint32_t vertexCount;
};

// A tile is a contiguous batch of triangles with a shared local origin, paint
// order and zoom threshold. Paint orders increase from background to foreground.
struct Tile {
    Point origin;
    Bounds bounds;
    std::uint32_t order{};
    float maxMetersPerPixel{}; // Zero means visible at every zoom.
    std::vector<Vertex> vertices;
    // Ordered, disjoint subsets of the existing triangles. Point ranges
    // share an anchor and leave the ordinary chart's vertex order intact.
    std::vector<ReliefRange> reliefRanges{};

    void markRelief(ReliefKind kind, std::uint32_t first) {
        const auto count = static_cast<std::uint32_t>(vertices.size()) - first;
        if (count == 0) return;
        if (!reliefRanges.empty()) {
            auto& previous = reliefRanges.back();
            if (previous.kind == kind && previous.firstVertex + previous.vertexCount == first &&
                (kind == ReliefKind::area ||
                 (vertices[previous.firstVertex].x == vertices[first].x &&
                  vertices[previous.firstVertex].y == vertices[first].y))) {
                previous.vertexCount += count;
                return;
            }
        }
        reliefRanges.push_back({kind, first, count});
    }
};

struct SymbolAtlas {
    std::vector<std::uint8_t> rgba;
    std::uint32_t width{};
    std::uint32_t height{};
    std::uint32_t background{color(147, 174, 187)};
};

struct EncSource {
    std::filesystem::path path;
    // Selects a local ZIP member in sorted base-path order. NOAA ZIPs use the
    // cell name and loose cells open the base file directly.
    std::optional<std::size_t> archiveIndex;
    std::string fingerprint{};

    bool operator==(const EncSource&) const = default;
};

struct Chart {
    std::string name;
    Bounds bounds;
    std::uint32_t compilationScale{}; // Denominator, when present in the ENC.
    std::uint32_t usageBand{};
    std::vector<Tile> tiles;
    std::shared_ptr<const SymbolAtlas> atlas{};
    EncSource encSource{}; // Attached by the source loader after cache reads.
};

struct View {
    Point center;
    double metersPerPixel{1.0}; // Per logical window pixel.
    double rotation{}; // Clockwise chart rotation, in degrees.
    double tilt{}; // Tilt from overhead, in degrees.
};

} // namespace chart
