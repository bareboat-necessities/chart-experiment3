#include "enc.hpp"

#include <gdal_priv.h>
#include <geos_c.h>
#include <ogrsf_frmts.h>

#include <array>
#include <charconv>
#include <compare>
#include <iostream>
#include <map>
#include <memory>
#include <numbers>
#include <optional>
#include <set>
#include <stdexcept>
#include <string_view>
#include <tuple>
#include <unordered_map>

namespace chart {
namespace {

using Color = std::uint32_t;
using Feature = std::unique_ptr<OGRFeature, decltype(&OGRFeature::DestroyFeature)>;

void checkStop(const std::stop_token& stop) {
    if (stop.stop_requested()) {
        throw std::runtime_error("ENC preprocessing canceled");
    }
}

constexpr Color outside = color(218, 226, 226);
constexpr Color covered = color(231, 237, 236);
constexpr Color landFill = color(235, 217, 153);
constexpr Color landDetail = color(179, 148, 91);
constexpr Color shore = color(64, 81, 86);
constexpr Color depthContour = color(72, 122, 149);
constexpr Color ink = color(25, 46, 56);
constexpr Color deep = color(210, 235, 248);
constexpr Color purple = color(151, 47, 127);
constexpr Color danger = color(146, 44, 103);

std::optional<double> number(const OGRFeature& feature, const char* field) {
    const int index = feature.GetFieldIndex(field);
    if (index < 0 || !feature.IsFieldSetAndNotNull(index)) {
        return std::nullopt;
    }
    const double value = feature.GetFieldAsDouble(index);
    return std::isfinite(value) ? std::optional{value} : std::nullopt;
}

Color depthColor(const OGRFeature& feature) {
    auto depth = number(feature, "DRVAL1");
    if (!depth) {
        return covered;
    }
    if (*depth < 0) {
        return color(151, 203, 180);
    }
    if (*depth < 2) {
        return color(124, 185, 217);
    }
    if (*depth < 5) {
        return color(145, 201, 229);
    }
    if (*depth < 10) {
        return color(163, 211, 235);
    }
    if (*depth < 30) {
        return color(186, 224, 242);
    }
    return deep;
}

enum class Pass : std::uint32_t {
    coverage, depths, dredged, land, structures, contours, shoreline, routes,
    hazards, soundings, labels, aids, hazardSymbols, lights
};

enum class Mark { none, buoy, beacon, light, rock, wreck, obstruction, landmark, restricted };

struct Style {
    Pass pass{Pass::routes};
    Color fill{};
    Color edge{};
    float width{1};
    Mark mark{Mark::none};
    bool details{};
};

bool renderedLayer(std::string_view name) {
    return !name.starts_with("M_") && name != "DSID" && name != "SOUNDG" && !name.starts_with('$');
}

Style styleFor(std::string_view name, const OGRFeature& feature) {
    if (name == "DEPARE") {
        return {Pass::depths, depthColor(feature)};
    }
    if (name == "DRGARE") {
        return {Pass::dredged, depthColor(feature), depthContour};
    }
    if (name == "DEPCNT") {
        const auto depth = number(feature, "VALDCO");
        const bool index = depth && (*depth == 5 || *depth == 10 || *depth == 30 || *depth == 50);
        return {Pass::contours, 0, index ? shore : depthContour, index ? 1.25F : 0.85F};
    }
    if (name.starts_with("BOY") || name == "LITFLT" || name == "LITVES" || name == "MORFAC") {
        return {.mark = Mark::buoy};
    }
    if (name.starts_with("BCN") || name == "DAYMAR") {
        return {.mark = Mark::beacon};
    }
    static const std::unordered_map<std::string_view, Style> styles{
        {"UNSARE", {Pass::depths, outside}},
        {"LNDARE", {Pass::land, landFill}},
        {"COALNE", {Pass::shoreline, 0, shore, 1.25F}},
        {"SLCONS", {Pass::structures, landFill, shore, 1.4F}},
        {"FLODOC", {Pass::structures, landFill, shore}},
        {"PONTON", {Pass::structures, landFill, shore}},
        {"DRYDOC", {Pass::structures, landFill, shore}},
        {"DYKCON", {Pass::structures, landFill, shore}},
        {"DAMCON", {Pass::structures, landFill, shore}},
        {"CAUSWY", {Pass::structures, landFill, shore}},
        {"BRIDGE", {Pass::structures, 0, shore, 2}},
        {"BUAARE", {Pass::structures, color(225, 201, 131), 0, 1, Mark::none, true}},
        {"BUISGL", {Pass::structures, landDetail, landDetail, 1, Mark::none, true}},
        {"LAKARE", {Pass::structures, deep, shore}},
        {"RIVERS", {Pass::structures, deep, shore}},
        {"CANALS", {Pass::structures, deep, shore}},
        {"DOCARE", {Pass::structures, deep, shore}},
        {"LOKBSN", {Pass::structures, deep, shore}},
        {"ROADWY", {Pass::structures, 0, landDetail, 1, Mark::none, true}},
        {"RAILWY", {Pass::structures, 0, landDetail, 1, Mark::none, true}},
        {"LNDMRK", {Pass::structures, landDetail, landDetail, 1, Mark::landmark, true}},
        {"OFSPLF", {Pass::structures, 0, shore, 1, Mark::landmark}},
        {"PILPNT", {.mark = Mark::landmark, .details = true}},
        {"FAIRWY", {Pass::routes, 0, depthContour}},
        {"NAVLNE", {Pass::routes, 0, shore, 1.4F}},
        {"RECTRC", {Pass::routes, 0, shore, 1.4F}},
        {"FERYRT", {Pass::routes, 0, depthContour}},
        {"TSSLPT", {Pass::routes, 0, purple}},
        {"TSSBND", {Pass::routes, 0, purple}},
        {"TSSCRS", {Pass::routes, 0, purple}},
        {"TSSRON", {Pass::routes, 0, purple}},
        {"TSEZNE", {Pass::routes, 0, purple}},
        {"DWRTCL", {Pass::routes, 0, shore}},
        {"DWRTPT", {Pass::routes, 0, depthContour}},
        {"RESARE", {Pass::routes, 0, purple, 1, Mark::restricted}},
        {"ACHARE", {Pass::routes, 0, purple, 1, Mark::restricted}},
        {"CTNARE", {Pass::routes, 0, purple, 1, Mark::restricted}},
        {"SPLARE", {Pass::routes, 0, purple}},
        {"CBLOHD", {Pass::routes, 0, purple, 1, Mark::none, true}},
        {"CBLSUB", {Pass::routes, 0, purple, 1, Mark::none, true}},
        {"PIPOHD", {Pass::routes, 0, purple, 1, Mark::none, true}},
        {"PIPSOL", {Pass::routes, 0, purple, 1, Mark::none, true}},
        {"LIGHTS", {.mark = Mark::light}},
        {"UWTROC", {Pass::hazards, 0, danger, 1.3F, Mark::rock}},
        {"WRECKS", {Pass::hazards, 0, danger, 1.3F, Mark::wreck}},
        {"OBSTRN", {Pass::hazards, 0, danger, 1.3F, Mark::obstruction}},
        {"FOULAR", {Pass::hazards, 0, danger, 1, Mark::obstruction}},
    };
    const auto style = styles.find(name);
    return style == styles.end() ? Style{} : style->second;
}

struct GeosContext {
    GEOSContextHandle_t handle{GEOS_init_r()};

