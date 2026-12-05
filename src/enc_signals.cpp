#include "enc_signals.hpp"

#include <ogr_feature.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <string_view>
#include <system_error>
#include <vector>

namespace chart {
namespace {

std::string_view trim(std::string_view text) {
    constexpr std::string_view whitespace = " \t\r\n";
    const auto start = text.find_first_not_of(whitespace);
    if (start == std::string_view::npos) {
        return {};
    }
    return text.substr(start, text.find_last_not_of(whitespace) - start + 1);
}

int fieldIndex(const OGRFeature& feature, const char* field) {
    const int index = feature.GetFieldIndex(field);
    return index >= 0 && feature.IsFieldSetAndNotNull(index) ? index : -1;
}

std::string_view fieldText(const OGRFeature& feature, const char* field) {
    const int index = fieldIndex(feature, field);
    return index >= 0 ? trim(feature.GetFieldAsString(index)) : std::string_view{};
}

template <class Visit>
void textCodes(std::string_view values, Visit visit) {
    values = trim(values);
    // OGR's flattened string representation can contain a counted list.
    if (values.starts_with('(') && values.ends_with(')')) {
        const auto colon = values.find(':');
        if (colon != std::string_view::npos) {
            values = values.substr(colon + 1, values.size() - colon - 2);
        }
    }
    while (!values.empty()) {
        const auto separator = values.find_first_of(",/");
        const auto value = trim(values.substr(0, separator));
        if (!value.empty()) {
            int code{};
            const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), code);
            if (error == std::errc{} && end == value.data() + value.size()) {
                visit(code);
            }
        }
        if (separator == std::string_view::npos) {
            break;
        }
        values.remove_prefix(separator + 1);
    }
}

template <class Visit>
void fieldCodes(const OGRFeature& feature, const char* field, Visit visit) {
    const int index = fieldIndex(feature, field);
    if (index < 0) {
        return;
    }
    switch (feature.GetFieldDefnRef(index)->GetType()) {
    case OFTStringList:
        for (auto value = feature.GetFieldAsStringList(index); value && *value; ++value) {
            textCodes(*value, visit);
        }
        break;
    case OFTIntegerList: {
        int count{};
        const int* values = feature.GetFieldAsIntegerList(index, &count);
        for (int i = 0; i < count; ++i) {
            visit(values[i]);
        }
        break;
    }
    case OFTInteger:
        visit(feature.GetFieldAsInteger(index));
        break;
    case OFTString:
        textCodes(feature.GetFieldAsString(index), visit);
        break;
    default:
        break;
    }
}

int firstCode(auto enumerate) {
    int result{};
    enumerate([&](int code) {
        if (!result) {
            result = code;
        }
    });
    return result;
}

int scalarCode(const OGRFeature& feature, const char* field) {
    return firstCode([&](auto visit) { fieldCodes(feature, field, visit); });
}

template <std::size_t Size>
std::string_view abbreviation(const std::array<std::string_view, Size>& values, int code) {
    return code > 0 && static_cast<std::size_t>(code) < Size ?
        values[static_cast<std::size_t>(code)] : std::string_view{};
}

void appendWord(std::string& text, std::string_view word) {
    if (!word.empty()) {
        if (!text.empty()) {
            text += ' ';
        }
        text += word;
    }
}

std::string quantity(std::string_view text, char unit, double minimum = .005) {
    if (text.empty()) {
        return {};
    }
    double value{};
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (error != std::errc{} || end != text.data() + text.size() || !std::isfinite(value) || value < minimum) {
        return {};
    }
    std::array<char, 32> buffer{};
    const auto [last, formatError] = std::to_chars(buffer.data(), buffer.data() + buffer.size(),
                                                   value == 0.0 ? 0.0 : value, std::chars_format::fixed, 2);
    if (formatError != std::errc{}) {
        return {};
    }
    std::string result(buffer.data(), last);
    while (result.back() == '0') {
        result.pop_back();
    }
    if (result.back() == '.') {
        result.pop_back();
    }
    result += unit;
    return result;
}

bool groupCharacter(char c) {
    return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '+';
}

// The S-57 SIGGRP field is ordered. Keep blank positions for combined lights
// and accept a bare field as one group for encodings encountered in practice.
std::vector<std::string_view> signalGroups(std::string_view text) {
    if (text.empty() || text.size() > 96) {
        return {};
    }
    if (!text.starts_with('(')) {
        return {text};
    }
    std::vector<std::string_view> groups;
    while (text.starts_with('(')) {
        const auto close = text.find(')');
        if (close == std::string_view::npos) {
            return {};
        }
        groups.push_back(trim(text.substr(1, close - 1)));
        text = trim(text.substr(close + 1));
    }
    if (!text.empty()) {
        return {};
    }
    return groups;
}

void appendGroup(std::string& text, std::string_view group) {
    if (group.empty() || group == "0" || group.size() > 30 ||
        group.starts_with('+') || group.ends_with('+') || group.find("++") != std::string_view::npos) {
        return;
    }
    for (const char c : group) {
        if (!groupCharacter(c)) {
            return;
        }
    }
    text += '(';
    text += group;
    text += ')';
}

struct Rhythm {
    std::string_view first;
    std::string_view second{};
    std::string_view join{};
    bool fixedFirst{};
};

