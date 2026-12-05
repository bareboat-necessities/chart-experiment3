#include "catalogue.hpp"
#include "enc_signals.hpp"

#include EXPERIMENT2_ENC_HEADER
#include <chart1_instructions.hpp>
#include <chart1_patterns.hpp>
#include <portrayal.hpp>
#include <portrayal_bundle.hpp>

#include <cpl_string.h>
#include <gdal_priv.h>
#include <geos_c.h>
#include <glib.h>
#include <ogrsf_frmts.h>

#include <algorithm>
#include <array>
#include <iostream>
#include <iterator>
#include <limits>
#include <map>
#include <numbers>
#include <optional>
#include <ranges>
#include <span>
#include <stdexcept>
#include <tuple>

namespace chart {
namespace {

void checkStop(std::stop_token stop) {
    if (stop.stop_requested()) {
        throw std::runtime_error("ENC preprocessing canceled");
    }
}

constexpr double radians = std::numbers::pi / 180;
constexpr double metresPerReferencePixel = 0.0254 / 96.0;

class Tiles {
public:
    Tiles(Chart& chart, EncOrigin origin, std::stop_token stop)
        : chart_(chart), origin_(mercator(origin.longitude, origin.latitude)),
          stretch_(1 / std::cos(std::clamp(origin.latitude, -maximumLatitude, maximumLatitude) * radians)),
          size_(std::clamp(512 * metresPerReferencePixel * stretch_ * chart.compilationScale, 1024., 128000.)),
          stop_(stop) {}

    [[nodiscard]] Point world(double x, double y) const {
        return {origin_.x + x * stretch_, origin_.y + y * stretch_};
    }

    void triangle(const std::array<Vertex, 3>& vertices, std::uint32_t order) {
        checkStop(stop_);
        const Point anchor = world(vertices[0].x, vertices[0].y);
        auto& batch = tile(anchor, order, 0);
        for (auto vertex : vertices) {
            const auto position = world(vertex.x, vertex.y);
            batch.bounds.include(position);
            vertex.x = static_cast<float>(position.x - batch.origin.x);
            vertex.y = static_cast<float>(position.y - batch.origin.y);
            batch.vertices.push_back(vertex);
        }
    }

    void geometry(const std::array<Vertex, 3>& vertices) {
        const auto color = vertices.front().rgba;
        const bool uniform = std::ranges::all_of(vertices, [=](const Vertex& vertex) {
            return vertex.rgba == color;
        });
        // The catalogue scene flattens backgrounds, fills, and strokes in
        // paint order. A large triangle can overlap several spatial tiles.
        // Only reorder an uninterrupted run of identical solid colors.
        if (!uniform || color != geometryColor_) {
            ++paintOrder_;
        }
        geometryColor_ = uniform ? std::optional{color} : std::nullopt;
        triangle(vertices, paintOrder_);
    }

    void line(const ChartVertex& a, const ChartVertex& b) {
        const auto length = std::hypot(b.x - a.x, b.y - a.y);
        if (!(length > 0)) {
            return;
        }
        const auto nx = (a.y - b.y) / (2 * length);
        const auto ny = (b.x - a.x) / (2 * length);
        const Vertex first{a.x, a.y, nx, ny, a.color};
        const Vertex second{a.x, a.y, -nx, -ny, a.color};
        const Vertex third{b.x, b.y, nx, ny, b.color};
        const Vertex fourth{b.x, b.y, -nx, -ny, b.color};
        geometry({first, second, third});
        geometry({third, second, fourth});
    }

