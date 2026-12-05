#pragma once

#include "chart.hpp"
#include "native_portrayal_options.hpp"
#include "noaa_catalog.hpp"

#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <stop_token>

namespace chart {

struct ChartSources {
    std::filesystem::path cacheDirectory;
    std::vector<std::string> noaaCells;
    std::vector<std::filesystem::path> localInputs;
    bool refresh{};
    bool offline{};
    unsigned downloadJobs{4};
    unsigned prefetchNm{200};
    std::optional<NoaaArea> area;
    std::optional<unsigned> areaUsageBand;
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

// Keep the compiler and atlas for successive loads with the same cache and portrayal settings.
class ChartLoader {
public:
    ChartLoader();
    ~ChartLoader();

    void stream(const ChartSources& sources, const std::function<void(Chart)>& onChart,
                const std::function<void(LoadProgress)>& onProgress, std::stop_token stop);
    bool warmNoaa(const ChartSources& sources, const std::string& cell, std::stop_token stop);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Downloads ahead in queue order. A single compiler consumes results in that same order.
class NoaaDownloads {
public:
    NoaaDownloads(const ChartSources& sources, const std::vector<std::string>& cells, std::stop_token stop);
    ~NoaaDownloads();
    bool wait(std::size_t index);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Callbacks run on the calling thread. Successfully prepared cells are offered
// before any later error is reported. A stop request ends the stream quietly.
void streamCharts(const ChartSources& sources, const std::function<void(Chart)>& onChart,
                  const std::function<void(LoadProgress)>& onProgress = {}, std::stop_token stop = {});

} // namespace chart
