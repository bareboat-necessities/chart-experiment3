#pragma once

#include "relief_mesh.hpp"

#include <optional>
#include <string_view>

namespace chart {

// Prepare a small harbor/berthing cell from the local NOAA ZIP. Values are
// signed heights relative to the cell's chart datum, with no data on land.
std::optional<ReliefRaster> prepareEncRelief(const std::filesystem::path& cacheDirectory,
                                             std::string_view cell, std::stop_token stop = {});

} // namespace chart