// S-57 Appendix A (including MD8 clarification 8.Cl.8) and the S-52
// Presentation Library section 10.6.3.
// Separate the components so the SIGGRP for each rhythm follows that component.
constexpr std::array<Rhythm, 30> lightRhythms{{
    {}, {"F", {}, {}, true}, {"Fl"}, {"LFl"}, {"Q"}, {"VQ"}, {"UQ"}, {"Iso"}, {"Oc"},
    {"IQ"}, {"IVQ"}, {"IUQ"}, {"Mo"},
    {"F", "Fl", {}, true}, {"Fl", "LFl", "+"}, {"Oc", "Fl"}, {"F", "LFl", {}, true},
    {"AlOc"}, {"AlLFl"}, {"AlFl"}, {"Al"},
    {"2F (vert)", {}, {}, true}, {"2F (hor)", {}, {}, true},
    {"3F (vert)", {}, {}, true}, {"3F (hor)", {}, {}, true},
    {"Q", "LFl", "+"}, {"VQ", "LFl", "+"}, {"UQ", "LFl", "+"},
    {"Al"}, {"AlF", "Fl", " ", true},
}};

std::string rhythmCode(int code, const std::vector<std::string_view>& groups) {
    const auto& rhythm = (code > 0 && code < static_cast<int>(lightRhythms.size())) ?
        lightRhythms[static_cast<std::size_t>(code)] : lightRhythms[0];
    std::string result(rhythm.first);
    if (rhythm.second.empty()) {
        if (!rhythm.fixedFirst) {
            for (const auto group : groups) {
                appendGroup(result, group);
            }
        }
        return result;
    }
    if (!rhythm.fixedFirst && !groups.empty()) {
        appendGroup(result, groups.front());
    }
    result += rhythm.join;
    result += rhythm.second;
    const std::size_t secondGroup = rhythm.fixedFirst && groups.size() == 1 ? 0 : 1;
    for (std::size_t index = secondGroup; index < groups.size(); ++index) {
        appendGroup(result, groups[index]);
    }
    return result;
}

std::string lightColors(const OGRFeature& feature) {
    // INT 1 P11 covers the common light colors. Spell out any other color
    // explicitly present in the S-57 list instead of assigning it an INT code.
    constexpr std::array<std::string_view, 14> codes{
        "", "W", "Black", "R", "G", "Bu", "Y", "Grey", "Brown", "Am", "Vi", "Or", "Magenta", "Pink"
    };
    std::string result;
    bool word{};
    fieldCodes(feature, "COLOUR", [&](int code) {
        const auto part = abbreviation(codes, code);
        if (!part.empty()) {
            if (!result.empty() && (word || part.size() > 2)) {
                result += '/';
            }
            result += part;
            word = part.size() > 2;
        }
    });
    return result;
}

std::string fogSignalCode(int category, std::string_view groupText, std::string_view periodText, int generation) {
    // IHO S-4 B-452 and INT 1 R10-R16. Nautophones, reeds and tyfons use Horn.
    constexpr std::array<std::string_view, 11> types{
        "", "Explos", "Dia", "Siren", "Horn", "Horn", "Horn", "Bell", "Whis", "Gong", "Horn"
    };
    const auto type = abbreviation(types, category);
    const auto groups = signalGroups(groupText);
    const auto period = quantity(periodText, 's');

    std::string signals;
    for (const auto group : groups) {
        appendGroup(signals, group);
    }
    if (type.empty() && signals.empty() && period.empty() && generation != 3) {
        return {};
    }
    const bool morse = !signals.empty() && signals.find_first_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz") !=
                          std::string::npos;
    std::string result(type.empty() ? "Fog Sig" : type);
    if (morse) {
        result += " Mo";
    }
    result += signals;
    appendWord(result, period);
    if (generation == 3) {
        appendWord(result, "(man)");
    }
    return result;
}

} // namespace

std::string encLightCode(const OGRFeature& feature) {
    constexpr std::array<std::string_view, 8> categories{"", "Dir", "", "", "", "Aero", "", "Fog Det Lt"};
    constexpr std::array<std::string_view, 18> statuses{
        "", "", "occas", "", "", "", "", "temp", "priv", "", "", "exting", "", "", "", "", "", "U"
    };
    const std::string groupText(fieldText(feature, "SIGGRP"));
    const auto groups = signalGroups(groupText);
    std::string light = rhythmCode(scalarCode(feature, "LITCHR"), groups);
    const auto colors = lightColors(feature);
    if (!light.ends_with(')') || colors.size() > 2) {
        appendWord(light, colors);
    } else {
        light += colors;
    }
    appendWord(light, quantity(fieldText(feature, "SIGPER"), 's'));
    appendWord(light, quantity(fieldText(feature, "HEIGHT"), 'm', 0.0));
    appendWord(light, quantity(fieldText(feature, "VALNMR"), 'M'));

    std::string result;
    fieldCodes(feature, "CATLIT", [&](int code) { appendWord(result, abbreviation(categories, code)); });
    appendWord(result, light);
    fieldCodes(feature, "STATUS", [&](int code) {
        const auto state = abbreviation(statuses, code);
        if (!state.empty()) {
            appendWord(result, "(" + std::string(state) + ")");
        }
    });
    return result;
}

std::string encFogSignalCode(const OGRFeature& feature) {
    const auto category = scalarCode(feature, "CATFOG");
    const auto generation = scalarCode(feature, "SIGGEN");
    // GDAL may reuse conversion storage between calls to GetFieldAsString.
    const std::string groupText(fieldText(feature, "SIGGRP"));
    return fogSignalCode(category, groupText, fieldText(feature, "SIGPER"), generation);
}

std::string encFogSignalCode(std::span<const std::pair<std::string, std::string>> attributes) {
    const auto text = [&](std::string_view name) {
        const auto field = std::ranges::find(attributes, name, &std::pair<std::string, std::string>::first);
        return field == attributes.end() ? std::string_view{} : trim(field->second);
    };
    const auto code = [&](std::string_view name) {
        return firstCode([&](auto visit) { textCodes(text(name), visit); });
    };
    return fogSignalCode(code("CATFOG"), text("SIGGRP"), text("SIGPER"), code("SIGGEN"));
}

} // namespace chart
