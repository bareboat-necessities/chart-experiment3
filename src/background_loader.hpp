#pragma once

#include "charts.hpp"

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <optional>
#include <thread>

namespace chart {

class PreparationPool;

struct LoadUpdate {
    std::vector<Chart> charts;
    std::vector<std::string> retiredCells;
    std::optional<LoadProgress> progress;
    std::string error;
    bool finished{};
};

// Created and read on the SDL thread. Its worker only talks to SDL via
// SDL_PushEvent, and joins before the window and SDL are torn down.
class BackgroundLoader {
public:
    BackgroundLoader(PreparationPool& preparation, ChartSources sources, bool followViewport, bool pinStartupCells);
    ~BackgroundLoader() = default;
    void cancel() { worker_.request_stop(); }

    void requestViewport(NoaaViewport viewport);
    std::optional<LoadUpdate> take();
    [[nodiscard]] bool busy() const;
private:
    struct ViewRequest {
        NoaaViewport viewport;
        std::chrono::steady_clock::time_point requested;

        bool operator==(const ViewRequest&) const = default;
    };

    void wake();
    void load(PreparationPool& preparation, ChartSources sources, std::stop_token stop);
    // While a view's work runs, react to the next settled request: cancel the
    // cells it no longer shows, or all prefetch work.
    void watch(std::stop_token done, const ChartSources& sources, CellCancellation* cells);

    const std::uint32_t wakeEvent_;
    const bool followViewport_;
    const bool pinStartupCells_;
    mutable std::mutex mutex_;
    std::condition_variable_any changed_;
    std::optional<ViewRequest> viewport_;
    bool viewportPending_{};
    bool busy_{true};
    std::stop_source viewportStop_;
    std::optional<LoadUpdate> updates_;
    std::jthread worker_;
};

} // namespace chart
