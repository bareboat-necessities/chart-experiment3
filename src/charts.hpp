#pragma once

#include "chart.hpp"

#include <filesystem>

namespace chart {

struct ChartSources {
    std::filesystem::path cacheDirectory;
    std::vector<std::string> noaaCells;
    std::vector<std::filesystem::path> localInputs;
    bool refresh{};
    bool offline{};
};

std::filesystem::path defaultCacheDirectory();
std::vector<Chart> loadCharts(const ChartSources& sources);

} // namespace chart
