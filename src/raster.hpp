#pragma once

#include "chart.hpp"

namespace chart {

struct Raster {
    Bounds bounds;
    std::uint32_t width{};
    std::uint32_t height{};
    // Straight-alpha RGBA8 in sRGB, from the north edge to the south edge.
    std::vector<std::uint8_t> rgba;
};

} // namespace chart