    void symbol(const SymbolInstance& symbol) {
        checkStop(stop_);
        const auto position = world(symbol.x, symbol.y);
        const auto cutoff = symbol.max_scale > 0
            ? static_cast<float>(symbol.max_scale * metresPerReferencePixel * stretch_) : 0;
        auto& batch = tile(position, std::numeric_limits<std::uint32_t>::max(), cutoff);
        const auto localX = static_cast<float>(position.x - batch.origin.x);
        const auto localY = static_cast<float>(position.y - batch.origin.y);
        const auto cosine = std::cos(symbol.rotation);
        const auto sine = std::sin(symbol.rotation);
        const auto scale = static_cast<float>(symbol.world_units_per_pixel * stretch_);
        const auto add = [&](float u, float v) {
            const auto x = u * symbol.width - symbol.anchor_x;
            const auto y = v * symbol.height - symbol.anchor_y;
            const auto dx = cosine * x - sine * y;
            const auto dy = -(sine * x + cosine * y);
            batch.bounds.include(position);
            // World-size marks can extend beyond the fixed-pixel culling margin.
            if (scale != 0) {
                batch.bounds.include({position.x + dx * std::abs(scale),
                                      position.y + dy * std::abs(scale)});
            }
            batch.vertices.push_back({localX, localY, dx, dy, color(255, 255, 255),
                std::lerp(symbol.u0, symbol.u1, u), std::lerp(symbol.v0, symbol.v1, v), scale});
        };
        if (symbol.clip_triangle != SymbolClipTriangle{}) {
            for (std::size_t i = 0; i < symbol.clip_triangle.size(); i += 2) {
                add(symbol.clip_triangle[i] / static_cast<float>(symbol_clip_extent),
                    symbol.clip_triangle[i + 1] / static_cast<float>(symbol_clip_extent));
            }
        } else {
            add(0, 0);
            add(1, 0);
            add(0, 1);
            add(0, 1);
            add(1, 0);
            add(1, 1);
        }
    }

    void publish(ChartBounds bounds) {
        chart_.bounds.include(world(bounds.min_x, bounds.min_y));
        chart_.bounds.include(world(bounds.max_x, bounds.max_y));
        chart_.tiles.reserve(tiles_.size());
        for (auto& entry : tiles_) {
            chart_.bounds.merge(entry.second.bounds);
            chart_.tiles.push_back(std::move(entry.second));
        }
    }

private:
    Tile& tile(Point position, std::uint32_t order, float cutoff) {
        const auto x = static_cast<std::int64_t>(std::floor(position.x / size_));
        const auto y = static_cast<std::int64_t>(std::floor(position.y / size_));
        auto [entry, added] = tiles_.try_emplace({order, cutoff, x, y});
        if (added) {
            entry->second.origin = {x * size_, y * size_};
            entry->second.order = order;
            entry->second.maxMetersPerPixel = cutoff;
        }
        return entry->second;
    }

    Chart& chart_;
    Point origin_;
    double stretch_;
    double size_;
    std::stop_token stop_;
    std::uint32_t paintOrder_{};
    std::optional<std::uint32_t> geometryColor_;
    std::map<std::tuple<std::uint32_t, float, std::int64_t, std::int64_t>, Tile> tiles_;
};

class Coverage {
public:
    Coverage() : context_(GEOS_init_r()) {
        if (!context_) {
            throw std::runtime_error("Cannot initialize chart coverage geometry");
        }
    }

    ~Coverage() { GEOS_finish_r(context_); }

    Coverage(const Coverage&) = delete;
    Coverage& operator=(const Coverage&) = delete;

    void paint(const EncCellLayout& layout, Tiles& tiles, std::uint32_t tint, std::stop_token stop) {
        auto include = combine(layout.data_coverage, stop);
        if (!include) {
            return;
        }
        if (auto exclude = combine(layout.no_data_coverage, stop)) {
            include = handle(GEOSDifference_r(context_, include.get(), exclude.get()));
            if (!include) {
                throw std::runtime_error("Cannot subtract the ENC coverage exclusions");
            }
        }
        triangulate(include.get(), tiles, tint);
    }

private:
    struct Deleter {
        GEOSContextHandle_t context;
        void operator()(GEOSGeometry* shape) const { GEOSGeom_destroy_r(context, shape); }
    };
    using Geometry = std::unique_ptr<GEOSGeometry, Deleter>;

    Geometry handle(GEOSGeometry* shape = nullptr) const { return Geometry(shape, Deleter{context_}); }

