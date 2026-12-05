#pragma once

#include <palette.hpp>
#include <portrayal_settings.hpp>

#include <optional>

namespace chart {

struct NativePortrayalOptions {
    ChartPalette palette{ChartPalette::day};
    std::optional<double> safety_depth;
    std::optional<double> safety_contour;
    std::optional<double> shallow_contour;
    std::optional<double> deep_contour;
    std::optional<bool> two_shades;
    std::optional<bool> shallow_pattern;
    std::optional<bool> show_contour_labels;
    std::optional<bool> simplified_symbols;
    std::optional<bool> plain_boundaries;
    std::optional<bool> data_quality;
    std::optional<bool> shallow_water_dangers;
    std::optional<PortrayalDateRange> date_range;
    unsigned labelScale{100};
    bool showSoundings{true};
};

} // namespace chart
