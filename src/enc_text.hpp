#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

class OGRFeature;

namespace chart {

enum class EncLabelKind { feature, light, fogSignal };

struct EncLabel {
    std::string text;
    int priority{};
    double scaleFactor{};
    bool besideMark{};
    EncLabelKind kind{EncLabelKind::feature};
};

struct TextRun {
    int x{};
    int y{};
    int length{};
    std::uint8_t alpha{};
};

std::optional<EncLabel> encLabel(std::string_view layer, const OGRFeature& feature);
bool reliefGeographicClass(std::string_view layer);
std::vector<TextRun> rasterizeEncLabel(std::string_view text);

} // namespace chart
