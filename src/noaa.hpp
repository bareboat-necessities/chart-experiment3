#pragma once

#include <cstdint>
#include <filesystem>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace chart {

std::string normalizeNoaaCell(std::string_view cell);
// Download a cell's ZIP into dir. An interrupted transfer resumes from
// <cell>.zip.part on the next call. A refresh with the current cached archive
// asks NOAA for it only if it changed, and returns current when it did not.
// Callers hold the cell's cache lock for dir.
std::filesystem::path downloadNoaaCell(std::string_view cell, const std::filesystem::path& dir, bool refresh,
                                       std::stop_token stop = {}, const std::filesystem::path& current = {});
// Move a refreshed archive and its HTTP validators over the cached copy.
void commitNoaaCell(const std::filesystem::path& staged, const std::filesystem::path& saved);
// Remove a staged archive that was not committed, with its HTTP validators.
void discardNoaaCell(const std::filesystem::path& staged) noexcept;
// Returns false, leaving destination untouched, if NOAA reports that the
// catalog has not changed since the copy whose validators sit beside current.
bool downloadNoaaCatalogXml(const std::filesystem::path& destination, std::stop_token stop,
                            const std::filesystem::path& current = {});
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
