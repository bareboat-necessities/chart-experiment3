#pragma once

#include "relief_mesh.hpp"

#include <optional>
#include <string_view>

namespace chart {

struct EncReliefData {
    std::vector<ReliefRaster> rasters;
    std::vector<ReliefControl> controls;
    std::vector<ReliefContourSegment> shorelines;
    // Polygonal M_COVR coverage with no-data polygons subtracted, in the
    // same local copy of Web Mercator as the charted observations.
    std::vector<unsigned char> coverageWkb;
    // LNDARE polygons define the land footprint, independently of elevation.
    std::vector<unsigned char> landWkb;
    // DEPARE and DRGARE polygons define charted water, including drying areas.
    std::vector<unsigned char> waterWkb;
    // Names this prepared snapshot of the cell, so relief meshes built from
    // it can be cached. Empty when the data has no stable source.
    std::string cacheKey{};
};

// The charted terrain rasters supply interpolated detail. Observations and
// contour segments also remain available at their original chart positions.
std::optional<EncReliefData> prepareEncRelief(const std::filesystem::path& cacheDirectory,
                                              std::string_view cell, const EncSource& source,
                                              std::stop_token stop = {});
std::optional<EncReliefData> prepareEncRelief(const std::filesystem::path& cacheDirectory,
                                              std::string_view cell, std::stop_token stop = {});

} // namespace chart