    Geometry combine(const std::vector<std::vector<std::uint8_t>>& encoded, std::stop_token stop) {
        auto combined = handle();
        for (const auto& wkb : encoded) {
            checkStop(stop);
            auto shape = handle(GEOSGeomFromWKB_buf_r(context_, wkb.data(), wkb.size()));
            if (shape && GEOSisValid_r(context_, shape.get()) != 1) {
                shape = handle(GEOSMakeValid_r(context_, shape.get()));
            }
            if (!shape) {
                throw std::runtime_error("Cannot decode the ENC coverage geometry");
            }
            combined = combined ? handle(GEOSUnion_r(context_, combined.get(), shape.get())) : std::move(shape);
            if (!combined) {
                throw std::runtime_error("Cannot combine the ENC coverage geometry");
            }
        }
        return combined;
    }

    void triangulate(const GEOSGeometry* shape, Tiles& tiles, std::uint32_t tint) {
        const auto kind = GEOSGeomTypeId_r(context_, shape);
        if (kind == GEOS_POLYGON && GEOSisEmpty_r(context_, shape) == 0) {
            const auto faces = handle(GEOSConstrainedDelaunayTriangulation_r(context_, shape));
            if (!faces) {
                throw std::runtime_error("Cannot triangulate the ENC coverage");
            }
            for (int i = 0; i < GEOSGetNumGeometries_r(context_, faces.get()); ++i) {
                const auto* face = GEOSGetGeometryN_r(context_, faces.get(), i);
                const auto* ring = GEOSGetExteriorRing_r(context_, face);
                const auto* coords = ring ? GEOSGeom_getCoordSeq_r(context_, ring) : nullptr;
                std::array<Vertex, 3> vertices{};
                for (unsigned p = 0; p < vertices.size(); ++p) {
                    double x{}, y{};
                    if (!coords || !GEOSCoordSeq_getXY_r(context_, coords, p, &x, &y) ||
                        !std::isfinite(x) || !std::isfinite(y)) {
                        throw std::runtime_error("Invalid coordinate in triangulated ENC coverage");
                    }
                    vertices[p] = {static_cast<float>(x), static_cast<float>(y), 0, 0, tint};
                }
                tiles.triangle(vertices, 0);
            }
        } else if (kind == GEOS_MULTIPOLYGON || kind == GEOS_GEOMETRYCOLLECTION) {
            for (int i = 0; i < GEOSGetNumGeometries_r(context_, shape); ++i) {
                triangulate(GEOSGetGeometryN_r(context_, shape, i), tiles, tint);
            }
        }
    }