    GeosContext() {
        if (!handle) {
            throw std::runtime_error("Cannot initialize the GEOS geometry engine");
        }
    }
    ~GeosContext() { GEOS_finish_r(handle); }
    GeosContext(const GeosContext&) = delete;
    GeosContext& operator=(const GeosContext&) = delete;
};

struct GeosDeleter {
    GEOSContextHandle_t handle;
    void operator()(GEOSGeometry* geometry) const { GEOSGeom_destroy_r(handle, geometry); }
};
using Shape = std::unique_ptr<GEOSGeometry, GeosDeleter>;

Point referenceCoordinates(GDALDataset& dataset, const std::stop_token& stop) {
    for (int index = -1; index < dataset.GetLayerCount(); ++index) {
        auto* layer = index == -1 ? dataset.GetLayerByName("M_COVR") : dataset.GetLayer(index);
        if (!layer || (index >= 0 && !renderedLayer(layer->GetName()) &&
                       std::string_view(layer->GetName()) != "SOUNDG")) {
            continue;
        }
        layer->ResetReading();
        for (Feature feature(layer->GetNextFeature(), OGRFeature::DestroyFeature); feature;
             feature.reset(layer->GetNextFeature())) {
            checkStop(stop);
            const auto* geometry = feature->GetGeometryRef();
            if (!geometry || geometry->IsEmpty() ||
                (index == -1 && number(*feature, "CATCOV").value_or(1) != 1)) {
                continue;
            }
            OGREnvelope envelope;
            geometry->getEnvelope(&envelope);
            const double longitude = envelope.MaxX - envelope.MinX > 180 ? envelope.MaxX
                : (envelope.MinX + envelope.MaxX) * 0.5;
            const double latitude = (envelope.MinY + envelope.MaxY) * 0.5;
            if (std::isfinite(longitude) && std::isfinite(latitude)) {
                return {longitude, latitude};
            }
        }
    }
    throw std::runtime_error("The S-57 cell contains no geographic geometry");
}

std::uint32_t usageBand(const std::string& name, double intu) {
    if (intu >= 1 && intu <= 6) {
        return static_cast<std::uint32_t>(intu);
    }
    if (name.size() >= 3 && name[2] >= '1' && name[2] <= '6') {
        return static_cast<std::uint32_t>(name[2] - '0');
    }
    return 0;
}

constexpr std::array<double, 7> defaultScales{20'000, 3'000'000, 700'000, 180'000, 45'000, 15'000, 5'000};

class MeshBuilder {
public:
    MeshBuilder(Chart chart, Point reference, std::stop_token stop)
        : chart_(std::move(chart)), stop_(std::move(stop)), longitude_(reference.x),
          projectedPixel_(0.00028 / std::cos(std::clamp(reference.y, -maximumLatitude, maximumLatitude) *
                                          (std::numbers::pi / 180.0))),
          nativePixel_(projectedPixel_ *
              (chart_.compilationScale ? chart_.compilationScale : defaultScales[chart_.usageBand])),
          tileSize_(std::clamp(512 * nativePixel_, 1024.0, 128'000.0)) {}

    void read(std::string_view name, const OGRFeature& feature) {
        const auto* geometry = feature.GetGeometryRef();
        if (!geometry || geometry->IsEmpty()) {
            return;
        }
        if (name == "M_COVR") {
            gatherCoverage(*geometry, number(feature, "CATCOV").value_or(1));
            return;
        }
        const Style style = name == "SOUNDG" ? Style{} : styleFor(name, feature);
        if (name == "SOUNDG" || style.fill || style.edge || style.mark != Mark::none) {
            readGeometry(*geometry, name, feature, style);
        }
    }

    Chart finish() {
        checkStop(stop_);
        if (coverage_) {
            if (excluded_) {
                auto difference = shape(GEOSDifference_r(geos_.handle, coverage_.get(), excluded_.get()));
                if (!difference) {
                    throw std::runtime_error("Cannot combine the S-57 cell's coverage and exclusions");
                }
                coverage_ = std::move(difference);
            }
            fill(coverage_.get(), Pass::coverage, covered, 0);
        }
        drawSoundings();
        chart_.tiles.reserve(tiles_.size());
        for (auto& [key, tile] : tiles_) {
            checkStop(stop_);
            chart_.bounds.merge(tile.bounds);
            chart_.tiles.push_back(std::move(tile));
        }
        if (chart_.tiles.empty()) {
            throw std::runtime_error("The S-57 cell has no supported drawable features");
        }
        if (failedPolygons_) {
            std::clog << chart_.name << ": skipped " << failedPolygons_
                      << " area fills that GEOS could not triangulate\n";
        }
        return std::move(chart_);
    }

private:
    struct TileKey {
        Pass pass;
        float limit;
        int x;
        int y;
        auto operator<=>(const TileKey&) const = default;
    };
    struct Sounding {
        Point point;
        double depth;
        double scaleLimit;
    };

    std::optional<Point> project(double longitude, double latitude) const {
        if (!std::isfinite(longitude) || !std::isfinite(latitude) || std::abs(latitude) > 90) {
            return std::nullopt;
        }
        // Unwrap around a reference within this cell. The renderer can replicate
        // the resulting short projected interval at either side of the dateline.
        return mercator(longitude_ + std::remainder(longitude - longitude_, 360.0), latitude);
    }

    Shape shape(GEOSGeometry* geometry) const {
        return Shape(geometry, GeosDeleter{geos_.handle});
    }

    static float zoomLimit(double metersPerPixel) {
        return static_cast<float>(std::exp2(std::floor(std::log2(metersPerPixel))));
    }

    double scaleLimit(const OGRFeature& feature) const {
        const double denominator = number(feature, "SCAMIN").value_or(0);
        return denominator > 0 ? denominator * projectedPixel_ : std::numeric_limits<double>::infinity();
    }

    float limit(const OGRFeature& feature, double nativeFactor) const {
        return zoomLimit(std::min(nativePixel_ * nativeFactor, scaleLimit(feature)));
    }

    Tile& tileFor(Pass pass, float cutoff, Point center) {
        const int x = static_cast<int>(std::floor(center.x / tileSize_));
        const int y = static_cast<int>(std::floor(center.y / tileSize_));
        auto [entry, created] = tiles_.try_emplace({pass, cutoff, x, y});
        auto& tile = entry->second;
        if (created) {
            tile.origin = {(x + 0.5) * tileSize_, (y + 0.5) * tileSize_};
            tile.order = static_cast<std::uint32_t>(pass);
            tile.maxMetersPerPixel = cutoff;
        }
        return tile;
    }

    static void append(Tile& tile, Point world, Point offset, Color color) {
        tile.bounds.include(world);
        tile.vertices.push_back({static_cast<float>(world.x - tile.origin.x),
                                 static_cast<float>(world.y - tile.origin.y),
                                 static_cast<float>(offset.x), static_cast<float>(offset.y), color});
    }

    static void quad(Tile& tile, Point start, Point end, Point a, Point b, Point c, Point d, Color color) {
        append(tile, start, a, color);
        append(tile, start, b, color);
        append(tile, end, c, color);
        append(tile, start, b, color);
        append(tile, end, d, color);
        append(tile, end, c, color);
    }

    void stroke(Point start, Point end, Pass pass, float cutoff, float width, Color color) {
        const double dx = end.x - start.x;
        const double dy = end.y - start.y;
        const double length = std::hypot(dx, dy);
        if (length < 1e-6) {
            return;
        }
        const int parts = static_cast<int>(std::ceil(length / (2 * tileSize_)));
        const double alongX = dx * width * 0.5 / length;
        const double alongY = dy * width * 0.5 / length;
        const Point a{-alongY - alongX, alongX - alongY};
        const Point b{alongY - alongX, -alongX - alongY};
        const Point c{-alongY + alongX, alongX + alongY};
        const Point d{alongY + alongX, -alongX + alongY};
        Point left = start;
        for (int index = 1; index <= parts; ++index) {
            const Point right{start.x + dx * index / parts, start.y + dy * index / parts};
            auto& tile = tileFor(pass, cutoff, {(left.x + right.x) * 0.5, (left.y + right.y) * 0.5});
            quad(tile, left, right, a, b, c, d, color);
            left = right;
        }
    }

    void line(const OGRLineString& ring, const Style& style, float cutoff) {
        std::optional<Point> previous;
        for (int index = 0; index < ring.getNumPoints(); ++index) {
            const auto point = project(ring.getX(index), ring.getY(index));
            if (previous && point) {
                stroke(*previous, *point, style.pass, cutoff, style.width, style.edge);
            }
            previous = point;
        }
    }

    bool projectRing(OGRPolygon& polygon, const OGRLinearRing& ring) const {
        if (ring.getNumPoints() < 4) {
            return false;
        }
        OGRLinearRing projected;
        for (int index = 0; index < ring.getNumPoints(); ++index) {
            const auto point = project(ring.getX(index), ring.getY(index));
            if (!point) {
                return false;
            }
            projected.addPoint(point->x, point->y);
        }
        projected.closeRings();
        return polygon.addRing(&projected) == OGRERR_NONE;
    }

    Shape projectPolygon(const OGRPolygon& source) const {
        OGRPolygon polygon;
        if (!source.getExteriorRing() || !projectRing(polygon, *source.getExteriorRing())) {
            return shape(nullptr);
        }
        for (int index = 0; index < source.getNumInteriorRings(); ++index) {
            if (!projectRing(polygon, *source.getInteriorRing(index))) {
                return shape(nullptr);
            }
        }
        return shape(polygon.exportToGEOS(geos_.handle));
    }

    void gatherCoverage(const OGRGeometry& geometry, double category) {
        if (wkbFlatten(geometry.getGeometryType()) == wkbMultiPolygon ||
            wkbFlatten(geometry.getGeometryType()) == wkbGeometryCollection) {
            for (const auto* part : *geometry.toGeometryCollection()) {
                gatherCoverage(*part, category);
            }
            return;
        }
        if (wkbFlatten(geometry.getGeometryType()) != wkbPolygon || (category != 1 && category != 2)) {
            return;
        }
        auto area = projectPolygon(*geometry.toPolygon());
        if (area && GEOSisValid_r(geos_.handle, area.get()) != 1) {
            area = shape(GEOSMakeValid_r(geos_.handle, area.get()));
        }
        if (!area) {
            throw std::runtime_error("Cannot read an S-57 coverage polygon");
        }
        auto& combined = category == 1 ? coverage_ : excluded_;
        if (combined) {
            area = shape(GEOSUnion_r(geos_.handle, combined.get(), area.get()));
            if (!area) {
                throw std::runtime_error("Cannot combine S-57 coverage polygons");
            }
        }
        combined = std::move(area);
    }

    void fill(const GEOSGeometry* area, Pass pass, Color color, float cutoff, bool repair = true) {
        if (!area) {
            ++failedPolygons_;
            return;
        }
        const auto ctx = geos_.handle;
        const auto type = GEOSGeomTypeId_r(ctx, area);
        if (type == GEOS_MULTIPOLYGON || type == GEOS_GEOMETRYCOLLECTION) {
            for (int index = 0, count = GEOSGetNumGeometries_r(ctx, area); index < count; ++index) {
                fill(GEOSGetGeometryN_r(ctx, area, index), pass, color, cutoff, repair);
            }
        } else if (type == GEOS_POLYGON) {
            auto triangles = shape(GEOSConstrainedDelaunayTriangulation_r(ctx, area));
            if (triangles) {
                addTriangles(triangles.get(), pass, color, cutoff);
            } else if (repair) {
                auto valid = shape(GEOSMakeValid_r(ctx, area));
                fill(valid.get(), pass, color, cutoff, false);
            } else {
                ++failedPolygons_;
            }
        }
    }

    void addTriangles(const GEOSGeometry* geometry, Pass pass, Color color, float cutoff) {
        const auto ctx = geos_.handle;
        const auto type = GEOSGeomTypeId_r(ctx, geometry);
        if (type == GEOS_POLYGON) {
            const auto* ring = GEOSGetExteriorRing_r(ctx, geometry);
            const auto* coordinates = ring ? GEOSGeom_getCoordSeq_r(ctx, ring) : nullptr;
            unsigned int length{};
            if (!coordinates || !GEOSCoordSeq_getSize_r(ctx, coordinates, &length) || length != 4) {
                return;
            }
            std::array<Point, 3> corners{};
            Point center;
            for (unsigned int index = 0; index < corners.size(); ++index) {
                auto& point = corners[index];
                if (!GEOSCoordSeq_getXY_r(ctx, coordinates, index, &point.x, &point.y)) {
                    return;
                }
                center.x += point.x / 3;
                center.y += point.y / 3;
            }
            auto& tile = tileFor(pass, cutoff, center);
            for (const auto point : corners) {
                append(tile, point, {}, color);
            }
        } else if (type == GEOS_MULTIPOLYGON || type == GEOS_GEOMETRYCOLLECTION) {
            for (int index = 0, count = GEOSGetNumGeometries_r(ctx, geometry); index < count; ++index) {
                if (index % 1024 == 0) {
                    checkStop(stop_);
                }
                addTriangles(GEOSGetGeometryN_r(ctx, geometry, index), pass, color, cutoff);
            }
        }
    }

    static void pixelTriangle(Tile& tile, Point point, Point a, Point b, Point c, Color color) {
        append(tile, point, a, color);
        append(tile, point, b, color);
        append(tile, point, c, color);
    }

    static void pixelBox(Tile& tile, Point point, double x, double y, double w, double h, Color color) {
        quad(tile, point, point, {x, y}, {x, y + h}, {x + w, y}, {x + w, y + h}, color);
    }

    static void pixelStroke(Tile& tile, Point point, Point a, Point b, double width, Color color) {
        const double dx = b.x - a.x;
        const double dy = b.y - a.y;
        const double length = std::hypot(dx, dy);
        const Point perpendicular{-dy * width * 0.5 / length, dx * width * 0.5 / length};
        quad(tile, point, point, {a.x + perpendicular.x, a.y + perpendicular.y},
             {a.x - perpendicular.x, a.y - perpendicular.y},
             {b.x + perpendicular.x, b.y + perpendicular.y},
             {b.x - perpendicular.x, b.y - perpendicular.y}, color);
    }

    static void depthText(Tile& tile, Point point, double depth, double baseline, Color color) {
        if (!std::isfinite(depth) || std::abs(depth) > 12'000) {
            return;
        }
        // Retain the sign and decimetre precision when the feature carries it.
        std::array<char, 16> text{};
        const auto [end, error] = std::to_chars(text.data(), text.data() + text.size(), depth,
                                               std::chars_format::fixed, 1);
        if (error != std::errc{}) {
            return;
        }
        std::string_view label(text.data(), end);
        if (label.ends_with(".0")) {
            label.remove_suffix(2);
        }
        static constexpr std::array<unsigned, 10> segments{
            0b1110111, 0b0100100, 0b1011101, 0b1101101, 0b0101110,
            0b1101011, 0b1111011, 0b0100101, 0b1111111, 0b1101111,
        };
        double x = -(static_cast<double>(label.size()) * 5.5 - 1.5) * 0.5;
        for (const char digit : label) {
            if (digit == '.') {
                pixelBox(tile, point, x + 1.3, baseline, 1.3, 1.3, color);
            } else {
                const unsigned mask = digit == '-' ? 0b0001000 : segments[static_cast<unsigned>(digit - '0')];
                const auto segment = [&](int index, double left, double bottom, double width, double height) {
                    if (mask & (1U << index)) {
                        pixelBox(tile, point, x + left, baseline + bottom, width, height, color);
                    }
                };
                segment(0, 0.25, 6.9, 3.5, 1.05);
                segment(1, 0, 4.3, 1.05, 3.1);
                segment(2, 2.95, 4.3, 1.05, 3.1);
                segment(3, 0.25, 3.45, 3.5, 1.05);
                segment(4, 0, 0.55, 1.05, 3.45);
                segment(5, 2.95, 0.55, 1.05, 3.45);
                segment(6, 0.25, 0, 3.5, 1.05);
            }
            x += 5.5;
        }
    }

    void drawSoundings() {
        // Keep every sounding for close inspection. At smaller scales let the
        // shallowest charted sounding in a screen-sized grid square appear first.
        std::ranges::sort(soundings_, [](const Sounding& a, const Sounding& b) {
            return std::tie(a.depth, a.point.x, a.point.y) < std::tie(b.depth, b.point.x, b.point.y);
        });
        static constexpr std::array<double, 5> factors{1.6, 0.8, 0.4, 0.2, 0.1};
        std::array<std::set<std::pair<int, int>>, factors.size()> occupied;
        for (const auto& sounding : soundings_) {
            checkStop(stop_);
            float cutoff = zoomLimit(std::min(sounding.scaleLimit, nativePixel_ * 0.05));
            bool placed = false;
            for (std::size_t index = 0; index < factors.size(); ++index) {
                const double mpp = nativePixel_ * factors[index];
                if (mpp > sounding.scaleLimit) {
                    continue;
                }
                const double step = mpp * 27;
                const auto x = static_cast<int>(std::floor(sounding.point.x / step));
                const auto y = static_cast<int>(std::floor(sounding.point.y / step));
                const bool free = occupied[index].emplace(x, y).second;
                if (free && !placed) {
                    cutoff = zoomLimit(mpp);
                    placed = true;
                }
            }
            auto& tile = tileFor(Pass::soundings, cutoff, sounding.point);
            depthText(tile, sounding.point, sounding.depth, -3.5, ink);
        }
    }

    static std::array<Color, 2> aidColors(const OGRFeature& feature) {
        static constexpr std::array<Color, 14> colors{
            ink, color(248, 245, 223), ink, color(189, 40, 55), color(16, 119, 79),
            color(38, 95, 162), color(234, 177, 23), color(132, 129, 107),
            color(118, 79, 51), color(219, 117, 51), color(140, 117, 143),
            color(219, 99, 139), color(137, 67, 142), color(233, 223, 152),
        };
        const int index = feature.GetFieldIndex("COLOUR");
        if (index < 0 || !feature.IsFieldSetAndNotNull(index)) {
            return {ink, ink};
        }
        const auto values = feature.GetFieldAsStringList(index);
        const auto decode = [](const char* value) {
            const std::string_view text(value);
            unsigned code{};
            const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), code);
            return error == std::errc{} && end == text.data() + text.size() && code < colors.size()
                ? colors[code] : ink;
        };
        if (!values || !values[0]) {
            return {ink, ink};
        }
        const Color primary = decode(values[0]);
        return {primary, values[1] ? decode(values[1]) : primary};
    }

