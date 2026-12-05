#pragma once

#include "charts.hpp"

#include <cstdint>
#include <mutex>
#include <optional>
#include <thread>

namespace chart {

struct LoadUpdate {
    std::vector<Chart> charts;
    std::optional<LoadProgress> progress;
    std::string error;
    bool finished{};
};

// Created and read on the SDL thread. Its worker only talks to SDL via
// SDL_PushEvent, and joins before the window and SDL are torn down.
class BackgroundLoader {
public:
    explicit BackgroundLoader(ChartSources sources);
    ~BackgroundLoader() = default;

    std::optional<LoadUpdate> take();
private:
    void wake();
    void load(const ChartSources& sources, std::stop_token stop);

    const std::uint32_t wakeEvent_;
    std::mutex mutex_;
    std::optional<LoadUpdate> updates_;
    std::jthread worker_;
};

} // namespace chart