    GEOSContextHandle_t context_;
};

std::uint32_t usageBand(const std::filesystem::path& path) {
    const auto name = path.stem().string();
    if (name.size() == 8 && name[2] >= '1' && name[2] <= '6') {
        return static_cast<std::uint32_t>(name[2] - '0');
    }
    const char* const drivers[] = {"S57", nullptr};
    const std::unique_ptr<GDALDataset, decltype(&GDALClose)> input(
        static_cast<GDALDataset*>(GDALOpenEx(path.c_str(), GDAL_OF_VECTOR, drivers, nullptr, nullptr)), GDALClose);
    if (auto* metadata = input ? input->GetLayerByName("DSID") : nullptr) {
        const std::unique_ptr<OGRFeature, decltype(&OGRFeature::DestroyFeature)> row(
            metadata->GetNextFeature(), OGRFeature::DestroyFeature);
        const auto band = row ? row->GetFieldAsInteger("DSID_INTU") : 0;
        if (band >= 1 && band <= 6) {
            return static_cast<std::uint32_t>(band);
        }
    }
    return 0;
}

void addFogLabels(EncScene& scene) {
    std::vector<EncPoint> labels;
    for (const auto& point : scene.points) {
        if (point.acronym != "FOGSIG") {
            continue;
        }
        const auto description = encFogSignalCode(point.attributes);
        if (description.empty()) {
            continue;
        }
        EncPoint label{point.x, point.y, "NEWOBJ", {}};
        std::string escaped;
        for (const auto character : description) {
            if (character == '\'') {
                escaped += '\'';
            }
            escaped += character;
        }
        label.attributes.emplace_back("SYMINS", "TX('" + escaped + "',3,2,2,'15109',1,1,CHBLK,23)");
        label.attributes.emplace_back("S101_TEXT", "1");
        if (auto limit = std::ranges::find(point.attributes, "SCAMIN", &std::pair<std::string, std::string>::first);
            limit != point.attributes.end()) {
            label.attributes.push_back(*limit);
        }
        labels.push_back(std::move(label));
    }
    scene.points.insert(scene.points.end(), std::make_move_iterator(labels.begin()),
                        std::make_move_iterator(labels.end()));
}

struct PlaceLabel {
    Point anchor;
    ChartBounds bounds;
    std::string text;
    float maxScale;
    int priority;
    const FeatureInfo* feature;
};

struct OriginalPlaceLabel {
    std::string name;
    EncPoint point;
};

struct PlaceLabels {
    std::vector<PlaceLabel> labels;
    std::vector<OriginalPlaceLabel> originals;
};

int placePriority(std::string_view acronym) {
    if (acronym == "LNDARE") return 0;
    if (acronym == "LNDRGN" || acronym == "BUAARE") return 1;
    constexpr std::array namedWaters{"SEAARE", "RIVERS", "LAKARE", "CANALS", "FAIRWY", "DOCARE", "HRBARE"};
    if (std::ranges::find(namedWaters, acronym) != namedWaters.end()) return 2;
    return -1;
}

std::string placeName(const FeatureInfo& feature) {
    std::string_view source = feature.name;
    if (source.empty()) {
        constexpr std::string_view nationalField = "NOBJNM: ";
        std::string_view fields = feature.attributes;
        while (!fields.empty()) {
            const auto end = fields.find('\n');
            const auto line = fields.substr(0, end);
            if (line.starts_with(nationalField)) {
                source = line.substr(nationalField.size());
                break;
            }
            if (end == fields.npos) break;
            fields.remove_prefix(end + 1);
        }
    }
    // Match the chart glyph atlas's supported length and keep only valid names.
    constexpr std::size_t limit = 120;
    if (source.empty() || source.size() > limit || !CPLIsUTF8(source.data(), static_cast<int>(source.size()))) {
        return {};
    }
    std::string result(source);
    for (auto& byte : result) {
        if (static_cast<unsigned char>(byte) < ' ' || byte == '\x7f') byte = ' ';
    }
    const auto start = result.find_first_not_of(' ');
    if (start == std::string::npos) return {};
    return result.substr(start, result.find_last_not_of(' ') - start + 1);
}

bool insideLabelBounds(const ChartBounds& bounds, Point point) {
    constexpr float rounding = 0.01F;
    return point.x >= bounds.min_x - rounding && point.x <= bounds.max_x + rounding &&
        point.y >= bounds.min_y - rounding && point.y <= bounds.max_y + rounding;
}

PlaceLabels takePlaceLabels(EncScene& scene, std::stop_token stop) {
    const auto close = [](GEOSContextHandle_t context) { GEOS_finish_r(context); };
    const std::unique_ptr<GEOSContextHandle_HS, decltype(close)> geos(GEOS_init_r(), close);
    if (!geos) throw std::runtime_error("Cannot initialize chart label geometry");
    const auto destroy = [context = geos.get()](GEOSGeometry* shape) { GEOSGeom_destroy_r(context, shape); };
    using Geometry = std::unique_ptr<GEOSGeometry, decltype(destroy)>;
    std::vector<PlaceLabel> candidates;
    for (const auto& feature : scene.features) {
        checkStop(stop);
        const auto priority = placePriority(feature.acronym);
        if (priority < 0 || feature.geometry.empty()) continue;
        auto text = placeName(feature);
        if (text.empty()) continue;
        const Geometry geometry(GEOSGeomFromWKB_buf_r(geos.get(), feature.geometry.data(), feature.geometry.size()),
                                destroy);
        if (!geometry) continue;
        const auto type = GEOSGeomTypeId_r(geos.get(), geometry.get());
        const Geometry anchor(type == GEOS_LINESTRING || type == GEOS_MULTILINESTRING
            ? GEOSInterpolateNormalized_r(geos.get(), geometry.get(), 0.5)
            : GEOSPointOnSurface_r(geos.get(), geometry.get()), destroy);
        Point location;
        if (anchor && GEOSGeomGetX_r(geos.get(), anchor.get(), &location.x) &&
            GEOSGeomGetY_r(geos.get(), anchor.get(), &location.y) && std::isfinite(location.x) &&
            std::isfinite(location.y)) {
            candidates.push_back({location, feature.bounds, std::move(text), feature.max_scale, priority, &feature});
        }
    }
    std::ranges::stable_sort(candidates, [](const PlaceLabel& first, const PlaceLabel& second) {
        const auto extent = [](const auto& label) {
            return std::max(label.bounds.max_x - label.bounds.min_x, label.bounds.max_y - label.bounds.min_y);
        };
        if (first.priority != second.priority) return first.priority < second.priority;
        return extent(first) > extent(second);
    });

    const auto covers = [&](const PlaceLabel& label, Point anchor) {
        if (!insideLabelBounds(label.bounds, anchor)) return false;
        const auto& wkb = label.feature->geometry;
        const Geometry geometry(GEOSGeomFromWKB_buf_r(geos.get(), wkb.data(), wkb.size()), destroy);
        const Geometry point(GEOSGeom_createPointFromXY_r(geos.get(), anchor.x, anchor.y), destroy);
        double distance{};
        return geometry && point && GEOSDistance_r(geos.get(), geometry.get(), point.get(), &distance) &&
            distance <= 0.01;
    };
    std::map<std::string_view, std::vector<const PlaceLabel*>> selected;
    std::vector<const PlaceLabel*> keep;
    keep.reserve(candidates.size());
    for (const auto& label : candidates) {
        auto& known = selected[label.text];
        if (std::ranges::any_of(known, [&](const auto* other) {
            return (other->maxScale == 0 || (label.maxScale > 0 && other->maxScale >= label.maxScale)) &&
                (covers(*other, label.anchor) || covers(label, other->anchor));
        })) continue;
        known.push_back(&label);
        keep.push_back(&label);
    }

    const auto replacing = [&](std::string_view text, const EncPoint& point) {
        const auto found = selected.find(text);
        return found != selected.end() && std::ranges::any_of(found->second, [&](const auto* candidate) {
            return covers(*candidate, {point.x, point.y});
        });
    };
    PlaceLabels result;
    const auto attribute = [](const EncPoint& point, std::string_view key) {
        return std::ranges::find(point.attributes, key, &std::pair<std::string, std::string>::first);
    };
    for (auto& point : scene.points) {
        checkStop(stop);
        if (placePriority(point.acronym) >= 0) {
            const auto name = attribute(point, "OBJNAM");
            if (name != point.attributes.end() && replacing(name->second, point)) {
                result.originals.push_back({name->second, point});
                point.attributes.erase(name);
            }
        }
    }
    std::erase_if(scene.points, [&](const EncPoint& point) {
        if (point.acronym != "NEWOBJ" || attribute(point, "S101_TEXT") == point.attributes.end()) return false;
        const auto instructions = attribute(point, "SYMINS");
        if (instructions == point.attributes.end() || !instructions->second.starts_with("TX(")) return false;
        const auto commands = parse_chart1_point_instructions(instructions->second, false);
        if (commands.size() != 1 || !commands.front().symbol.empty() || !replacing(commands.front().text, point)) {
            return false;
        }
        result.originals.push_back({commands.front().text, point});
        return true;
    });
    result.labels.reserve(keep.size());
    for (const auto* label : keep) result.labels.push_back(*label);
    return result;
}

struct LabelFootprint {
    Point anchor;
    // Offsets in portrayal pixels, with Y pointing up like local chart coordinates.
    Bounds pixels;
    double maxScale;
};

class PlaceLayout {
public:
    PlaceLayout(std::span<const SymbolInstance> symbols, double scale)
        : maxScale_(scale), binSize_(std::max(8.0, 96 * scale * metresPerReferencePixel)) {
        footprints_.reserve(symbols.size());
        for (const auto& symbol : symbols) {
            // Map-area texture tiles are chart fills rather than obstacles to text.
            if (symbol.world_units_per_pixel != 0 || symbol.clip_triangle != SymbolClipTriangle{}) continue;
            Bounds bounds;
            const double cos = std::cos(symbol.rotation);
            const double sin = std::sin(symbol.rotation);
            for (const double x : {-symbol.anchor_x, symbol.width - symbol.anchor_x}) {
                for (const double y : {-symbol.anchor_y, symbol.height - symbol.anchor_y}) {
                    bounds.include({cos * x - sin * y, -sin * x - cos * y});
                }
            }
            insert({{symbol.x, symbol.y}, bounds, symbol.max_scale});
        }
    }