    void drawAid(Tile& tile, Point point, const OGRFeature& feature, Mark mark) {
        const auto [tint, stripe] = aidColors(feature);
        const double base = 5;
        const double tip = 11;
        const auto shape = number(feature, mark == Mark::buoy ? "BOYSHP" : "BCNSHP");
        pixelStroke(tile, point, {0, 0}, {0, base}, 1.2, ink);
        if (mark == Mark::buoy && shape == 1) {
            pixelTriangle(tile, point, {-4.4, base}, {4.4, base}, {0, tip}, ink);
            pixelTriangle(tile, point, {-2.5, base + 0.9}, {2.5, base + 0.9}, {0, tip - 1.9}, tint);
        } else {
            const double height = mark == Mark::beacon ? 7.5 : 6;
            pixelBox(tile, point, -3.5, base, 7, height, ink);
            pixelBox(tile, point, -2.45, base + 1, 4.9, height - 2, tint);
            if (stripe != tint) {
                pixelBox(tile, point, -2.45, base + 1, 4.9, (height - 2) * 0.5, stripe);
            }
        }
        pixelBox(tile, point, -1, -1, 2, 2, ink);
    }

    void drawMark(Point point, Mark mark, const OGRFeature& feature) {
        const bool hazardous = mark == Mark::rock || mark == Mark::wreck || mark == Mark::obstruction;
        const Pass pass = hazardous ? Pass::hazardSymbols : mark == Mark::light ? Pass::lights : Pass::aids;
        auto& tile = tileFor(pass, limit(feature, hazardous || mark == Mark::light ? 4 : 3), point);
        switch (mark) {
        case Mark::buoy:
        case Mark::beacon:
            drawAid(tile, point, feature, mark);
            break;
        case Mark::light: {
            constexpr Color halo = color(207, 122, 30);
            pixelTriangle(tile, point, {0, 1}, {8, -1}, {3.5, -8}, halo);
            pixelBox(tile, point, -1.25, -1.25, 2.5, 2.5, ink);
            break;
        }
        case Mark::wreck:
            pixelStroke(tile, point, {-5, 2}, {-3, -2}, 1.6, danger);
            pixelStroke(tile, point, {-3, -2}, {3, -2}, 1.6, danger);
            pixelStroke(tile, point, {3, -2}, {5, 2}, 1.6, danger);
            pixelStroke(tile, point, {-3, 4}, {1, -1}, 1.4, danger);
            break;
        case Mark::rock:
            pixelStroke(tile, point, {-3.4, -3.4}, {3.4, 3.4}, 1.6, danger);
            pixelStroke(tile, point, {-3.4, 3.4}, {3.4, -3.4}, 1.6, danger);
            pixelBox(tile, point, -1, -1, 2, 2, ink);
            break;
        case Mark::obstruction:
            pixelTriangle(tile, point, {-4, 0}, {0, 5}, {4, 0}, danger);
            pixelTriangle(tile, point, {-4, 0}, {0, -5}, {4, 0}, danger);
            pixelBox(tile, point, -1, -2, 2, 4, covered);
            break;
        case Mark::landmark:
            pixelTriangle(tile, point, {-3.5, -2.5}, {0, 4}, {3.5, -2.5}, ink);
            break;
        case Mark::restricted:
            pixelStroke(tile, point, {-4, 0}, {4, 0}, 1.2, purple);
            pixelStroke(tile, point, {0, -4}, {0, 4}, 1.2, purple);
            pixelStroke(tile, point, {-3, -3}, {3, 3}, 1, purple);
            pixelStroke(tile, point, {-3, 3}, {3, -3}, 1, purple);
            break;
        case Mark::none:
            return;
        }
        if (hazardous) {
            if (const auto depth = hazardDepth(feature)) {
                auto& label = tileFor(Pass::hazardSymbols, limit(feature, 1.5), point);
                depthText(label, point, *depth, -14, danger);
            }
        }
    }

