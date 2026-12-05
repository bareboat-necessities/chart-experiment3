#pragma once

#include "chart.hpp"

#include <filesystem>
#include <optional>

namespace chart {

Chart readCache(const std::filesystem::path& path);
void writeCache(const std::filesystem::path& path, const Chart& chart);

struct NoaaSession {
    View view;
    std::vector<std::string> cells;
};

inline constexpr std::size_t maxNoaaSessionCells = 64;
std::optional<NoaaSession> readNoaaSession(const std::filesystem::path& cacheDirectory);
void writeNoaaSession(const std::filesystem::path& cacheDirectory, const NoaaSession& session);

} // namespace chart