    bool available(const LabelFootprint& footprint) const {
        return !visit(footprint, [&](auto key) {
            const auto entry = bins_.find(key);
            return entry != bins_.end() && std::ranges::any_of(entry->second, [&](auto index) {
                return overlaps(footprint, footprints_[index]);
            });
        });
    }

    void insert(const LabelFootprint& footprint) {
        const auto index = footprints_.size();
        footprints_.push_back(footprint);
        visit(footprint, [&](auto key) {
            bins_[key].push_back(index);
            return false;
        });
    }

private:
    template <typename Visit>
    bool visit(const LabelFootprint& item, Visit callback) const {
        constexpr double clearance = 1.5;
        const double mpp = metresPerReferencePixel * (item.maxScale > 0 ? std::min(item.maxScale, maxScale_) : maxScale_);
        const auto bin = [this](double value) { return static_cast<std::int64_t>(std::floor(value / binSize_)); };
        const auto west = bin(item.anchor.x + std::min(0.0, item.pixels.west - clearance) * mpp);
        const auto east = bin(item.anchor.x + std::max(0.0, item.pixels.east + clearance) * mpp);
        const auto south = bin(item.anchor.y + std::min(0.0, item.pixels.south - clearance) * mpp);
        const auto north = bin(item.anchor.y + std::max(0.0, item.pixels.north + clearance) * mpp);
        for (auto y = south; y <= north; ++y) {
            for (auto x = west; x <= east; ++x) {
                if (callback(std::pair{x, y})) return true;
            }
        }
        return false;
    }

