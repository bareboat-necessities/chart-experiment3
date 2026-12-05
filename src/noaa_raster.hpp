#pragma once

#include "raster.hpp"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <stop_token>

namespace chart {

inline constexpr std::uint32_t maxNoaaRasterEdge = 4096;
inline constexpr std::uint64_t maxNoaaRasterPixels = 8'388'608;

// A cache entry is valid for one exact extent and pixel size. A canceled or
// unsupported viewport, or an offline cache miss, returns no image.
std::optional<Raster> loadNoaaRaster(Bounds bounds, std::uint32_t width, std::uint32_t height,
                                     const std::filesystem::path& cacheDirectory, bool offline,
                                     bool refresh, std::stop_token stop = {});

} // namespace chart