    static std::optional<double> hazardDepth(const OGRFeature& feature) {
        const int index = feature.GetFieldIndex("QUASOU");
        if (index >= 0 && feature.IsFieldSetAndNotNull(index)) {
            const auto qualities = feature.GetFieldAsStringList(index);
            for (auto value = qualities; value && *value; ++value) {
                const std::string_view code(*value);
                if (code == "2" || code == "5") {
                    return std::nullopt;
                }
            }
        }
        return number(feature, "VALSOU");
    }

    void drawDepthContourLabel(const OGRLineString& line, const OGRFeature& feature) {
        const auto contour = number(feature, "VALDCO");
        if (!contour || line.getNumPoints() < 10 || *contour <= 0 ||
            (std::fmod(*contour, 5.0) != 0 && *contour != 2)) {
            return;
        }
        const int middle = line.getNumPoints() / 2;
        const auto a = project(line.getX(middle - 4), line.getY(middle - 4));
        const auto b = project(line.getX(middle + 4), line.getY(middle + 4));
        const auto point = project(line.getX(middle), line.getY(middle));
        if (point && a && b && std::hypot(a->x - b->x, a->y - b->y) > 17 * nativePixel_) {
            auto& tile = tileFor(Pass::labels, limit(feature, 1.8), *point);
            depthText(tile, *point, *contour, 3, ink);
        }
    }

