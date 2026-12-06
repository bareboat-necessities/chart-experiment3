#pragma once

#include "raster.hpp"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <stop_token>

namespace chart {

inline constexpr std::uint32_t maxNoaaRasterEdge = 4096;
inline constexpr std::uint64_t maxNoaaRasterPixels = 8'388'608;

struct NoaaRasterExtent {
    Bounds bounds;
    std::uint32_t width;
    std::uint32_t height;
};

// Widen a viewport image at its exact scale so that small pans stay inside it.
// The edges are snapped to a pixel grid at that scale, so nearby views request,
// and cache, the same image. Without room in the size limits the viewport is
// returned unchanged.
NoaaRasterExtent padNoaaRaster(Bounds visible, std::uint32_t width, std::uint32_t height);

// True when an image covers the visible extent at its resolution.
bool noaaRasterCovers(const NoaaRasterExtent& image, Bounds visible, std::uint32_t width,
                      std::uint32_t height);

// A cache entry is valid for one exact extent and pixel size. A canceled or
// unsupported viewport, or an offline cache miss, returns no image.
std::optional<Raster> loadNoaaRaster(Bounds bounds, std::uint32_t width, std::uint32_t height,
                                     const std::filesystem::path& cacheDirectory, bool offline,
                                     bool refresh, std::stop_token stop = {});

} // namespace chart
