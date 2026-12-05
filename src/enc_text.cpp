#include "enc_text.hpp"

#include <cairo.h>
#include <cpl_string.h>
#include <ogr_feature.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <memory>
#include <utility>

namespace chart {
namespace {

std::string textField(const OGRFeature& feature, const char* name) {
    const int index = feature.GetFieldIndex(name);
    if (index < 0 || !feature.IsFieldSetAndNotNull(index)) {
        return {};
    }
    const char* value = feature.GetFieldAsString(index);
    if (!value || !CPLIsUTF8(value, -1)) {
        return {};
    }

    std::string text(value);
    for (char& character : text) {
        if (static_cast<unsigned char>(character) < ' ') {
            character = ' ';
        }
    }
    const auto start = text.find_first_not_of(' ');
    const auto end = text.find_last_not_of(' ');
    if (start == std::string::npos) {
        return {};
    }
    text = text.substr(start, end - start + 1);
    constexpr std::size_t maxBytes = 120;
    if (text.size() > maxBytes) {
        std::size_t length = maxBytes;
        while ((static_cast<unsigned char>(text[length]) & 0xC0U) == 0x80U) {
            --length;
        }
        text.resize(length);
    }
    return text;
}

std::optional<double> numberField(const OGRFeature& feature, const char* name) {
    const int index = feature.GetFieldIndex(name);
    if (index < 0 || !feature.IsFieldSetAndNotNull(index)) {
        return std::nullopt;
    }
    const auto value = feature.GetFieldAsDouble(index);
    return std::isfinite(value) ? std::optional{value} : std::nullopt;
}

std::string decimal(double value) {
    std::array<char, 32> storage{};
    const auto [end, error] = std::to_chars(storage.data(), storage.data() + storage.size(),
                                            value, std::chars_format::fixed, 1);
    if (error != std::errc{}) {
        return {};
    }
    std::string text(storage.data(), end);
    if (text.ends_with(".0")) {
        text.resize(text.size() - 2);
    }
    return text;
}

template<std::size_t Size>
std::string abbreviations(const OGRFeature& feature, const char* field,
                          const std::array<std::string_view, Size>& names, std::string_view join) {
    const int index = feature.GetFieldIndex(field);
    if (index < 0 || !feature.IsFieldSetAndNotNull(index)) {
        return {};
    }
    std::string result;
    for (const char* const* values = feature.GetFieldAsStringList(index); values && *values; ++values) {
        const std::string_view value(*values);
        unsigned code{};
        const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), code);
        if (error != std::errc{} || end != value.data() + value.size() || code >= Size ||
            names[code].empty()) {
            continue;
        }
        if (!result.empty()) {
            result += join;
        }
        result += names[code];
    }
    return result;
}

std::string lightDescription(const OGRFeature& feature) {
    constexpr std::array<std::string_view, 13> characteristics{
        "", "F", "Fl", "LFl", "Q", "VQ", "UQ", "Iso", "Oc", "IQ", "IVQ", "IUQ", "Mo"
    };
    constexpr std::array<std::string_view, 14> colours{
        "", "W", "", "R", "G", "Bu", "Y", "", "", "Am", "Vi", "Or", "", ""
    };
    const auto code = numberField(feature, "LITCHR").value_or(0);
    if (code < 1 || code >= characteristics.size()) {
        return {};
    }
    std::string description(characteristics[static_cast<std::size_t>(code)]);
    const auto group = textField(feature, "SIGGRP");
    if (group.size() > 2 && group.size() <= 16 && group != "(1)" && group != "(0)" && group != "(?)") {
        description += group;
    }
    const auto colour = abbreviations(feature, "COLOUR", colours, "");
    if (!colour.empty()) {
        description += "." + colour;
    }
    if (const auto period = numberField(feature, "SIGPER"); period && *period > 0 && *period < 1000) {
        description += " " + decimal(*period) + "s";
    }
    return description;
}

} // namespace

