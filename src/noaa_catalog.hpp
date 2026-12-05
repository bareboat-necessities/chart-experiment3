#pragma once

#include "chart.hpp"

#include <filesystem>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace chart {

// Longitude and latitude in degrees. West greater than east crosses the antimeridian.
struct NoaaArea {
    double west;
    double south;
    double east;
    double north;

    bool operator==(const NoaaArea&) const = default;
};

struct NoaaViewport {
    NoaaArea area;
    unsigned maxUsageBand;
    std::optional<std::pair<double, double>> center{}; // Longitude and latitude in degrees.

    bool operator==(const NoaaViewport&) const = default;
};

struct NoaaViewSelection {
    std::vector<std::string> visible;
    std::vector<std::string> nearby;
};

NoaaArea parseNoaaArea(std::string_view coordinates);
std::vector<std::string> noaaCellsForArea(const NoaaArea& area, const std::filesystem::path& cacheDir,
                                         bool refresh, bool offline, std::stop_token stop = {});
NoaaViewport noaaViewport(View view, Point logicalSize);
std::vector<std::string> noaaCellsForViewport(const NoaaViewport& viewport, const std::filesystem::path& cacheDir,
                                             bool refresh, bool offline, std::stop_token stop = {});
// Select viewport cells and additional coverage within a radius of its center, nearest first.
NoaaViewSelection noaaCellsForViewportAndNearby(const NoaaViewport& viewport,
                                                const std::filesystem::path& cacheDir,
                                                bool refresh, bool offline, std::stop_token stop = {},
                                                unsigned prefetchNm = 200);

} // namespace chart
