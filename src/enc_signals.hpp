#pragma once

#include <string>

class OGRFeature;

namespace chart {

// Chart labels for S-57 LIGHTS and FOGSIG objects. Empty means there are
// no usable signal attributes; neither function infers an unencoded rhythm.
[[nodiscard]] std::string encLightCode(const OGRFeature& feature);
[[nodiscard]] std::string encFogSignalCode(const OGRFeature& feature);

} // namespace chart
