#include "background_loader.hpp"

#include "noaa.hpp"

#include <SDL.h>

#include <algorithm>
#include <cmath>
#include <unistd.h>
#include <iostream>
#include <stdexcept>
#include <syncstream>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace chart {
namespace {

using Clock = std::chrono::steady_clock;

// A view must stay still this long before its cells are selected, so
// continuous panning does not start and cancel work every frame.
constexpr auto selectionSettle = std::chrono::milliseconds(80);
// Downloads start only after a longer pause; cells already on disk load at once.
constexpr auto networkSettle = std::chrono::milliseconds(220);

// Prepared charts stay resident beyond the current and previous view until
// this budget is reached, so returning to a recent area costs no I/O.
std::size_t residentChartBudget() {
    const long pages = ::sysconf(_SC_PHYS_PAGES);
    const long pageSize = ::sysconf(_SC_PAGESIZE);
    constexpr std::size_t mebibyte = 1024 * 1024;
    if (pages <= 0 || pageSize <= 0) return 256 * mebibyte;
    const auto physical = static_cast<std::size_t>(pages) * static_cast<std::size_t>(pageSize);
    return std::clamp(physical / 8, 64 * mebibyte, 1024 * mebibyte);
}

std::size_t chartBytes(const Chart& chart) {
    std::size_t bytes = sizeof(Chart);
    for (const auto& tile : chart.tiles) {
        bytes += sizeof(Tile) + tile.vertices.size() * sizeof(Vertex) + tile.reliefRanges.size() * sizeof(ReliefRange);
    }
    return bytes;
}

std::uint32_t registerWakeEvent() {
    const auto type = SDL_RegisterEvents(1);
    if (type == static_cast<Uint32>(-1)) {
        throw std::runtime_error("Could not register chart loader events");
    }
    return type;
}

} // namespace

BackgroundLoader::BackgroundLoader(PreparationPool& preparation, ChartSources sources, bool followViewport,
                                   bool pinStartupCells)
    : wakeEvent_(registerWakeEvent()),
      followViewport_(followViewport),
      pinStartupCells_(pinStartupCells),
      worker_([this, &preparation, sources = std::move(sources)](std::stop_token stop) mutable {
          load(preparation, std::move(sources), stop);
      }) {}

void BackgroundLoader::requestViewport(NoaaViewport viewport) {
    if (!followViewport_) return;
    const std::lock_guard lock(mutex_);
    if (viewport_ && viewport_->viewport == viewport) return;
    // Work for the previous view continues until this one settles. Then only
    // cells it no longer shows are cancelled.
    viewport_ = {viewport, Clock::now()};
    viewportPending_ = true;
    busy_ = true;
    changed_.notify_all();
}

