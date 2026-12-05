#pragma once

#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace chart {

std::string normalizeNoaaCell(std::string_view cell);
std::filesystem::path downloadNoaaCell(std::string_view cell, const std::filesystem::path& dir, bool refresh);

// Extract into a new or empty private directory. Numbered updates stay beside
// their base cells so GDAL can apply them when opening a returned .000 file.
std::vector<std::filesystem::path> extractEncArchive(const std::filesystem::path& zip,
                                                     const std::filesystem::path& dir);

} // namespace chart
