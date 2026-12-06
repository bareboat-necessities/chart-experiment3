#pragma once

#include <array>
#include <condition_variable>
#include <deque>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <stop_token>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

namespace chart {

[[nodiscard]] unsigned preparationWorkerCount() noexcept;

enum class PreparationPriority { visibleChart, visibleRelief, nearbyChart };

// Shared CPU budget for chart and relief preparation. Download workers are
// independent. Jobs should check their viewport cancellation before working.
class PreparationPool {
public:
    explicit PreparationPool(unsigned jobs = preparationWorkerCount());
    ~PreparationPool();

    PreparationPool(const PreparationPool&) = delete;
    PreparationPool& operator=(const PreparationPool&) = delete;

    [[nodiscard]] unsigned size() const noexcept { return static_cast<unsigned>(workers_.size()); }

    // Completion callbacks passed here own error reporting. A submitted
    // callable instead reports its result or exception through the future.
    void post(PreparationPriority priority, std::function<void()> job);

    template<class Work>
    auto submit(PreparationPriority priority, Work&& work) -> std::future<std::invoke_result_t<Work>> {
        auto job = std::make_shared<std::packaged_task<std::invoke_result_t<Work>()>>(std::forward<Work>(work));
        auto result = job->get_future();
        post(priority, [job] { (*job)(); });
        return result;
    }

private:
    void run(std::stop_token stop);

    std::mutex mutex_;
    std::condition_variable_any ready_;
    std::array<std::deque<std::function<void()>>, 3> queues_;
    bool closing_{};
    std::vector<std::jthread> workers_;
};

} // namespace chart