void BackgroundLoader::watch(std::stop_token done, const ChartSources& sources, CellCancellation* cells) {
    std::unique_lock lock(mutex_);
    std::optional<ViewRequest> examined;
    while (changed_.wait(lock, done, [&] { return viewportPending_ && viewport_ != examined; })) {
        const auto next = *viewport_;
        if (changed_.wait_until(lock, done, next.requested + selectionSettle, [&] { return *viewport_ != next; })) {
            continue;
        }
        if (done.stop_requested()) return;
        examined = next;
        if (!cells) {
            // Prefetch yields to the new view.
            viewportStop_.request_stop();
            return;
        }
        lock.unlock();
        try {
            cells->keepOnly(noaaCellsForViewportAndNearby(next.viewport, sources.cacheDirectory, false,
                                                          sources.offline, done, 0).visible);
        } catch (const std::exception&) {
            // The main loop reports selection errors when it handles this view.
        }
        lock.lock();
    }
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

void BackgroundLoader::load(PreparationPool& preparation, ChartSources sources, std::stop_token stop) {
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

    ChartLoader loader(preparation);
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
    std::unordered_map<std::string, std::size_t> residentBytes;
    std::unordered_map<std::string, std::uint64_t> lastShown;
    std::uint64_t viewSequence = 0;
    const auto loadBatch = [&](std::stop_token token, CellCancellation* cells = nullptr) {
        loader.stream(sources,
            [&](Chart chart) {
                loaded.insert(chart.name);
                residentBytes.insert_or_assign(chart.name, chartBytes(chart));
                lastShown.insert_or_assign(chart.name, viewSequence);
                publish([&](LoadUpdate& update) { update.charts.push_back(std::move(chart)); });
            },
            [&](LoadProgress progress) {
                publish([&](LoadUpdate& update) {
                    update.progress.emplace(std::move(progress));
                    update.finished = false;
                });
            }, token, cells);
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
    const auto budget = residentChartBudget();
    std::unordered_map<std::string, Clock::time_point> retryAfter;
    std::unordered_set<std::string> previousViewport;
    std::unordered_set<std::string> warmed;
    std::optional<NoaaViewport> previousView;
    NoaaMotion motion;
    std::unique_lock lock(mutex_);
    while (changed_.wait(lock, stop, [&] { return viewportPending_; })) {
        const auto view = *viewport_;
        if (changed_.wait_until(lock, stop, view.requested + selectionSettle, [&] { return *viewport_ != view; })) {
            continue;
        }
        if (stop.stop_requested()) return;
        lock.unlock();

        // Track the direction of travel and zoom to rank prefetch candidates.
        if (previousView && previousView->center && view.viewport.center) {
            const auto [longitude, latitude] = *view.viewport.center;
            const double east = std::remainder(longitude - previousView->center->first, 360.0) *
                                std::cos(latitude * 0.017453292519943295);
            const double north = latitude - previousView->center->second;
            const double span = view.viewport.area.north - view.viewport.area.south;
            const double previousSpan = previousView->area.north - previousView->area.south;
            if (std::hypot(east, north) > 4 * span) {
                motion = {}; // A jump, not a pan.
            } else {
                motion.east = 0.6 * east + 0.4 * motion.east;
                motion.north = 0.6 * north + 0.4 * motion.north;
            }
            motion.zoom = span < previousSpan * 0.9 ? 1 : span > previousSpan * 1.1 ? -1 : 0;
        }

        std::string error;
        std::optional<std::unordered_set<std::string>> selected;
        std::vector<std::string> nearby;
        sources.noaaCells.clear();
        try {
            auto cells = noaaCellsForViewportAndNearby(view.viewport, sources.cacheDirectory, refreshCatalog,
                                                       sources.offline, stop, sources.prefetchNm, motion);
            sources.noaaCells = std::move(cells.visible);
            nearby = std::move(cells.nearby);
            refreshCatalog = false;
            selected.emplace(sources.noaaCells.begin(), sources.noaaCells.end());
            const auto now = Clock::now();
            std::erase_if(retryAfter, [&](const auto& entry) { return entry.second <= now; });
            std::erase_if(sources.noaaCells, [&](const std::string& cell) {
                return loaded.contains(cell) || retryAfter.contains(cell);
            });
        } catch (const std::exception& failure) {
            if (stop.stop_requested()) return;
            error = failure.what();
        }
        const bool needsNetwork = !sources.offline && std::ranges::any_of(sources.noaaCells, [&](const auto& cell) {
            std::error_code ignored;
            return !std::filesystem::is_regular_file(sources.cacheDirectory / "noaa" / (cell + ".zip"), ignored);
        });

        lock.lock();
        // A request that arrived during selection replaces this one.
        if (*viewport_ != view) continue;
        if (needsNetwork && changed_.wait_until(lock, stop, view.requested + networkSettle,
                                                [&] { return *viewport_ != view; })) {
            continue;
        }
        if (stop.stop_requested()) return;
        viewportPending_ = false;
        viewportStop_ = std::stop_source{};
        const std::stop_callback cancel(stop, [source = viewportStop_]() mutable { source.request_stop(); });
        const auto token = viewportStop_.get_token();
        lock.unlock();
        previousView = view.viewport;
        ++viewSequence;
        if (selected) {
            for (const auto& cell : *selected) lastShown.insert_or_assign(cell, viewSequence);
        }

        CellCancellation cancelled(sources.noaaCells);
        if (error.empty() && !sources.noaaCells.empty()) {
            const std::jthread monitor([&](std::stop_token done) { watch(done, sources, &cancelled); });
            try {
                loadBatch(token, &cancelled);
            } catch (const std::exception& failure) {
                error = failure.what();
            }
        }
        if (!token.stop_requested()) {
            // Defer repeat failures while the user is moving around the same area.
            const auto retry = Clock::now() + std::chrono::seconds(5);
            for (const auto& cell : sources.noaaCells) {
                if (!loaded.contains(cell) && !cancelled.cancelled(cell)) retryAfter.insert_or_assign(cell, retry);
            }
            std::vector<std::string> retired;
            if (selected) {
                // Keep the current and previous views resident, then the most
                // recently shown charts up to the memory budget.
                std::size_t total = 0;
                std::vector<std::string> candidates;
                for (const auto& cell : loaded) {
                    total += residentBytes[cell];
                    if (!startupCells.contains(cell) && !selected->contains(cell) && !previousViewport.contains(cell)) {
                        candidates.push_back(cell);
                    }
                }
                std::ranges::sort(candidates, {}, [&](const std::string& cell) { return lastShown[cell]; });
                for (const auto& cell : candidates) {
                    if (total <= budget) break;
                    total -= residentBytes[cell];
                    loaded.erase(cell);
                    residentBytes.erase(cell);
                    retired.push_back(cell);
                }
                previousViewport = std::move(*selected);
            }
            finish(std::move(error), retired);
            std::erase_if(nearby, [&](const auto& cell) { return loaded.contains(cell) || warmed.contains(cell); });
            if (!nearby.empty()) {
                const std::jthread monitor([&](std::stop_token done) { watch(done, sources, nullptr); });
                try {
                    loader.warmNoaa(sources, nearby, [&](const std::string& cell) { warmed.insert(cell); }, token);
                } catch (const std::exception& failure) {
                    if (!token.stop_requested()) {
                        std::osyncstream(std::cerr) << "ENC prefetch: " << failure.what() << '\n';
                    }
                }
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