std::optional<EncLabel> encLabel(std::string_view layer, const OGRFeature& feature) {
    if (layer == "LIGHTS") {
        auto text = lightDescription(feature);
        if (!text.empty()) {
            return EncLabel{std::move(text), 1, 1.25, true};
        }
    }
    if (layer == "SBDARE") {
        constexpr std::array<std::string_view, 19> surfaces{
            "", "M", "Cy", "Si", "S", "St", "G", "P", "Cb", "R", "", "L", "", "", "Co", "", "", "Sh", "Bo"
        };
        auto text = abbreviations(feature, "NATSUR", surfaces, ".");
        if (!text.empty()) {
            return EncLabel{std::move(text), 4, 1.3, false};
        }
    }

    constexpr std::array areas{"SEAARE", "FAIRWY", "ACHARE", "LNDRGN", "LNDARE", "DOCARE", "RESARE",
                               "HRBARE", "RIVERS", "CANALS", "LAKARE", "SPLARE", "TSSRON", "DWRTPT"};
    constexpr std::array marks{"BERTHS", "MORFAC", "BCNSPP", "LNDMRK", "OFSPLF", "RTPBCN", "FOGSIG",
                               "BRIDGE", "LIGHTS", "DEPARE", "DRGARE", "WRECKS", "OBSTRN"};
    const bool aid = layer.starts_with("BOY") || layer.starts_with("BCN");
    const bool area = std::ranges::find(areas, layer) != areas.end();
    if (!area && !aid && std::ranges::find(marks, layer) == marks.end()) {
        return std::nullopt;
    }

    auto name = textField(feature, "NOBJNM");
    if (name.empty()) {
        name = textField(feature, "OBJNAM");
    }
    if (layer == "BRIDGE") {
        auto clearance = numberField(feature, "VERCLR");
        if (!clearance) {
            clearance = numberField(feature, "VERCCL");
        }
        if (clearance && *clearance > 0 && *clearance < 1000) {
            if (!name.empty()) {
                name += '\n';
            }
            name += "Clr " + decimal(*clearance) + " m";
        }
    }
    if (name.empty()) {
        return std::nullopt;
    }
    const int priority = layer == "BRIDGE" || layer == "FAIRWY" || layer == "ACHARE" ? 0 :
                         area ? 2 : layer == "BERTHS" ? 3 : 1;
    return EncLabel{std::move(name), priority, area ? 2.25 : 1.45, !area};
}

std::vector<TextRun> rasterizeEncLabel(std::string_view text) {
    constexpr int width = 150;
    constexpr int height = 31;
    const std::unique_ptr<cairo_surface_t, decltype(&cairo_surface_destroy)> surface(
        cairo_image_surface_create(CAIRO_FORMAT_A8, width, height), cairo_surface_destroy);
    const std::unique_ptr<cairo_t, decltype(&cairo_destroy)> context(
        cairo_create(surface.get()), cairo_destroy);
    cairo_select_font_face(context.get(), "DejaVu Sans", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
    cairo_set_font_size(context.get(), 11);
    cairo_set_source_rgba(context.get(), 1, 1, 1, 1);

    const auto newline = text.find('\n');
    const std::string first(text.substr(0, newline));
    const std::string second(newline == std::string_view::npos ? std::string_view{} : text.substr(newline + 1));
    auto drawLine = [&](const std::string& line, double baseline) {
        cairo_text_extents_t size{};
        cairo_text_extents(context.get(), line.c_str(), &size);
        const double scale = size.width > width - 4 ? (width - 4) / size.width : 1.0;
        cairo_save(context.get());
        cairo_translate(context.get(), width * 0.5, baseline);
        cairo_scale(context.get(), scale, 1.0);
        cairo_move_to(context.get(), -size.x_bearing - size.width * 0.5, 0);
        cairo_show_text(context.get(), line.c_str());
        cairo_restore(context.get());
    };
    if (!second.empty()) {
        drawLine(first, 11);
        drawLine(second, 25);
    } else {
        drawLine(first, 19);
    }
    if (cairo_status(context.get()) != CAIRO_STATUS_SUCCESS) {
        return {};
    }

    cairo_surface_flush(surface.get());
    const auto* data = cairo_image_surface_get_data(surface.get());
    const int stride = cairo_image_surface_get_stride(surface.get());
    std::vector<TextRun> runs;
    auto coverage = [](std::uint8_t alpha) {
        return static_cast<std::uint8_t>(std::min(255, (alpha + 31) / 64 * 64));
    };
    for (int y = 0; y < height; ++y) {
        const auto* row = data + y * stride;
        for (int x = 0; x < width;) {
            const auto alpha = coverage(row[x]);
            int end = x + 1;
            while (end < width && coverage(row[end]) == alpha) {
                ++end;
            }
            if (alpha != 0) {
                runs.push_back({x - width / 2, height / 2 - y, end - x, alpha});
            }
            x = end;
        }
    }
    return runs;
}

} // namespace chart
