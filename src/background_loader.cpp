#include "background_loader.hpp"

#include "noaa.hpp"

#include <SDL.h>

#include <iostream>
#include <stdexcept>
#include <syncstream>
#include <unordered_map>
#include <unordered_set>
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

void warmNearby(ChartLoader& loader, const ChartSources& sources, const std::vector<std::string>& cells,
                std::unordered_set<std::string>& warmed, std::stop_token stop) {
    if (cells.empty() || stop.stop_requested()) return;

    NoaaDownloads downloads(sources, cells, stop);
    bool reportedFailure = false;
    for (std::size_t i = 0; i < cells.size(); ++i) {
        try {
            if (!downloads.wait(i)) break;
            if (loader.warmNoaa(sources, cells[i], stop)) warmed.insert(cells[i]);
        } catch (const std::exception& failure) {
            if (!stop.stop_requested() && !reportedFailure) {
                std::osyncstream(std::cerr) << "ENC preparation: " << failure.what() << '\n';
                reportedFailure = true;
            }
        }
    }
}

} // namespace

BackgroundLoader::BackgroundLoader(ChartSources sources, bool followViewport, bool pinStartupCells)
    : wakeEvent_(registerWakeEvent()),
      followViewport_(followViewport),
      pinStartupCells_(pinStartupCells),
      worker_([this, sources = std::move(sources)](std::stop_token stop) mutable {
          load(std::move(sources), stop);
      }) {}

void BackgroundLoader::requestViewport(NoaaViewport viewport) {
    if (!followViewport_) return;
    const std::lock_guard lock(mutex_);
    if (viewport_ && viewport_->viewport == viewport) return;
    constexpr auto settle = std::chrono::milliseconds(220);
    viewport_ = {viewport, std::chrono::steady_clock::now() + settle};
    viewportPending_ = true;
    busy_ = true;
    viewportStop_.request_stop();
    changed_.notify_one();
}

bool BackgroundLoader::busy() const {
    const std::lock_guard lock(mutex_);
    return busy_;
}

void BackgroundLoader::wake() {
    SDL_Event event{};
    event.type = wakeEvent_;
    SDL_PushEvent(&event);
}

std::optional<LoadUpdate> BackgroundLoader::take() {
    const std::lock_guard lock(mutex_);
    return std::exchange(updates_, std::nullopt);
}

void BackgroundLoader::load(ChartSources sources, std::stop_token stop) {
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

    ChartLoader loader;
    std::unordered_set<std::string> loaded;
    std::unordered_set<std::string> startupCells;
    if (pinStartupCells_) {
        for (const auto& cell : sources.noaaCells) {
            try {
                startupCells.insert(normalizeNoaaCell(cell));
            } catch (const std::exception&) {
                // The initial batch reports invalid cell IDs alongside other source errors.
            }
        }
    }
    const auto loadBatch = [&](std::stop_token token) {
        loader.stream(sources,
            [&](Chart chart) {
                loaded.insert(chart.name);
                publish([&](LoadUpdate& update) { update.charts.push_back(std::move(chart)); });
            },
            [&](LoadProgress progress) {
                publish([&](LoadUpdate& update) {
                    update.progress.emplace(std::move(progress));
                    update.finished = false;
                });
            }, token);
    };
    const auto finish = [&](std::string error, const std::vector<std::string>& retired = {}) {
        publish([&](LoadUpdate& update) {
            for (const auto& cell : retired) {
                std::erase_if(update.charts, [&](const auto& chart) { return chart.name == cell; });
                update.retiredCells.push_back(cell);
            }
            update.error = std::move(error);
            update.finished = true;
        });
    };

    std::string initialError;
    try {
        loadBatch(stop);
    } catch (const std::exception& failure) {
        initialError = failure.what();
    }
    if (stop.stop_requested()) return;
    {
        const std::lock_guard lock(mutex_);
        busy_ = viewportPending_;
    }
    finish(std::move(initialError));
    if (!followViewport_) return;

    bool refreshCatalog = sources.refresh && !sources.area;
    sources.area.reset();
    sources.localInputs.clear();
    sources.refresh = false;
    using Clock = std::chrono::steady_clock;
    std::unordered_map<std::string, Clock::time_point> retryAfter;
    std::unordered_set<std::string> previousViewport;
    std::unordered_set<std::string> warmed;
    std::unique_lock lock(mutex_);
    while (changed_.wait(lock, stop, [&] { return viewportPending_; })) {
        const auto view = *viewport_;
        if (changed_.wait_until(lock, stop, view.due, [&] { return *viewport_ != view; })) continue;
        if (stop.stop_requested()) return;
        viewportPending_ = false;
        viewportStop_ = std::stop_source{};
        const std::stop_callback cancel(stop, [source = viewportStop_]() mutable { source.request_stop(); });
        const auto token = viewportStop_.get_token();
        lock.unlock();

        std::string error;
        std::optional<std::unordered_set<std::string>> selected;
        std::vector<std::string> nearby;
        sources.noaaCells.clear();
        try {
            auto cells = noaaCellsForViewportAndNearby(view.viewport, sources.cacheDirectory, refreshCatalog,
                                                       sources.offline, token, sources.prefetchNm);
            sources.noaaCells = std::move(cells.visible);
            nearby = std::move(cells.nearby);
            refreshCatalog = false;
            selected.emplace(sources.noaaCells.begin(), sources.noaaCells.end());
            const auto now = Clock::now();
            std::erase_if(retryAfter, [&](const auto& entry) { return entry.second <= now; });
            std::erase_if(sources.noaaCells, [&](const std::string& cell) {
                return loaded.contains(cell) || retryAfter.contains(cell);
            });
            if (!sources.noaaCells.empty()) loadBatch(token);
        } catch (const std::exception& failure) {
            error = failure.what();
        }
        if (!token.stop_requested()) {
            // Defer repeat failures while the user is moving around the same area.
            const auto retry = Clock::now() + std::chrono::seconds(5);
            for (const auto& cell : sources.noaaCells) {
                if (!loaded.contains(cell)) retryAfter.insert_or_assign(cell, retry);
            }
            std::vector<std::string> retired;
            if (selected) {
                // Keep the last viewport warm while bounding the number of resident
                // charts. Returning to older areas reuses their prepared disk meshes.
                std::erase_if(loaded, [&](const auto& cell) {
                    if (startupCells.contains(cell) || selected->contains(cell) || previousViewport.contains(cell)) {
                        return false;
                    }
                    retired.push_back(cell);
                    return true;
                });
                previousViewport = std::move(*selected);
            }
            finish(std::move(error), retired);
            std::erase_if(nearby, [&](const auto& cell) { return loaded.contains(cell) || warmed.contains(cell); });
            try {
                warmNearby(loader, sources, nearby, warmed, token);
            } catch (const std::exception& failure) {
                if (!token.stop_requested()) std::osyncstream(std::cerr) << "ENC prefetch: " << failure.what() << '\n';
            }
        }
        lock.lock();
        if (!viewportPending_) {
            busy_ = false;
            wake();
        }
    }
}

} // namespace chart
