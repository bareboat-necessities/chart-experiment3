#include "enc.hpp"
#include "enc_text.hpp"

#include <gdal_priv.h>
#include <geos_c.h>
#include <ogrsf_frmts.h>

#include <array>
#include <charconv>
#include <compare>
#include <initializer_list>
#include <iostream>
#include <map>
#include <memory>
#include <numbers>
#include <numeric>
#include <optional>
#include <span>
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
constexpr Color landFill = color(206, 197, 138);
constexpr Color landDetail = color(176, 158, 86);
constexpr Color dockFill = color(167, 181, 178);
constexpr Color shore = color(97, 104, 102);
constexpr Color depthContour = color(106, 139, 164);
constexpr Color ink = color(25, 46, 56);
constexpr Color deep = color(158, 206, 252);
constexpr Color routeBoundary = color(116, 133, 147);
constexpr Color regulation = color(186, 93, 196);
constexpr Color purple = color(151, 47, 127);
constexpr Color danger = color(146, 44, 103);
constexpr double shallowContour = 2.0;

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
        return color(120, 183, 150);
    }
    if (*depth < shallowContour) {
        return color(130, 189, 255);
    }
    return deep;
}

enum class Pass : std::uint32_t {
    coverage, depths, dredged, land, structures, contours, shoreline, routes,
    hazards, soundings, labels, aids, hazardSymbols, lights
};

enum class Mark {
    none, buoy, beacon, light, rock, wreck, obstruction, landmark, restricted,
    topmark, daymark, mooring, anchor, berth, pilot, fogSignal, radarBeacon,
    lightFloat, lightVessel
};

enum class LinePattern { solid, dashed, dotted, dashDot };

struct Style {
    Pass pass{Pass::routes};
    Color fill{};
    Color edge{};
    float width{1};
    Mark mark{Mark::none};
    bool details{};
    LinePattern pattern{LinePattern::solid};
};

bool renderedLayer(std::string_view name) {
    return !name.starts_with("M_") && name != "DSID" && name != "SOUNDG" && !name.starts_with('$');
}

