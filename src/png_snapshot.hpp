#pragma once

#include <filesystem>

namespace chart {

struct Raster;

void writePngSnapshot(const std::filesystem::path& destination, const Raster& raster);

} // namespace chart