    bool overlaps(const LabelFootprint& first, const LabelFootprint& second) const {
        double near = 0;
        double far = metresPerReferencePixel * std::min(first.maxScale > 0 ? first.maxScale : maxScale_,
                                                         second.maxScale > 0 ? second.maxScale : maxScale_);
        // Each footprint edge is linear in zoom. Intersect the four ranges of
        // overlap so that a name placed beside a mark cannot cross it later.
        const auto constrain = [&](double gap, double pixelDelta) {
            constexpr double clearance = 1.5;
            const double slope = pixelDelta - clearance;
            if (slope > 0) far = std::min(far, -gap / slope);
            else if (slope < 0) near = std::max(near, -gap / slope);
            else if (gap >= 0) return false;
            return near < far;
        };
        const auto dx = first.anchor.x - second.anchor.x;
        const auto dy = first.anchor.y - second.anchor.y;
        return constrain(dx, first.pixels.west - second.pixels.east) &&
               constrain(-dx, second.pixels.west - first.pixels.east) &&
               constrain(dy, first.pixels.south - second.pixels.north) &&
               constrain(-dy, second.pixels.south - first.pixels.north);
    }

    double maxScale_;
    double binSize_;
    std::vector<LabelFootprint> footprints_;
    std::map<std::pair<std::int64_t, std::int64_t>, std::vector<std::size_t>> bins_;
};

std::vector<const PlaceLabel*> drawPlaceLabels(std::span<const PlaceLabel> labels, const PortrayalAtlas& atlas,
                                               double compilationScale, std::vector<SymbolInstance>& symbols,
                                               std::stop_token stop) {
    std::vector<const PlaceLabel*> unplaced;
    if (labels.empty()) return unplaced;
    const double maxScale = std::clamp(compilationScale, 1000.0, 250'000'000.0) * 4;
    PlaceLayout layout(symbols, maxScale);
    constexpr float fontScale = 0.9F;
    const auto& metrics = chart1_font_metrics();
    const auto baseline = (metrics.ascent_mm - metrics.descent_mm) * portrayal_pixels_per_mm * fontScale / 2;
    for (const auto& label : labels) {
        checkStop(stop);
        float width = 0;
        std::vector<std::pair<const AtlasSymbol*, float>> glyphs;
        Bounds bounds;
        const auto end = label.text.data() + label.text.size();
        for (auto cursor = label.text.data(); cursor < end; cursor = g_utf8_next_char(cursor)) {
            auto code = g_utf8_get_char(cursor);
            if (g_unichar_isspace(code)) code = U' ';
            if (!chart1_glyph_supported(code)) code = U'?';
            const auto& glyph = atlas.symbols.at(chart1_glyph_name(code, false));
            if (code != U' ') {
                glyphs.emplace_back(&glyph, width);
                const double left = width - glyph.anchor_x * fontScale;
                const double top = glyph.anchor_y * fontScale - baseline;
                bounds.include({left, top});
                bounds.include({left + glyph.width * fontScale, top - glyph.height * fontScale});
            }
            width += glyph.advance * fontScale;
        }
        if (glyphs.empty()) {
            unplaced.push_back(&label);
            continue;
        }
        bounds.west -= width / 2;
        bounds.east -= width / 2;
        const double x = width / 2 + 10;
        const double y = bounds.north - bounds.south + 4;
        const std::array offsets{Point{0, 0}, Point{0, y}, Point{0, -y}, Point{x, 0}, Point{-x, 0},
                                 Point{x, y}, Point{-x, y}, Point{x, -y}, Point{-x, -y},
                                 Point{0, 2 * y}, Point{0, -2 * y}, Point{0, 3 * y}, Point{0, -3 * y}};
        double cutoff = label.maxScale > 0 ? std::min<double>(label.maxScale, maxScale) : maxScale;
        std::optional<Point> chosen;
        for (; cutoff >= 100 && !chosen; cutoff *= 0.7) {
            for (const auto offset : offsets) {
                const LabelFootprint footprint{label.anchor,
                    {bounds.west + offset.x, bounds.south + offset.y,
                     bounds.east + offset.x, bounds.north + offset.y}, cutoff};
                if (!layout.available(footprint)) continue;
                layout.insert(footprint);
                chosen = offset;
                break;
            }
            if (chosen) break;
        }
        if (!chosen) {
            unplaced.push_back(&label);
            continue;
        }
        for (const auto& [glyph, advance] : glyphs) {
            symbols.push_back({static_cast<float>(label.anchor.x), static_cast<float>(label.anchor.y),
                glyph->width * fontScale, glyph->height * fontScale,
                glyph->anchor_x * fontScale + width / 2 - advance - static_cast<float>(chosen->x),
                glyph->anchor_y * fontScale - baseline + static_cast<float>(chosen->y),
                glyph->u0, glyph->v0, glyph->u1, glyph->v1, 0, static_cast<float>(cutoff)});
        }
    }
    return unplaced;
}

bool restorePlaceLabels(EncScene& scene, std::span<OriginalPlaceLabel> originals,
                        std::span<const PlaceLabel* const> unplaced) {
    bool restored = false;
    for (auto& original : originals) {
        const auto& point = original.point;
        if (!std::ranges::any_of(unplaced, [&](const auto* label) {
            return label->text == original.name && insideLabelBounds(label->bounds, {point.x, point.y});
        })) continue;

        if (point.acronym == "NEWOBJ") {
            scene.points.push_back(std::move(original.point));
            original.name.clear();
            restored = true;
            continue;
        }
        const auto stripped = std::ranges::find_if(scene.points, [&](const auto& candidate) {
            return candidate.acronym == point.acronym && candidate.x == point.x && candidate.y == point.y &&
                candidate.attributes.size() + 1 == point.attributes.size() &&
                std::ranges::equal(candidate.attributes, point.attributes | std::views::filter([](const auto& entry) {
                    return entry.first != "OBJNAM";
                }));
        });
        if (stripped != scene.points.end()) {
            stripped->attributes = std::move(original.point.attributes);
            original.name.clear();
            restored = true;
        }
    }
    return restored;
}

} // namespace

struct CatalogueCompiler::Impl {
    Impl(const std::filesystem::path& directory, const std::filesystem::path& catalogue,
         bool offline, ChartPalette palette)
        : engine(load_portrayal_atlas(directory / "portrayal", catalogue, offline, palette)),
          pixels(std::make_shared<const SymbolAtlas>(SymbolAtlas{
              std::move(engine.image.rgba), engine.image.width, engine.image.height, engine.colors.color("NODTA")})) {}

