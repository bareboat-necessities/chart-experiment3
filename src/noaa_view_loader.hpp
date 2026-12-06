#pragma once

#include "raster.hpp"

#include <condition_variable>
#include <chrono>
#include <filesystem>
#include <mutex>
#include <optional>
#include <stop_token>
#include <thread>

namespace chart {

struct NoaaViewUpdate {
    std::optional<Raster> raster;
    std::string error;
};

// Each image is padded beyond the view, so pans within it need no request.
// Jobs are coalesced while the view moves. Completed images are transferred to
// the window thread via take(), with an SDL user event to wake a waiting window.
class NoaaViewLoader {
public:
    NoaaViewLoader(std::filesystem::path cache, bool offline, bool refresh, std::uint32_t wakeEvent);
    ~NoaaViewLoader() = default;
    void cancel() { worker_.request_stop(); }

    // Returns true when a new image is needed for the visible extent.
    bool request(Bounds visible, std::uint32_t width, std::uint32_t height);
    void suspend();
    std::optional<NoaaViewUpdate> take();

private:
    struct Request {
        Bounds bounds;
        std::uint32_t width;
        std::uint32_t height;
        std::uint64_t id;
        std::chrono::steady_clock::time_point due;
        bool failed{}; // Completed without an image.
    };

    void run(std::stop_token stop);

    const std::filesystem::path cache_;
    const bool offline_;
    const bool refresh_;
    const std::uint32_t wakeEvent_;
    std::mutex mutex_;
    std::condition_variable_any changed_;
    std::optional<Request> view_;
    std::uint64_t generation_{};
    std::optional<NoaaViewUpdate> update_;
    std::stop_source downloadStop_;
    std::jthread worker_;
};

} // namespace chart
