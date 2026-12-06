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
// Recent movement of the view, used to rank nearby cells for prefetch.
struct NoaaMotion {
    double east{}; // Direction of travel over the ground, in any unit. Zero when still.
    double north{};
    int zoom{}; // Positive while zooming in, negative while zooming out.
};

// Select viewport cells and additional coverage within a radius of its center.
// Nearby cells come nearest first, with cells ahead of the motion and in the
// band the view is zooming toward ranked closer.
NoaaViewSelection noaaCellsForViewportAndNearby(const NoaaViewport& viewport,
                                                const std::filesystem::path& cacheDir,
                                                bool refresh, bool offline, std::stop_token stop = {},
                                                unsigned prefetchNm = 200, NoaaMotion motion = {});

} // namespace chart
