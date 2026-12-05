#pragma once

#include "chart.hpp"

#include <filesystem>

namespace chart {

Chart readCache(const std::filesystem::path& path);
void writeCache(const std::filesystem::path& path, const Chart& chart);

} // namespace chart
