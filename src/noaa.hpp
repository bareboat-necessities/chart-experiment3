#pragma once

#include <cstdint>
#include <filesystem>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace chart {

std::string normalizeNoaaCell(std::string_view cell);
std::filesystem::path downloadNoaaCell(std::string_view cell, const std::filesystem::path& dir, bool refresh,
                                       std::stop_token stop = {});
void downloadNoaaCatalogXml(const std::filesystem::path& destination, std::stop_token stop);
void downloadPortrayalBundle(std::string_view url, const std::filesystem::path& destination, std::stop_token stop);
void downloadReliefRaster(std::string_view url, const std::filesystem::path& destination, std::stop_token stop);
inline constexpr std::uint64_t maxNoaaDisplayImageBytes = 40ULL << 20;
void downloadNoaaDisplayImage(std::string_view query, const std::filesystem::path& destination,
                              std::stop_token stop);

// Extract into a new or empty private directory. Numbered updates stay beside
// their base cells so GDAL can apply them when opening a returned .000 file.
std::vector<std::filesystem::path> extractEncArchive(const std::filesystem::path& zip,
                                                     const std::filesystem::path& dir,
                                                     std::stop_token stop = {},
                                                     std::uint64_t expandedLimit = 3ULL << 30);

} // namespace chart