    void drawArea(const OGRPolygon& polygon, const OGRFeature& feature, const Style& style) {
        const float cutoff = style.details ? limit(feature, 2) : 0;
        auto area = style.fill || style.mark != Mark::none ? projectPolygon(polygon) : shape(nullptr);
        if (style.fill) {
            fill(area.get(), style.pass, style.fill, cutoff);
        }
        if (style.edge) {
            if (const auto* exterior = polygon.getExteriorRing()) {
                line(*exterior, style, cutoff);
            }
            for (int index = 0; index < polygon.getNumInteriorRings(); ++index) {
                line(*polygon.getInteriorRing(index), style, cutoff);
            }
        }
        if (area && style.mark != Mark::none) {
            auto location = shape(GEOSPointOnSurface_r(geos_.handle, area.get()));
            Point point;
            if (location && GEOSGeomGetX_r(geos_.handle, location.get(), &point.x) &&
                GEOSGeomGetY_r(geos_.handle, location.get(), &point.y)) {
                drawMark(point, style.mark, feature);
            }
        }
    }

    void readGeometry(const OGRGeometry& geometry, std::string_view name,
                      const OGRFeature& feature, const Style& style) {
        switch (wkbFlatten(geometry.getGeometryType())) {
        case wkbPoint: {
            const auto& ogrPoint = *geometry.toPoint();
            const auto point = project(ogrPoint.getX(), ogrPoint.getY());
            if (point && name == "SOUNDG") {
                const auto depth = number(feature, "DEPTH").value_or(ogrPoint.Is3D() ? ogrPoint.getZ() :
                    std::numeric_limits<double>::quiet_NaN());
                if (std::isfinite(depth) && std::abs(depth) <= 12'000) {
                    soundings_.push_back({*point, depth, scaleLimit(feature)});
                }
            } else if (point && style.mark != Mark::none) {
                drawMark(*point, style.mark, feature);
            }
            break;
        }
        case wkbLineString: {
            const auto& path = *geometry.toLineString();
            if (style.edge) {
                line(path, style, style.details ? limit(feature, 2) : 0);
            }
            if (name == "DEPCNT") {
                drawDepthContourLabel(path, feature);
            } else if (style.mark != Mark::none && path.getNumPoints() > 0) {
                const int middle = path.getNumPoints() / 2;
                if (const auto point = project(path.getX(middle), path.getY(middle))) {
                    drawMark(*point, style.mark, feature);
                }
            }
            break;
        }
        case wkbPolygon:
            drawArea(*geometry.toPolygon(), feature, style);
            break;
        case wkbMultiLineString:
        case wkbMultiPoint:
        case wkbMultiPolygon:
        case wkbGeometryCollection:
            for (const auto* part : *geometry.toGeometryCollection()) {
                readGeometry(*part, name, feature, style);
            }
            break;
        default:
            break;
        }
    }

