#pragma once

#include <filesystem>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace chart {

// Longitude and latitude in degrees. West greater than east crosses the antimeridian.
struct NoaaArea {
    double west;
    double south;
    double east;
    double north;
};

NoaaArea parseNoaaArea(std::string_view coordinates);
std::vector<std::string> noaaCellsForArea(const NoaaArea& area, const std::filesystem::path& cacheDir,
                                         bool refresh, bool offline, std::stop_token stop = {});

} // namespace chart