    PortrayalAtlas engine;
    std::shared_ptr<const SymbolAtlas> pixels;
};

CatalogueCompiler::CatalogueCompiler(const std::filesystem::path& cacheDirectory,
                                     const std::filesystem::path& catalogue, bool offline, ChartPalette palette)
    : impl_(std::make_unique<Impl>(cacheDirectory, catalogue, offline, palette)) {}

CatalogueCompiler::~CatalogueCompiler() = default;

std::shared_ptr<const SymbolAtlas> CatalogueCompiler::atlas() const {
    return impl_->pixels;
}

std::string_view CatalogueCompiler::atlasDigest() const {
    return impl_->engine.digest;
}

Chart CatalogueCompiler::compile(const std::filesystem::path& base, const PortrayalSettings& settings,
                                 std::stop_token stop) {
    checkStop(stop);
    auto patterns = read_chart1_patterns(impl_->engine.catalogue, settings);
    patterns.palette = impl_->engine.colors;
    patterns.symbol_atlas = &impl_->engine;
    EncCellLayout layout;
    auto scene = read_enc(base, &layout, &patterns, settings);
    checkStop(stop);
    PlaceLabels places;
    if (!settings.chart_one) {
        places = takePlaceLabels(scene, stop);
        addFogLabels(scene);
    }
    std::vector<SymbolInstance> symbols;
    const auto geometrySize = scene.triangles.size();
    auto stats = portray(scene, impl_->engine, symbols, settings, settings.chart_one);
    auto unplaced = drawPlaceLabels(places.labels, impl_->engine, scene.compilation_scale, symbols, stop);
    while (!unplaced.empty() && restorePlaceLabels(scene, places.originals, unplaced)) {
        // Each retry retires at least one replacement candidate and restores
        // the source name. Already restored captions remain ordinary obstacles.
        std::erase_if(places.labels, [&](const auto& label) {
            return std::ranges::find(unplaced, &label) != unplaced.end();
        });
        scene.triangles.resize(geometrySize);
        symbols.clear();
        stats = portray(scene, impl_->engine, symbols, settings, settings.chart_one);
        unplaced = drawPlaceLabels(places.labels, impl_->engine, scene.compilation_scale, symbols, stop);
    }
    if (!layout.origin) {
        throw std::runtime_error("The catalogue compiler did not establish an ENC projection");
    }
    Chart result;
    result.name = base.stem().string();
    result.usageBand = usageBand(base);
    result.compilationScale = static_cast<std::uint32_t>(std::clamp(
        static_cast<double>(scene.compilation_scale), 1.0, 1'000'000'000.0));
    result.atlas = atlas();
    Tiles tiles(result, *layout.origin, stop);
    Coverage().paint(layout, tiles, result.atlas->background, stop);
    for (std::size_t i = 0; i + 2 < scene.triangles.size(); i += 3) {
        const auto vertex = [&](std::size_t j) {
            const auto& point = scene.triangles[i + j];
            return Vertex{point.x, point.y, 0, 0, point.color};
        };
        tiles.geometry({vertex(0), vertex(1), vertex(2)});
    }
    for (std::size_t i = 0; i + 1 < scene.lines.size(); i += 2) {
        tiles.line(scene.lines[i], scene.lines[i + 1]);
    }
    for (const auto& symbol : symbols) {
        tiles.symbol(symbol);
    }
    tiles.publish(scene.bounds);
    if (result.tiles.empty()) {
        throw std::runtime_error("The S-57 cell has no drawable catalogue features");
    }
    std::clog << result.name << ": S-101 mapped " << stats.mapped_points << " points and "
              << stats.sounding_labels << " soundings (" << stats.unsupported_points << " unsupported points, "
              << stats.rule_errors << " rule errors, " << stats.missing_symbols << " missing symbols)\n";
    return result;
}

} // namespace chart
