#pragma once

#include "chart.hpp"

#include <filesystem>
#include <stop_token>

namespace chart {

// Read the S-57 base cell and the numbered updates beside it.
Chart compileEnc(const std::filesystem::path& baseCell, std::stop_token stop = {});

} // namespace chart