Style styleFor(std::string_view name, const OGRFeature& feature) {
    if (name == "DEPARE") {
        return {Pass::depths, depthColor(feature)};
    }
    if (name == "DRGARE") {
        return {Pass::dredged, depthColor(feature), depthContour, 1.0F, Mark::none, false, LinePattern::dashed};
    }
    if (name == "DEPCNT") {
        const auto depth = number(feature, "VALDCO");
        const bool shallow = depth == shallowContour;
        return {Pass::contours, 0, shallow ? shore : depthContour, shallow ? 1.15F : 0.85F};
    }
    if (name == "SLCONS") {
        const auto condition = number(feature, "CONDTN");
        const auto water = number(feature, "WATLEV");
        const auto category = number(feature, "CATSLC");
        const bool submerged = water && (*water == 3 || *water == 4);
        const bool awash = water && *water == 5;
        const bool incomplete = condition && (*condition == 1 || *condition == 2 || *condition == 5);
        const bool wharf = category && (*category == 6 || *category == 15 || *category == 16);
        const bool pier = category && (*category == 4 || *category == 5 || *category == 6 ||
                                      *category == 15 || *category == 16 || *category == 22);
        Color fill = pier ? dockFill : landFill;
        if (submerged || awash) {
            fill = color(152, 182, 203);
        }
        const auto pattern = awash ? LinePattern::dotted :
            submerged || incomplete ? LinePattern::dashed : LinePattern::solid;
        const float width = incomplete ? 1.0F : wharf && !submerged && !awash ? 3.0F : 1.6F;
        return {Pass::structures, fill, shore, width, Mark::none, false, pattern};
    }
    if (name.starts_with("BOY")) {
        return {.mark = Mark::buoy};
    }
    if (name.starts_with("BCN")) {
        return {.mark = Mark::beacon};
    }
    static const std::unordered_map<std::string_view, Style> styles{
        {"UNSARE", {Pass::depths, outside}},
        {"LNDARE", {Pass::land, landFill}},
        {"COALNE", {Pass::shoreline, 0, shore, 1.25F}},
        {"FLODOC", {Pass::structures, dockFill, shore, 1.5F}},
        {"PONTON", {Pass::structures, dockFill, shore, 1.5F, Mark::none, true}},
        {"DRYDOC", {Pass::structures, dockFill, shore, 1.5F}},
        {"DYKCON", {Pass::structures, landFill, shore}},
        {"DAMCON", {Pass::structures, landFill, shore}},
        {"CAUSWY", {Pass::structures, landFill, shore}},
        {"BRIDGE", {Pass::structures, 0, shore, 2.6F}},
        {"GATCON", {Pass::structures, dockFill, shore, 1.4F}},
        {"FORSTC", {Pass::structures, landDetail, shore, 1.2F, Mark::none, true}},
        {"HULKES", {Pass::structures, dockFill, shore, 1.2F}},
        {"SILTNK", {Pass::structures, landDetail, shore, 1.0F, Mark::none, true}},
        {"CONVYR", {Pass::structures, 0, shore, 1.2F, Mark::none, true}},
        {"TUNNEL", {Pass::structures, 0, routeBoundary, 1.1F, Mark::none, true, LinePattern::dashed}},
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
        {"PILPNT", {.mark = Mark::pilot, .details = true}},
        {"FAIRWY", {Pass::routes, 0, routeBoundary, 1.2F, Mark::none, true, LinePattern::dashed}},
        {"NAVLNE", {Pass::routes, 0, shore, 1.4F, Mark::none, true, LinePattern::dashDot}},
        {"RECTRC", {Pass::routes, 0, shore, 1.4F, Mark::none, true, LinePattern::dashDot}},
        {"FERYRT", {Pass::routes, 0, routeBoundary, 1.2F, Mark::none, true, LinePattern::dotted}},
        {"TSSLPT", {Pass::routes, 0, purple}},
        {"TSSBND", {Pass::routes, 0, regulation, 1.3F, Mark::none, false, LinePattern::dashed}},
        {"TSSCRS", {Pass::routes, 0, purple}},
        {"TSSRON", {Pass::routes, 0, purple}},
        {"TSEZNE", {Pass::routes, 0, purple}},
        {"DWRTCL", {Pass::routes, 0, shore, 1.2F, Mark::none, false, LinePattern::dashDot}},
        {"DWRTPT", {Pass::routes, 0, routeBoundary, 1.2F, Mark::none, false, LinePattern::dashed}},
        {"RESARE", {Pass::routes, 0, regulation, 1.25F, Mark::restricted, true, LinePattern::dashDot}},
        {"ACHARE", {Pass::routes, 0, regulation, 1.25F, Mark::restricted, true, LinePattern::dashed}},
        {"CTNARE", {Pass::routes, 0, regulation, 1.1F, Mark::restricted, true, LinePattern::dashed}},
        {"SPLARE", {Pass::routes, 0, regulation, 1.1F, Mark::none, true, LinePattern::dotted}},
        {"AIRARE", {Pass::routes, 0, regulation, 1.1F, Mark::none, true, LinePattern::dashDot}},
        {"DMPGRD", {Pass::routes, 0, regulation, 1.1F, Mark::none, true, LinePattern::dashed}},
        {"EXEZNE", {Pass::routes, 0, regulation, 1.1F, Mark::none, true, LinePattern::dashed}},
        {"PRCARE", {Pass::routes, 0, regulation, 1.1F, Mark::none, true, LinePattern::dashed}},
        {"CBLARE", {Pass::routes, 0, regulation, 1.1F, Mark::none, true, LinePattern::dashDot}},
        {"CBLOHD", {Pass::routes, 0, regulation, 1.1F, Mark::none, true, LinePattern::dashed}},
        {"CBLSUB", {Pass::routes, 0, regulation, 1.1F, Mark::none, true, LinePattern::dotted}},
        {"PIPARE", {Pass::routes, 0, regulation, 1.1F, Mark::none, true, LinePattern::dashDot}},
        {"PIPOHD", {Pass::routes, 0, regulation, 1.1F, Mark::none, true, LinePattern::dashed}},
        {"PIPSOL", {Pass::routes, 0, regulation, 1.1F, Mark::none, true, LinePattern::dotted}},
        {"LIGHTS", {.mark = Mark::light}},
        {"LITFLT", {.mark = Mark::lightFloat}},
        {"LITVES", {.mark = Mark::lightVessel}},
        {"TOPMAR", {.mark = Mark::topmark}},
        {"DAYMAR", {.mark = Mark::daymark}},
        {"MORFAC", {.mark = Mark::mooring}},
        {"ACHBRT", {Pass::routes, 0, regulation, 1.1F, Mark::anchor, true, LinePattern::dashed}},
        {"BERTHS", {Pass::structures, 0, shore, 1.3F, Mark::berth, true}},
        {"FOGSIG", {.mark = Mark::fogSignal}},
        {"RTPBCN", {.mark = Mark::radarBeacon}},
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
        if (name != "SOUNDG") {
            readLabel(name, *geometry, feature);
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
        drawLabels();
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
    struct LabelCandidate {
        Point point;
        EncLabel label;
        double cutoff{};
        bool placed{};
    };

    std::optional<Point> labelAnchor(const OGRGeometry& geometry) {
        switch (wkbFlatten(geometry.getGeometryType())) {
        case wkbPoint: {
            const auto* point = geometry.toPoint();
            return project(point->getX(), point->getY());
        }
        case wkbLineString: {
            const auto* line = geometry.toLineString();
            if (line->getNumPoints() == 0) {
                return std::nullopt;
            }
            auto previous = project(line->getX(0), line->getY(0));
            auto anchor = previous;
            double longest = 0.0;
            for (int index = 1; index < line->getNumPoints(); ++index) {
                const auto next = project(line->getX(index), line->getY(index));
                if (previous && next) {
                    const auto length = std::hypot(next->x - previous->x, next->y - previous->y);
                    if (length > longest) {
                        anchor = Point{(next->x + previous->x) * 0.5, (next->y + previous->y) * 0.5};
                        longest = length;
                    }
                }
                previous = next;
            }
            return anchor;
        }
        case wkbPolygon: {
            auto polygon = projectPolygon(*geometry.toPolygon());
            if (polygon) {
                auto center = shape(GEOSPointOnSurface_r(geos_.handle, polygon.get()));
                Point point;
                if (center && GEOSGeomGetX_r(geos_.handle, center.get(), &point.x) &&
                    GEOSGeomGetY_r(geos_.handle, center.get(), &point.y)) {
                    return point;
                }
            }
            return std::nullopt;
        }
        case wkbMultiLineString:
        case wkbMultiPolygon:
        case wkbMultiPoint:
        case wkbGeometryCollection:
            for (const auto* part : *geometry.toGeometryCollection()) {
                if (!part->IsEmpty()) {
                    if (auto point = labelAnchor(*part)) {
                        return point;
                    }
                }
            }
            return std::nullopt;
        default:
            return std::nullopt;
        }
    }

    void readLabel(std::string_view name, const OGRGeometry& geometry, const OGRFeature& feature) {
        auto label = encLabel(name, feature);
        if (!label) {
            return;
        }
        auto point = labelAnchor(geometry);
        if (point) {
            const double scamin = number(feature, "SCAMIN").value_or(0);
            const double naturalLimit = nativePixel_ * label->scaleFactor;
            const auto cutoff = scamin > 0 ? std::min(naturalLimit, scamin * projectedPixel_) : naturalLimit;
            labels_.push_back({*point, std::move(*label), cutoff, false});
        }
    }

    void drawLabels() {
        std::ranges::stable_sort(labels_, {}, [](const auto& candidate) { return candidate.label.priority; });
        constexpr std::array factors{2.0, 1.25, 0.8, 0.5, 0.32, 0.2, 0.12, 0.07};
        constexpr double besideOffset = -16.0;

        for (double factor : factors) {
            const double scale = std::max(0.025, factor * nativePixel_);
            const double gridSize = scale * 96;
            using Cell = std::pair<std::int64_t, std::int64_t>;
            std::map<Cell, std::vector<Bounds>> occupied;
            auto reserve = [&](const LabelCandidate& candidate) {
                const auto newline = candidate.label.text.find('\n');
                const auto glyphs = newline == std::string::npos ? candidate.label.text.size() :
                    std::max(newline, candidate.label.text.size() - newline - 1);
                const double halfWidth = std::clamp(4.0 * static_cast<double>(glyphs) + 3, 9.0, 77.0) * scale;
                const double halfHeight = (newline == std::string::npos ? 8.0 : 15.0) * scale;
                const double centerY = candidate.point.y + (candidate.label.besideMark ? besideOffset * scale : 0.0);
                const Bounds area{candidate.point.x - halfWidth, centerY - halfHeight,
                                  candidate.point.x + halfWidth, centerY + halfHeight};
                const auto column = [gridSize](double value) { return static_cast<std::int64_t>(std::floor(value / gridSize)); };
                const auto west = column(area.west);
                const auto east = column(area.east);
                const auto south = column(area.south);
                const auto north = column(area.north);
                if (!candidate.placed) {
                    for (auto y = south; y <= north; ++y) {
                        for (auto x = west; x <= east; ++x) {
                            const auto existing = occupied.find({x, y});
                            if (existing != occupied.end() &&
                                std::ranges::any_of(existing->second, [&](Bounds other) { return area.intersects(other); })) {
                                return false;
                            }
                        }
                    }
                }
                for (auto y = south; y <= north; ++y) {
                    for (auto x = west; x <= east; ++x) {
                        occupied[{x, y}].push_back(area);
                    }
                }
                return true;
            };

            for (const auto& candidate : labels_) {
                if (candidate.placed) {
                    reserve(candidate);
                }
            }
            for (auto& candidate : labels_) {
                checkStop(stop_);
                if (candidate.placed || candidate.cutoff < scale || !reserve(candidate)) {
                    continue;
                }
                candidate.placed = true;
                auto& tile = tileFor(Pass::labels, static_cast<float>(scale), candidate.point);
                for (const auto& [x, y, length, alpha] : rasterizeEncLabel(candidate.label.text)) {
                    const double top = y + (candidate.label.besideMark ? besideOffset : 0.0);
                    const double left = x;
                    const double right = x + length;
                    const Color text = (ink & 0x00FFFFFFU) | (static_cast<Color>(alpha) << 24U);
                    quad(tile, candidate.point, candidate.point, {left, top}, {left, top - 1},
                         {right, top}, {right, top - 1}, text);
                }
            }
        }
    }

    struct TileKey {
        Pass pass;
        float limit;
        int x;
        int y;
        auto operator<=>(const TileKey&) const = default;
    };
    struct Sounding {
        Point point;
        std::optional<double> depth;
        double scaleLimit;
        bool uncertain;
        bool swept;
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

    static std::span<const double> dashPattern(LinePattern pattern) {
        static constexpr std::array dashed{5.0, 3.8};
        static constexpr std::array dotted{1.0, 3.5};
        static constexpr std::array dashDot{5.4, 3.0, 1.0, 3.0};
        switch (pattern) {
        case LinePattern::dashed: return dashed;
        case LinePattern::dotted: return dotted;
        case LinePattern::dashDot: return dashDot;
        case LinePattern::solid: return {};
        }
        return {};
    }

    void patternedLine(const OGRLineString& ring, const Style& style, float cutoff,
                       std::span<const double> pattern) {
        struct Segment {
            Point start;
            Point end;
            double length;
        };
        constexpr double minimumLength = 1e-6;
        std::vector<Segment> segments;
        segments.reserve(static_cast<std::size_t>(ring.getNumPoints()));
        double total = 0;
        std::optional<Point> previous;
        for (int index = 0; index < ring.getNumPoints(); ++index) {
            const auto point = project(ring.getX(index), ring.getY(index));
            if (previous && point) {
                const double length = std::hypot(point->x - previous->x, point->y - previous->y);
                if (length > minimumLength) {
                    segments.push_back({*previous, *point, length});
                    total += length;
                }
            }
            previous = point;
        }
        if (segments.empty()) {
            return;
        }

        // Convert the pattern at the cell's native scale. Long regulatory
        // boundaries can span hundreds of miles, so cap the number of repeats.
        constexpr double maxRepeats = 256;
        const auto repeat = std::accumulate(pattern.begin(), pattern.end(), 0.0);
        const double scale = std::max(nativePixel_, total / (maxRepeats * repeat));
        std::size_t index = 0;
        double remaining = pattern[index] * scale;
        for (const auto& segment : segments) {
            const auto at = [&](double distance) {
                const double fraction = distance / segment.length;
                return Point{std::lerp(segment.start.x, segment.end.x, fraction),
                             std::lerp(segment.start.y, segment.end.y, fraction)};
            };
            for (double distance = 0; distance + minimumLength < segment.length;) {
                const double step = std::min(remaining, segment.length - distance);
                if (index % 2 == 0 && step > minimumLength) {
                    stroke(at(distance), at(distance + step), style.pass, cutoff, style.width, style.edge);
                }
                distance += step;
                remaining -= step;
                if (remaining <= minimumLength) {
                    index = (index + 1) % pattern.size();
                    remaining = pattern[index] * scale;
                }
            }
        }
    }

    void line(const OGRLineString& ring, const Style& style, float cutoff) {
        if (const auto pattern = dashPattern(style.pattern); !pattern.empty()) {
            patternedLine(ring, style, cutoff, pattern);
            return;
        }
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

    static void depthDigit(Tile& tile, Point point, unsigned digit, Point offset, double scale, Color color) {
        // Stroke paths use a four-by-eight design grid. Unlike seven-segment
        // numerals, rounded edges and distinct digit shapes read at chart size.
        static constexpr Point zero[]{{2, 0}, {0.6, 0.5}, {0, 2}, {0, 6},
                                      {0.6, 7.5}, {2, 8}, {3.4, 7.5}, {4, 6},
                                      {4, 2}, {3.4, 0.5}, {2, 0}};
        static constexpr Point one[]{{0.65, 6.5}, {2.45, 8}, {2.45, 0}};
        static constexpr Point two[]{{0, 6.1}, {0.55, 7.5}, {2, 8}, {3.45, 7.5}, {4, 6.1},
                                     {3.5, 4.9}, {0, 0}, {4, 0}};
        static constexpr Point three[]{{0, 7.1}, {1.15, 8}, {2.85, 8}, {4, 7}, {4, 6},
                                       {2.85, 4.45}, {1.35, 4.45}, {2.85, 4.45},
                                       {4, 3.05}, {4, 1.2}, {2.85, 0}, {1.15, 0}, {0, 0.8}};
        static constexpr Point four[]{{3.2, 0}, {3.2, 8}, {0, 2.5}, {4.25, 2.5}};
        static constexpr Point five[]{{4, 8}, {0.5, 8}, {0, 4.6}, {2.7, 4.9}, {4, 3.65},
                                      {4, 1.6}, {2.8, 0.1}, {1.2, 0}, {0, 0.85}};
        static constexpr Point six[]{{3.55, 7.65}, {2, 8}, {0.6, 6.85}, {0, 4.65},
                                     {0, 1.7}, {0.75, 0.35}, {2, 0}, {3.4, 0.6},
                                     {4, 2}, {3.6, 3.7}, {2.3, 4.4}, {0.1, 3.8}};
        static constexpr Point seven[]{{0, 8}, {4, 8}, {1.4, 0}};
        static constexpr Point eight[]{{2, 4.15}, {0.55, 5.05}, {0.15, 6.35}, {0.7, 7.55},
                                       {2, 8}, {3.4, 7.55}, {3.85, 6.35}, {3.45, 5.05},
                                       {2, 4.15}, {0.45, 3.25}, {0, 1.75}, {0.65, 0.45},
                                       {2, 0}, {3.4, 0.45}, {4, 1.75}, {3.55, 3.25}, {2, 4.15}};
        static constexpr Point nine[]{{0.35, 0.35}, {2.05, 0}, {3.45, 1.25}, {4, 3.5},
                                      {4, 6.45}, {3.35, 7.7}, {2, 8}, {0.55, 7.45},
                                      {0, 6.1}, {0.4, 4.4}, {1.7, 3.7}, {3.95, 4.2}};
        static constexpr std::array<std::span<const Point>, 10> digits{
            zero, one, two, three, four, five, six, seven, eight, nine,
        };
        const auto transform = [&](Point p) {
            return Point{offset.x + (p.x + 0.055 * p.y) * scale, offset.y + p.y * 1.2 * scale};
        };
        const auto path = digits[digit];
        for (std::size_t i = 1; i < path.size(); ++i) {
            pixelStroke(tile, point, transform(path[i - 1]), transform(path[i]),
                        std::max(0.88, 1.15 * scale), color);
        }
    }

    static double depthText(Tile& tile, Point point, double depth, double baseline, Color color) {
        if (!std::isfinite(depth) || std::abs(depth) > 12'000) {
            return 0;
        }
        const int precision = depth < 31 ? 10 : 1;
        // Truncate toward the shoaler value. nextafter protects exact
        // decimal values from binary representation error.
        const auto scaled = static_cast<int>(std::floor(std::nextafter(
            depth * precision, std::numeric_limits<double>::infinity())));
        const int magnitude = std::abs(scaled);
        const int whole = magnitude / precision;
        const int decimal = magnitude % precision;
        std::array<char, 12> text{};
        const auto [end, error] = std::to_chars(text.data(), text.data() + text.size(), whole);
        if (error != std::errc{}) {
            return 0;
        }
        constexpr double advance = 6.15;
        constexpr double decimalScale = 0.68;
        const double width = (end - text.data() - 1) * advance + 4.6 +
            (decimal != 0 ? advance * decimalScale : 0);
        double x = -width * 0.5;
        for (const auto* digit = text.data(); digit != end; ++digit) {
            depthDigit(tile, point, static_cast<unsigned>(*digit - '0'), {x, baseline}, 1.0, color);
            x += advance;
        }
        if (decimal != 0) {
            depthDigit(tile, point, static_cast<unsigned>(decimal), {x - 0.65, baseline - 1.0},
                       decimalScale, color);
        }
        if (depth < 0) {
            pixelStroke(tile, point, {-width * 0.5, baseline - 2.4}, {width * 0.5, baseline - 2.4},
                        0.9, color);
        }
        return width;
    }

    static void drawSounding(Tile& tile, const Sounding& sounding) {
        constexpr double baseline = -4.5;
        const auto color = sounding.depth && *sounding.depth > 30 ? shore : ink;
        double width{};
        if (sounding.depth) {
            width = depthText(tile, sounding.point, *sounding.depth, baseline, color);
        } else {
            static constexpr Point question[]{{-2, 2}, {-1.15, 4.2}, {1.1, 4.35}, {2.1, 2.8},
                                              {1.8, 1.15}, {0, -0.2}, {0, -1.6}};
            for (std::size_t index = 1; index < std::size(question); ++index) {
                pixelStroke(tile, sounding.point, question[index - 1], question[index], 1.12, color);
            }
            pixelBox(tile, sounding.point, -0.6, -4.3, 1.2, 1.2, color);
            width = 4.6;
        }
        if (sounding.swept) {
            pixelStroke(tile, sounding.point, {-width * 0.5 - 1.5, 7}, {width * 0.5 + 1.5, 7},
                        0.9, color);
        }
        if (sounding.uncertain) {
            const auto edge = [&](double turn) {
                const auto angle = turn * 2 * std::numbers::pi;
                return Point{(width * 0.5 + 3) * std::cos(angle), 8.0 * std::sin(angle)};
            };
            constexpr int dashes = 12;
            for (int index = 0; index < dashes; ++index) {
                const auto start = static_cast<double>(index) / dashes;
                pixelStroke(tile, sounding.point, edge(start), edge(start + 0.42 / dashes), 0.85, color);
            }
        }
    }

    void addSounding(const OGRPoint& point, Point projected, const OGRFeature& feature) {
        auto depth = number(feature, "DEPTH");
        if (!depth && point.Is3D() && std::isfinite(point.getZ())) {
            depth = point.getZ();
        }
        const auto positionQuality = number(feature, "QUAPOS");
        bool uncertain = hasCode(feature, "STATUS", 18) ||
            (positionQuality && *positionQuality >= 2 && *positionQuality <= 9);
        forEachCode(feature, "QUASOU", [&](int code) {
            if (code == 2) {
                depth.reset();
            }
            uncertain |= code == 3 || code == 4 || code == 5 || code == 8 || code == 9;
        });
        if (depth && std::abs(*depth) > 12'000) {
            depth.reset();
        }
        const bool swept = hasCode(feature, "TECSOU", 4) || hasCode(feature, "TECSOU", 6);
        soundings_.push_back({projected, depth, scaleLimit(feature), uncertain, swept});
    }

    void drawSoundings() {
        if (soundings_.empty()) {
            return;
        }
        std::ranges::sort(soundings_, [](const Sounding& a, const Sounding& b) {
            const auto unknown = std::numeric_limits<double>::infinity();
            return std::tuple{a.depth.value_or(unknown), a.point.x, a.point.y} <
                   std::tuple{b.depth.value_or(unknown), b.point.x, b.point.y};
        });
        // Admit shallower values first, retaining earlier choices when a finer
        // band adds detail. Preserve each feature's exact SCAMIN threshold
        // inside a band instead of rounding it to a power of two.
        std::vector<float> cutoffs(soundings_.size());
        std::unordered_map<std::uint64_t, Point> occupied;
        occupied.reserve(soundings_.size());
        const auto key = [](int x, int y) {
            return (static_cast<std::uint64_t>(static_cast<std::uint32_t>(x)) << 32) |
                static_cast<std::uint32_t>(y);
        };
        constexpr double closest = 0.025;
        const double initial = std::max(nativePixel_ * 1.6, closest);
        std::size_t remaining = soundings_.size();
        for (double mpp = initial; remaining != 0;) {
            const double next = std::max(mpp / std::numbers::sqrt2, closest);
            const double spacingX = 19 * mpp;
            const double spacingY = 15 * mpp;
            const auto cell = [&](Point point) {
                return std::pair{static_cast<int>(std::floor(point.x / spacingX)),
                                 static_cast<int>(std::floor(point.y / spacingY))};
            };
            occupied.clear();
            for (std::size_t index = 0; index < soundings_.size(); ++index) {
                if (cutoffs[index] > 0.0F) {
                    const auto point = soundings_[index].point;
                    const auto [x, y] = cell(point);
                    occupied.emplace(key(x, y), point);
                }
            }
            for (std::size_t index = 0; index < soundings_.size(); ++index) {
                checkStop(stop_);
                const auto& sounding = soundings_[index];
                if (cutoffs[index] != 0.0F || sounding.scaleLimit < next) {
                    continue;
                }
                const auto [x, y] = cell(sounding.point);
                bool collision = false;
                for (int dy = -1; dy <= 1 && !collision; ++dy) {
                    for (int dx = -1; dx <= 1 && !collision; ++dx) {
                        const auto neighbor = occupied.find(key(x + dx, y + dy));
                        collision = neighbor != occupied.end() &&
                            std::abs(sounding.point.x - neighbor->second.x) < spacingX &&
                            std::abs(sounding.point.y - neighbor->second.y) < spacingY;
                    }
                }
                if (!collision) {
                    cutoffs[index] = static_cast<float>(std::min(sounding.scaleLimit, mpp));
                    occupied.emplace(key(x, y), sounding.point);
                    --remaining;
                }
            }
            if (mpp == closest) {
                break;
            }
            mpp = next;
        }
        for (std::size_t index = 0; index < soundings_.size(); ++index) {
            if (cutoffs[index] != 0.0F) {
                checkStop(stop_);
                const auto& sounding = soundings_[index];
                auto& tile = tileFor(Pass::soundings, cutoffs[index], sounding.point);
                drawSounding(tile, sounding);
            }
        }
    }

    template <class Visit>
    static void forEachCode(const OGRFeature& feature, const char* field, Visit visit) {
        const int index = feature.GetFieldIndex(field);
        if (index < 0 || !feature.IsFieldSetAndNotNull(index)) {
            return;
        }
        const auto type = feature.GetFieldDefnRef(index)->GetType();
        if (type == OFTStringList) {
            for (auto entry = feature.GetFieldAsStringList(index); entry && *entry; ++entry) {
                const std::string_view value(*entry);
                int code{};
                const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), code);
                if (error == std::errc{} && end == value.data() + value.size()) {
                    visit(code);
                }
            }
        } else if (type == OFTIntegerList) {
            int count{};
            const auto values = feature.GetFieldAsIntegerList(index, &count);
            for (int i = 0; i < count; ++i) {
                visit(values[i]);
            }
        } else if (type == OFTInteger) {
            visit(feature.GetFieldAsInteger(index));
        }
    }

    static bool hasCode(const OGRFeature& feature, const char* field, int expected) {
        bool found = false;
        forEachCode(feature, field, [&](int code) { found |= code == expected; });
        return found;
    }

    static int firstCode(const OGRFeature& feature, const char* field) {
        std::optional<int> first;
        forEachCode(feature, field, [&](int code) {
            if (!first) {
                first = code;
            }
        });
        return first.value_or(0);
    }

    static std::vector<Color> aidColors(const OGRFeature& feature) {
        static constexpr std::array<Color, 14> colors{
            ink, color(252, 251, 234), ink, color(202, 42, 51), color(30, 153, 84),
            color(39, 107, 189), color(250, 210, 32), color(133, 137, 136),
            color(125, 83, 53), color(240, 180, 28), color(130, 85, 167),
            color(242, 127, 35), color(179, 41, 159), color(230, 127, 173),
        };
        std::vector<Color> result;
        forEachCode(feature, "COLOUR", [&](int code) {
            if (code > 0 && static_cast<unsigned>(code) < colors.size()) {
                result.push_back(colors[static_cast<unsigned>(code)]);
            }
        });
        if (result.empty()) {
            result.push_back(ink);
        }
        return result;
    }

    static Point polar(double bearing, double radius, Point origin = {}) {
        const double angle = bearing * (std::numbers::pi / 180.0);
        return {origin.x + std::sin(angle) * radius, origin.y + std::cos(angle) * radius};
    }

    static void pixelDisc(Tile& tile, Point point, Point center, double radius, Color tint) {
        constexpr int segments = 16;
        Point first = polar(0, radius, center);
        for (int index = 1; index <= segments; ++index) {
            const auto next = polar(360.0 * index / segments, radius, center);
            pixelTriangle(tile, point, center, first, next, tint);
            first = next;
        }
    }

    static void pixelArc(Tile& tile, Point point, Point center, double radius, double start, double sweep,
                         double width, Color tint, bool dashed = false) {
        if (sweep < 0.01) {
            return;
        }
        const auto segments = std::max(1, static_cast<int>(std::ceil(sweep / (radius > 20 ? 4.0 : 15.0))));
        for (int index = 0; index < segments; ++index) {
            if (dashed && index % 2 != 0) {
                continue;
            }
            pixelStroke(tile, point, polar(start + sweep * index / segments, radius, center),
                        polar(start + sweep * (index + 1) / segments, radius, center), width, tint);
        }
    }

    static void pixelPolygon(Tile& tile, Point point, std::span<const Point> polygon, Color tint) {
        for (std::size_t index = 2; index < polygon.size(); ++index) {
            pixelTriangle(tile, point, polygon.front(), polygon[index - 1], polygon[index], tint);
        }
    }

    static void pixelOutline(Tile& tile, Point point, std::span<const Point> polygon,
                             double width, Color tint) {
        for (std::size_t index = 0; index < polygon.size(); ++index) {
            const auto first = polygon[index];
            const auto next = polygon[(index + 1) % polygon.size()];
            if (first.x != next.x || first.y != next.y) {
                pixelStroke(tile, point, first, next, width, tint);
            }
        }
    }

    static double colorAxis(Point point, int pattern) {
        if (pattern == 2) {
            return point.x;
        }
        if (pattern == 3) {
            return point.x - point.y;
        }
        return -point.y; // S-57 records horizontal colours from top to bottom.
    }

    static std::vector<Point> clipColorBand(std::span<const Point> polygon, int pattern,
                                            double boundary, bool lower) {
        std::vector<Point> clipped;
        if (polygon.empty()) {
            return clipped;
        }
        auto first = polygon.back();
        auto firstDistance = colorAxis(first, pattern) - boundary;
        for (const auto next : polygon) {
            const auto nextDistance = colorAxis(next, pattern) - boundary;
            const bool firstInside = lower ? firstDistance >= 0 : firstDistance <= 0;
            const bool nextInside = lower ? nextDistance >= 0 : nextDistance <= 0;
            if (firstInside != nextInside) {
                const auto t = firstDistance / (firstDistance - nextDistance);
                clipped.push_back({first.x + t * (next.x - first.x), first.y + t * (next.y - first.y)});
            }
            if (nextInside) {
                clipped.push_back(next);
            }
            first = next;
            firstDistance = nextDistance;
        }
        return clipped;
    }

    static void paintAidBody(Tile& tile, Point point, std::initializer_list<Point> corners,
                             const OGRFeature& feature) {
        const std::span polygon(corners.begin(), corners.size());
        const auto tones = aidColors(feature);
        const auto pattern = firstCode(feature, "COLPAT");
        pixelPolygon(tile, point, polygon, tones.front());
        if (tones.size() > 1) {
            if (pattern == 6) {
                pixelOutline(tile, point, polygon, 2.9, tones[1]);
            } else if (pattern == 4) {
                const auto [left, right] = std::ranges::minmax_element(polygon, {}, &Point::x);
                const auto [bottom, top] = std::ranges::minmax_element(polygon, {}, &Point::y);
                const auto middleX = (left->x + right->x) * 0.5;
                const auto middleY = (bottom->y + top->y) * -0.5;
                for (int column = 0; column != 2; ++column) {
                    const auto half = clipColorBand(polygon, 2, middleX, column != 0);
                    for (int row = 0; row != 2; ++row) {
                        const auto square = clipColorBand(half, 1, middleY, row != 0);
                        const auto color = tones[(tones.size() == 2 ? row + column : row * 2 + column) %
                                                 tones.size()];
                        pixelPolygon(tile, point, square, color);
                    }
                }
            } else {
                const auto [first, last] = std::ranges::minmax_element(polygon, {},
                    [pattern](Point p) { return colorAxis(p, pattern); });
                const auto minimum = colorAxis(*first, pattern);
                const auto thickness = (colorAxis(*last, pattern) - minimum) / tones.size();
                for (std::size_t band = 1; band < tones.size(); ++band) {
                    const auto lower = minimum + band * thickness;
                    auto clipped = clipColorBand(polygon, pattern, lower, true);
                    clipped = clipColorBand(clipped, pattern, lower + thickness, false);
                    pixelPolygon(tile, point, clipped, tones[band]);
                }
            }
        }
        pixelOutline(tile, point, polygon, 1.45, ink);
    }

    static void drawBuoy(Tile& tile, Point point, const OGRFeature& feature) {
        switch (firstCode(feature, "BOYSHP")) {
        case 1: // Conical buoy.
            paintAidBody(tile, point, {{-6, 2}, {6, 2}, {3, 10}, {0, 14}, {-3, 9}}, feature);
            break;
        case 3: // Spherical buoy.
            paintAidBody(tile, point, {{-5, 2}, {5, 2}, {7, 5}, {6, 9}, {3, 12}, {-2, 11}, {-6, 7}}, feature);
            break;
        case 4: // Pillar buoy.
            paintAidBody(tile, point, {{-6, 2}, {6, 2}, {5, 5}, {-5, 5}}, feature);
            paintAidBody(tile, point, {{-2.5, 5}, {2.5, 5}, {4, 15}, {-0.5, 15}}, feature);
            break;
        case 5: // Spar buoy.
            paintAidBody(tile, point, {{-3.5, 2}, {1.5, 2}, {5, 15}, {0.5, 15}}, feature);
            break;
        case 6: // Barrel buoy.
            paintAidBody(tile, point, {{-7, 3}, {-4, 2}, {5, 2}, {7, 5}, {6, 9}, {-5, 9}, {-7, 6}}, feature);
            break;
        case 7: // Superbuoy.
            paintAidBody(tile, point, {{-9, 2}, {9, 2}, {8, 8}, {-8, 8}}, feature);
            pixelStroke(tile, point, {0, 8}, {0, 15}, 1.55, ink);
            pixelStroke(tile, point, {-4, 13}, {4, 13}, 1.2, ink);
            break;
        case 8: // Ice buoy.
            paintAidBody(tile, point, {{-7, 4}, {-3, 2}, {4, 2}, {8, 6}, {4, 12}, {-3, 10}}, feature);
            break;
        default: // Can buoy and generic floating aids.
            paintAidBody(tile, point, {{-6, 2}, {6, 2}, {8, 10}, {-4, 10}}, feature);
            break;
        }
        pixelArc(tile, point, {}, 2.3, 0, 360, 1.1, ink);
    }

    static void drawBeacon(Tile& tile, Point point, const OGRFeature& feature) {
        switch (firstCode(feature, "BCNSHP")) {
        case 2: // Withy.
            pixelStroke(tile, point, {}, {0, 13}, 1.5, ink);
            pixelStroke(tile, point, {0, 10}, {-3.7, 15}, 1.3, ink);
            pixelStroke(tile, point, {0, 10}, {3.7, 15}, 1.3, ink);
            break;
        case 3: // Beacon tower.
            paintAidBody(tile, point, {{-4.5, 2}, {4.5, 2}, {2.5, 14}, {-2.5, 14}}, feature);
            break;
        case 4: // Lattice beacon.
            pixelStroke(tile, point, {-5.2, 2}, {-2.4, 14}, 1.6, ink);
            pixelStroke(tile, point, {5.2, 2}, {2.4, 14}, 1.6, ink);
            pixelStroke(tile, point, {-4.8, 3}, {3.1, 11}, 1.3, ink);
            pixelStroke(tile, point, {4.8, 3}, {-3.1, 11}, 1.3, ink);
            pixelStroke(tile, point, {-3.2, 11}, {3.2, 11}, 1.3, ink);
            break;
        case 6: // Cairn.
            paintAidBody(tile, point, {{-7, 2}, {7, 2}, {3, 8}, {-2.5, 11}}, feature);
            break;
        case 7: // Buoyant beacon.
            drawBuoy(tile, point, feature);
            return;
        default: // Stake, pile, or generic fixed aid.
            pixelStroke(tile, point, {}, {0, 9}, 1.7, ink);
            paintAidBody(tile, point, {{-5, 8}, {5, 8}, {5, 15}, {-5, 15}}, feature);
            break;
        }
        pixelDisc(tile, point, {}, 1.6, ink);
    }

    static void drawTopmark(Tile& tile, Point point, const OGRFeature& feature, bool attached) {
        const auto tint = aidColors(feature).front();
        const double y = attached ? 20.0 : 8.0;
        const auto shape = firstCode(feature, "TOPSHP");
        const auto cone = [&](double center, bool up) {
            const double sign = up ? 1 : -1;
            pixelTriangle(tile, point, {-4, center - 2.5 * sign}, {4, center - 2.5 * sign},
                          {0, center + 3.5 * sign}, tint);
        };
        const auto sphere = [&](double center) { pixelDisc(tile, point, {0, center}, 3.5, tint); };
        const auto cross = [&](double center, bool upright) {
            if (upright) {
                pixelStroke(tile, point, {-4, center}, {4, center}, 1.6, tint);
                pixelStroke(tile, point, {0, center - 4}, {0, center + 4}, 1.6, tint);
            } else {
                pixelStroke(tile, point, {-3.5, center - 3.5}, {3.5, center + 3.5}, 1.6, tint);
                pixelStroke(tile, point, {-3.5, center + 3.5}, {3.5, center - 3.5}, 1.6, tint);
            }
        };
        const auto diamond = [&](double center) {
            pixelTriangle(tile, point, {-4, center}, {4, center}, {0, center + 4}, tint);
            pixelTriangle(tile, point, {-4, center}, {4, center}, {0, center - 4}, tint);
        };
        pixelStroke(tile, point, {0, attached ? 13.0 : 0.0}, {0, y - 2}, 1.3, ink);
        switch (shape) {
        case 1: case 24: cone(y, true); break;
        case 2: case 25: cone(y, false); break;
        case 3: case 26: sphere(y); break;
        case 4: sphere(y); sphere(y + 8); break;
        case 7: cross(y, false); break;
        case 8: cross(y, true); break;
        case 9: case 12: diamond(y); break;
        case 10: cone(y, true); cone(y + 8, false); break;
        case 11: cone(y, false); cone(y + 8, true); break;
        case 13: cone(y, true); cone(y + 8, true); break;
        case 14: cone(y, false); cone(y + 8, false); break;
        case 15: case 16: {
            const double direction = shape == 15 ? 1 : -1;
            pixelStroke(tile, point, {0, y - 3}, {0, y + 3}, 1.5, tint);
            pixelStroke(tile, point, {0, y}, {-4, y + direction * 4}, 1.5, tint);
            pixelStroke(tile, point, {0, y}, {4, y + direction * 4}, 1.5, tint);
            break;
        }
        case 17: pixelBox(tile, point, 0, y, 7, 4, tint); break;
        case 18: diamond(y); sphere(y + 8); break;
        case 20: pixelBox(tile, point, -5, y - 2.5, 10, 5, tint); break;
        case 21: pixelBox(tile, point, -2.5, y - 4, 5, 8, tint); break;
        case 22: case 23: {
            const double sign = shape == 22 ? 1 : -1;
            const std::array<Point, 4> plate{{{-4.5, y - 3 * sign}, {4.5, y - 3 * sign},
                               {2.5, y + 3 * sign}, {-2.5, y + 3 * sign}}};
            pixelPolygon(tile, point, plate, tint);
            break;
        }
        case 27: cross(y, true); cross(y + 9, true); break;
        case 28:
            pixelStroke(tile, point, {0, y - 3}, {0, y + 3}, 1.8, tint);
            pixelStroke(tile, point, {-4, y + 3}, {4, y + 3}, 1.8, tint);
            break;
        case 29: sphere(y); cone(y + 8, true); break;
        case 30: sphere(y); cross(y + 9, true); break;
        case 31: sphere(y); diamond(y + 9); break;
        case 32: cone(y, true); sphere(y + 8); break;
        default: pixelBox(tile, point, -3.5, y - 3.5, 7, 7, tint); break;
        }
    }

    static void lightLeg(Tile& tile, Point point, double direction, double length) {
        for (double run = 4; run < length; run += 8) {
            pixelStroke(tile, point, polar(direction, run), polar(direction, std::min(run + 4.5, length)),
                        0.95, ink);
        }
    }

    static void drawLight(Tile& tile, Point point, const OGRFeature& feature) {
        const auto first = number(feature, "SECTR1");
        const auto second = number(feature, "SECTR2");
        const auto orientation = number(feature, "ORIENT");
        const auto nominalRange = number(feature, "VALNMR").value_or(0);
        const auto lightCode = firstCode(feature, "COLOUR");
        const auto tint = lightCode == 0 || lightCode == 1 ? color(255, 223, 52) : aidColors(feature).front();
        if (hasCode(feature, "CATLIT", 8) || hasCode(feature, "CATLIT", 11)) {
            const std::array<Point, 4> beam{{{-6, 3}, {6, 3}, {2, -3}, {-2, -3}}};
            pixelPolygon(tile, point, beam, tint);
            pixelOutline(tile, point, beam, 1.15, ink);
            pixelStroke(tile, point, {-5, 5}, {5, 5}, 1.1, ink);
            return;
        }
        if (hasCode(feature, "CATLIT", 9)) {
            const std::array<Point, 4> detector{{{0, 5}, {4, 0}, {0, -5}, {-4, 0}}};
            pixelOutline(tile, point, detector, 1.4, purple);
            pixelDisc(tile, point, {}, 1.5, ink);
            return;
        }
        const bool special = hasCode(feature, "CATLIT", 5) || hasCode(feature, "CATLIT", 6);
        const bool directional = hasCode(feature, "CATLIT", 1) || hasCode(feature, "CATLIT", 16);
        const bool sector = first && second && *first >= 0 && *first <= 360 && *second >= 0 && *second <= 360;
        const double sweep = sector ? std::fmod(*second - *first + 360.0, 360.0) : 0.0;
        constexpr double majorRadius = 76;
        constexpr double normalRadius = 54;
        const bool major = nominalRange >= 10 && !special && firstCode(feature, "LITCHR") != 12;
        if (sweep > 0.01 || major) {
            // The ENC bearing is toward the light from seaward; draw the
            // coverage on the reciprocal true bearing from the light.
            const auto start = sweep > 0.01 ? *first + 180.0 : 0.0;
            const auto arc = sweep > 0.01 ? sweep : 360.0;
            const auto radius = major ? majorRadius : normalRadius;
            const bool obscured = hasCode(feature, "LITVIS", 3) || hasCode(feature, "LITVIS", 7) ||
                                  hasCode(feature, "LITVIS", 8);
            pixelArc(tile, point, {}, radius, start, arc, 3.1, ink, obscured);
            if (!obscured) {
                pixelArc(tile, point, {}, radius, start, arc, 1.6, tint);
            }
            if (sweep > 0.01) {
                lightLeg(tile, point, start, radius);
                lightLeg(tile, point, start + sweep, radius);
            }
        } else {
            const bool oriented = directional && orientation && *orientation >= 0 && *orientation <= 360;
            const double bearing = oriented ? *orientation + 180.0 : lightCode == 4 ? 135.0 : 45.0;
            if (oriented) {
                lightLeg(tile, point, bearing, 42);
            }
            const std::array flare{polar(bearing, 1.4), polar(bearing - 18, 14),
                                   polar(bearing, 16), polar(bearing + 18, 14)};
            pixelPolygon(tile, point, flare, tint);
            pixelOutline(tile, point, flare, 1.0, ink);
        }
        pixelDisc(tile, point, {}, 2.05, ink);
    }

    static void drawAnchor(Tile& tile, Point point) {
        pixelArc(tile, point, {0, 6}, 2.1, 0, 360, 1.15, purple);
        pixelStroke(tile, point, {0, 4}, {0, -6}, 1.4, purple);
        pixelStroke(tile, point, {-4, 2}, {4, 2}, 1.3, purple);
        pixelArc(tile, point, {0, -1}, 6, 100, 160, 1.25, purple);
        pixelTriangle(tile, point, {-6.1, -0.5}, {-7.6, -4.5}, {-3.2, -2.8}, purple);
        pixelTriangle(tile, point, {6.1, -0.5}, {7.6, -4.5}, {3.2, -2.8}, purple);
    }

    static void drawLandmark(Tile& tile, Point point, const OGRFeature& feature) {
        switch (firstCode(feature, "CATLMK")) {
        case 3: case 7: case 17: case 20:
            pixelStroke(tile, point, {-4, -4}, {0, 8}, 1.6, ink);
            pixelStroke(tile, point, {4, -4}, {0, 8}, 1.6, ink);
            pixelStroke(tile, point, {-4, -4}, {4, -4}, 1.6, ink);
            pixelStroke(tile, point, {-2.4, 1}, {2.4, 1}, 1.4, ink);
            break;
        case 13:
            pixelDisc(tile, point, {0, 5}, 1.7, ink);
            pixelStroke(tile, point, {0, 3}, {0, -3}, 2.0, ink);
            pixelStroke(tile, point, {-3, -4}, {3, -4}, 1.6, ink);
            break;
        default:
            pixelArc(tile, point, {}, 4.2, 0, 360, 1.35, ink);
            pixelDisc(tile, point, {}, 1.25, ink);
            break;
        }
    }

    static void drawHazard(Tile& tile, Point point, Mark mark, const OGRFeature& feature) {
        const auto waterLevel = firstCode(feature, "WATLEV");
        const bool exposed = waterLevel == 1 || waterLevel == 2;
        const auto wreckType = mark == Mark::wreck ? firstCode(feature, "CATWRK") : 0;
        if (mark == Mark::wreck && (exposed || wreckType == 4 || wreckType == 5)) {
            const std::array<Point, 4> hull{{{-8, 2}, {8, 2}, {5, -3.5}, {-5, -3.5}}};
            pixelPolygon(tile, point, hull, ink);
            pixelStroke(tile, point, {0, 2}, {0, 8}, 1.4, ink);
            pixelStroke(tile, point, {-3, 5}, {3, 5}, 1.2, ink);
            return;
        }
        if (mark == Mark::rock) {
            pixelStroke(tile, point, {-3.5, -3.5}, {3.5, 3.5}, 1.55, ink);
            pixelStroke(tile, point, {-3.5, 3.5}, {3.5, -3.5}, 1.55, ink);
            if (waterLevel == 4 || waterLevel == 5) {
                for (int bearing = 0; bearing < 360; bearing += 90) {
                    pixelDisc(tile, point, polar(bearing, 4.2), 0.9, ink);
                }
                return;
            }
        } else if (mark == Mark::wreck) {
            pixelStroke(tile, point, {-5, 0}, {5, 0}, 1.35, ink);
            pixelStroke(tile, point, {-3.5, -1.9}, {-2.5, 2}, 1.2, ink);
            pixelStroke(tile, point, {0, -2.2}, {0, 2.2}, 1.2, ink);
            pixelStroke(tile, point, {3.5, -1.9}, {2.5, 2}, 1.2, ink);
        } else if (exposed) {
            pixelBox(tile, point, -2, -2, 4, 4, ink);
        }
        for (int bearing = 0; bearing < 360; bearing += 30) {
            pixelDisc(tile, point, polar(bearing, 7), 0.62, ink);
        }
    }

    void drawMark(Point point, Mark mark, const OGRFeature& feature) {
        if (mark == Mark::none) {
            return;
        }
        const bool hazardous = mark == Mark::rock || mark == Mark::wreck || mark == Mark::obstruction;
        const Pass pass = hazardous ? Pass::hazardSymbols : mark == Mark::light ? Pass::lights : Pass::aids;
        auto& tile = tileFor(pass, limit(feature, hazardous || mark == Mark::light ? 4 : 3), point);
        switch (mark) {
        case Mark::buoy: drawBuoy(tile, point, feature); break;
        case Mark::beacon: drawBeacon(tile, point, feature); break;
        case Mark::light: drawLight(tile, point, feature); break;
        case Mark::lightFloat:
            paintAidBody(tile, point, {{-6, 1}, {6, 1}, {7, 5}, {-7, 5}}, feature);
            pixelStroke(tile, point, {0, 6}, {0, 12}, 1.4, ink);
            pixelDisc(tile, point, {0, 12}, 2.0, color(255, 223, 52));
            break;
        case Mark::lightVessel:
            paintAidBody(tile, point, {{-7, 3}, {8, 3}, {5, -2}, {-5, -2}}, feature);
            pixelStroke(tile, point, {0, 3}, {0, 11}, 1.45, ink);
            pixelStroke(tile, point, {-3, 9}, {3, 9}, 1.15, ink);
            pixelDisc(tile, point, {0, 11}, 1.9, color(255, 223, 52));
            break;
        case Mark::topmark: drawTopmark(tile, point, feature, true); break;
        case Mark::daymark: drawTopmark(tile, point, feature, false); break;
        case Mark::mooring: {
            const auto category = firstCode(feature, "CATMOR");
            if (category == 7) {
                drawBuoy(tile, point, feature);
            } else if (category == 1 || category == 2) {
                pixelBox(tile, point, -2.8, -2.8, 5.6, 5.6, ink);
                pixelBox(tile, point, -1.5, -1.5, 3, 3, color(225, 184, 116));
            } else {
                pixelDisc(tile, point, {}, 2.0, ink);
            }
            break;
        }
        case Mark::anchor: drawAnchor(tile, point); break;
        case Mark::berth: pixelArc(tile, point, {}, 5.6, 0, 360, 1.05, purple); break;
        case Mark::pilot:
            pixelArc(tile, point, {}, 6.5, 0, 360, 1.2, purple);
            pixelDisc(tile, point, {}, 1.6, purple);
            break;
        case Mark::radarBeacon:
            pixelBox(tile, point, -1.8, -1.8, 3.6, 3.6, purple);
            pixelArc(tile, point, {}, 6, 0, 360, 1.2, purple, true);
            break;
        case Mark::fogSignal:
            pixelTriangle(tile, point, {1, -1}, {6, -3}, {6, 3}, ink);
            pixelArc(tile, point, {5, 0}, 5.5, 30, 120, 1.05, purple);
            pixelArc(tile, point, {5, 0}, 8, 30, 120, 1.05, purple);
            break;
        case Mark::wreck: case Mark::rock: case Mark::obstruction:
            drawHazard(tile, point, mark, feature);
            break;
        case Mark::landmark: drawLandmark(tile, point, feature); break;
        case Mark::restricted:
            pixelArc(tile, point, {}, 6, 0, 360, 1.1, purple);
            pixelStroke(tile, point, {-4.5, 0}, {4.5, 0}, 1.3, purple);
            break;
        case Mark::none: break;
        }
        if (hazardous) {
            if (const auto depth = hazardDepth(feature)) {
                auto& label = tileFor(Pass::hazardSymbols, limit(feature, 1.5), point);
                depthText(label, point, *depth, -15, ink);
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
                addSounding(ogrPoint, *point, feature);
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
    std::vector<LabelCandidate> labels_;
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
