#include "noaa_view_loader.hpp"

#include "noaa_raster.hpp"

#include <SDL.h>

#include <chrono>
#include <utility>

namespace chart {

NoaaViewLoader::NoaaViewLoader(std::filesystem::path cache, bool offline, bool refresh,
                               std::uint32_t wakeEvent)
    : cache_(std::move(cache)), offline_(offline), refresh_(refresh), wakeEvent_(wakeEvent),
      worker_([this](std::stop_token stop) { run(stop); }) {}

bool NoaaViewLoader::request(Bounds visible, std::uint32_t width, std::uint32_t height) {
    const std::lock_guard lock(mutex_);
    // The image shown, or still loading, keeps serving while it covers the view.
    if (view_ && !view_->failed &&
        noaaRasterCovers({view_->bounds, view_->width, view_->height}, visible, width, height)) {
        return false;
    }
    const auto [bounds, paddedWidth, paddedHeight] = padNoaaRaster(visible, width, height);
    // After a failure, a view that needs a different image tries again.
    if (view_ && view_->failed && view_->width == paddedWidth && view_->height == paddedHeight &&
        view_->bounds.west == bounds.west && view_->bounds.south == bounds.south &&
        view_->bounds.east == bounds.east && view_->bounds.north == bounds.north) {
        return false;
    }

    constexpr auto settle = std::chrono::milliseconds(200);
    const auto due = std::chrono::steady_clock::now() + (offline_ ? std::chrono::milliseconds(0) : settle);
    view_ = Request{bounds, paddedWidth, paddedHeight, ++generation_, due};
    update_.reset();
    downloadStop_.request_stop();
    changed_.notify_one();
    return true;
}

void NoaaViewLoader::suspend() {
    const std::lock_guard lock(mutex_);
    if (!view_) return;
    view_.reset();
    update_.reset();
    downloadStop_.request_stop();
    changed_.notify_one();
}

std::optional<NoaaViewUpdate> NoaaViewLoader::take() {
    const std::lock_guard lock(mutex_);
    return std::exchange(update_, std::nullopt);
}

void NoaaViewLoader::run(std::stop_token stop) {
    std::uint64_t lastJob{};
    std::unique_lock lock(mutex_);
    for (;;) {
        if (!changed_.wait(lock, stop, [&] { return view_ && view_->id != lastJob; })) {
            return;
        }

        const Request next = *view_;
        if (changed_.wait_until(lock, stop, next.due, [&] { return !view_ || view_->id != next.id; })) {
            continue;
        }
        if (stop.stop_requested()) {
            return;
        }

        lastJob = next.id;
        downloadStop_ = std::stop_source{};
        const std::stop_callback stopDownload(stop, [source = downloadStop_]() mutable {
            source.request_stop();
        });
        const auto token = downloadStop_.get_token();
        lock.unlock();

        NoaaViewUpdate result;
        try {
            result.raster = loadNoaaRaster(next.bounds, next.width, next.height,
                                           cache_, offline_, refresh_, token);
        } catch (const std::exception& failure) {
            result.error = failure.what();
        }

        lock.lock();
        if (!token.stop_requested() && view_ && view_->id == next.id) {
            view_->failed = !result.raster;
            update_ = std::move(result);
            SDL_Event event{};
            event.type = wakeEvent_;
            SDL_PushEvent(&event);
        }
    }
}

} // namespace chart