    Chart chart_;
    std::stop_token stop_;
    GeosContext geos_;
    const double longitude_;
    const double projectedPixel_;
    const double nativePixel_;
    const double tileSize_;
    Shape coverage_{nullptr, GeosDeleter{geos_.handle}};
    Shape excluded_{nullptr, GeosDeleter{geos_.handle}};
    std::map<TileKey, Tile> tiles_;
    std::vector<Sounding> soundings_;
    std::size_t failedPolygons_{};
};

} // namespace

Chart compileEnc(const std::filesystem::path& baseCell, std::stop_token stop) {
    checkStop(stop);
    static const bool registered = [] { GDALAllRegister(); return true; }();
    (void)registered;
    const char* const drivers[] = {"S57", nullptr};
    const char* const options[] = {
        "UPDATES=APPLY", "SPLIT_MULTIPOINT=ON", "ADD_SOUNDG_DEPTH=ON", "RECODE_BY_DSSI=ON", nullptr,
    };
    std::unique_ptr<GDALDataset, decltype(&GDALClose)> dataset(
        static_cast<GDALDataset*>(GDALOpenEx(baseCell.c_str(), GDAL_OF_VECTOR | GDAL_OF_VERBOSE_ERROR,
                                            drivers, options, nullptr)), GDALClose);
    if (!dataset) {
        throw std::runtime_error("Cannot open S-57 base cell " + baseCell.string() + ": " + CPLGetLastErrorMsg());
    }
    Chart chart;
    chart.name = baseCell.stem().string();
    chart.usageBand = usageBand(chart.name, 0);
    if (auto* metadata = dataset->GetLayerByName("DSID")) {
        const Feature feature(metadata->GetNextFeature(), OGRFeature::DestroyFeature);
        if (feature) {
            chart.usageBand = usageBand(chart.name, number(*feature, "DSID_INTU").value_or(0));
            const double scale = number(*feature, "DSPM_CSCL").value_or(0);
            if (scale >= 1 && scale <= std::numeric_limits<std::uint32_t>::max()) {
                chart.compilationScale = static_cast<std::uint32_t>(scale);
            }
        }
    }
    MeshBuilder builder(std::move(chart), referenceCoordinates(*dataset, stop), stop);
    for (int index = 0; index < dataset->GetLayerCount(); ++index) {
        auto* layer = dataset->GetLayer(index);
        if (!layer) {
            continue;
        }
        const std::string_view name = layer->GetName();
        if (!renderedLayer(name) && name != "M_COVR" && name != "SOUNDG") {
            continue;
        }
        layer->ResetReading();
        for (Feature feature(layer->GetNextFeature(), OGRFeature::DestroyFeature); feature;
             feature.reset(layer->GetNextFeature())) {
            checkStop(stop);
            builder.read(name, *feature);
        }
    }
    return builder.finish();
}

} // namespace chart
