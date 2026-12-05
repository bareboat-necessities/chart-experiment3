#include "background_loader.hpp"

#include <SDL.h>

#include <stdexcept>
#include <utility>

namespace chart {
namespace {

std::uint32_t registerWakeEvent() {
    const auto type = SDL_RegisterEvents(1);
    if (type == static_cast<Uint32>(-1)) {
        throw std::runtime_error("Could not register chart loader events");
    }
    return type;
}

} // namespace

BackgroundLoader::BackgroundLoader(ChartSources sources)
    : wakeEvent_(registerWakeEvent()),
      worker_([this, sources = std::move(sources)](std::stop_token stop) { load(sources, stop); }) {}

void BackgroundLoader::wake() {
    SDL_Event event{};
    event.type = wakeEvent_;
    SDL_PushEvent(&event);
}

std::optional<LoadUpdate> BackgroundLoader::take() {
    const std::lock_guard lock(mutex_);
    return std::exchange(updates_, std::nullopt);
}

void BackgroundLoader::load(const ChartSources& sources, std::stop_token stop) {
    auto publish = [&]<class Update>(Update update) {
        bool notify{};
        {
            const std::lock_guard lock(mutex_);
            notify = !updates_;
            if (notify) {
                updates_.emplace();
            }
            update(*updates_);
        }
        if (notify) {
            wake();
        }
    };

    std::string error;
    try {
        streamCharts(sources,
            [&](Chart chart) {
                publish([&](LoadUpdate& update) { update.charts.push_back(std::move(chart)); });
            },
            [&](LoadProgress progress) {
                publish([&](LoadUpdate& update) { update.progress.emplace(std::move(progress)); });
            },
            stop);
    } catch (const std::exception& failure) {
        error = failure.what();
    }

    if (!stop.stop_requested()) {
        publish([&](LoadUpdate& update) {
            update.error = std::move(error);
            update.finished = true;
        });
    }
}

} // namespace chart
