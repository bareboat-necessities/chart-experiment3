#pragma once

#include "chart.hpp"

#include <filesystem>

namespace chart {

// Read the S-57 base cell and the numbered updates beside it.
Chart compileEnc(const std::filesystem::path& baseCell);

} // namespace chart
