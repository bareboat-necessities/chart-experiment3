#include "preparation_pool.hpp"

#include <sched.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <future>
#include <iostream>
#include <limits>
#include <memory>
#include <stdexcept>
#include <thread>
#include <vector>

namespace {

using namespace std::chrono_literals;
using chart::PreparationPool;
using chart::PreparationPriority;

void expect(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

void testWorkerCap() {
    cpu_set_t available;
    CPU_ZERO(&available);
    const unsigned cpus = sched_getaffinity(0, sizeof(available), &available) == 0
        ? static_cast<unsigned>(CPU_COUNT(&available)) : std::thread::hardware_concurrency();
    const unsigned expected = cpus > 1 ? cpus - 1 : 1;
    expect(chart::preparationWorkerCount() == expected, "Preparation should leave one available CPU free");
    const PreparationPool overspecified(std::numeric_limits<unsigned>::max());
    expect(overspecified.size() == expected, "Requested preparation workers should be capped by affinity");
}

void testOverlap() {
    const unsigned workers = std::min(3U, chart::preparationWorkerCount());
    if (workers == 1) return;

    std::atomic<unsigned> active{};
    PreparationPool pool(workers);
    std::promise<void> release;
    const auto gate = release.get_future().share();
    const auto started = std::make_shared<std::promise<void>>();
    const auto ready = started->get_future();
    std::vector<std::future<void>> work;
    for (unsigned i = 0; i < workers; ++i) {
        work.push_back(pool.submit(PreparationPriority::visibleChart, [&, workers, gate, started] {
            if (++active == workers) started->set_value();
            gate.wait();
            --active;
        }));
    }
    const bool overlapped = ready.wait_for(10s) == std::future_status::ready;
    release.set_value();
    for (auto& job : work) job.get();
    expect(overlapped, "Independent preparations should overlap up to the worker budget");
}

void testPriority() {
    std::vector<int> order;
    PreparationPool pool(1);
    std::promise<void> release;
    const auto gate = release.get_future().share();
    const auto started = std::make_shared<std::promise<void>>();
    const auto ready = started->get_future();
    auto blocker = pool.submit(PreparationPriority::visibleChart, [gate, started] {
        started->set_value();
        gate.wait();
    });
    expect(ready.wait_for(10s) == std::future_status::ready, "Preparation worker should start promptly");

    std::vector<std::future<void>> tasks;
    const auto enqueue = [&](PreparationPriority priority, int position) {
        tasks.push_back(pool.submit(priority, [&, position] { order.push_back(position); }));
    };
    enqueue(PreparationPriority::nearbyChart, 5);
    enqueue(PreparationPriority::visibleRelief, 3);
    enqueue(PreparationPriority::visibleChart, 1);
    enqueue(PreparationPriority::visibleRelief, 4);
    enqueue(PreparationPriority::nearbyChart, 6);
    enqueue(PreparationPriority::visibleChart, 2);
    release.set_value();
    blocker.get();
    for (auto& task : tasks) task.get();
    expect(order == std::vector{1, 2, 3, 4, 5, 6},
           "Preparation should run visible charts first and preserve FIFO within each priority");
}

} // namespace

int main() {
    try {
        testWorkerCap();
        testOverlap();
        testPriority();
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
