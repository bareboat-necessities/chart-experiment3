#include "preparation_pool.hpp"
#include "gdal_registration.hpp"

#include <sched.h>

#include <algorithm>
#include <stdexcept>

namespace chart {

unsigned preparationWorkerCount() noexcept {
    cpu_set_t affinity;
    CPU_ZERO(&affinity);
    const auto available = sched_getaffinity(0, sizeof(affinity), &affinity) == 0
        ? static_cast<unsigned>(CPU_COUNT(&affinity)) : std::thread::hardware_concurrency();
    return available > 1 ? available - 1 : 1;
}

PreparationPool::PreparationPool(unsigned jobs) {
    registerGdalDrivers();
    jobs = std::clamp(jobs, 1U, preparationWorkerCount());
    workers_.reserve(jobs);
    for (unsigned i = 0; i < jobs; ++i) {
        workers_.emplace_back([this](std::stop_token stop) { run(stop); });
    }
}

PreparationPool::~PreparationPool() {
    {
        const std::lock_guard lock(mutex_);
        closing_ = true;
    }
    ready_.notify_all();
}

void PreparationPool::post(PreparationPriority priority, std::function<void()> job) {
    {
        const std::lock_guard lock(mutex_);
        if (closing_) throw std::runtime_error("Preparation pool is closing");
        queues_[static_cast<std::size_t>(priority)].push_back(std::move(job));
    }
    ready_.notify_one();
}

void PreparationPool::run(std::stop_token stop) {
    const auto nextQueue = [this] {
        return std::ranges::find_if(queues_, [](const auto& queue) { return !queue.empty(); });
    };
    std::unique_lock lock(mutex_);
    while (ready_.wait(lock, stop, [&] { return closing_ || nextQueue() != queues_.end(); })) {
        const auto queue = nextQueue();
        if (queue == queues_.end()) return;
        auto job = std::move(queue->front());
        queue->pop_front();
        lock.unlock();
        job();
        job = {};
        lock.lock();
    }
}

} // namespace chart
