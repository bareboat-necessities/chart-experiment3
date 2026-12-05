#pragma once

#include "chart.hpp"
#include "native_portrayal_options.hpp"
#include "noaa_catalog.hpp"

#include <filesystem>
#include <functional>
#include <optional>
#include <stop_token>

namespace chart {

struct ChartSources {
    std::filesystem::path cacheDirectory;
    std::vector<std::string> noaaCells;
    std::vector<std::filesystem::path> localInputs;
    bool refresh{};
    bool offline{};
    std::optional<NoaaArea> area;
    NativePortrayalOptions portrayal;
    std::filesystem::path catalogue;
    bool allowBasicPortrayal{true};
};

struct LoadProgress {
    std::size_t completed{};
    std::size_t total{};
    std::string label;
};

std::filesystem::path defaultCacheDirectory();

// Callbacks run on the calling thread. Successfully prepared cells are offered
// before any later error is reported. A stop request ends the stream quietly.
void streamCharts(const ChartSources& sources, const std::function<void(Chart)>& onChart,
                  const std::function<void(LoadProgress)>& onProgress = {}, std::stop_token stop = {});

} // namespace chart
