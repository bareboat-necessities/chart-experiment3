#include "enc_relief.hpp"
#include "charts.hpp"
#include "gdal_registration.hpp"
#include "noaa.hpp"
#include "terrain.hpp"

#include <cpl_error.h>
#include <gdal_priv.h>
#include <ogr_spatialref.h>
#include <ogrsf_frmts.h>

#include <array>
#include <cstdlib>
#include <fstream>
#include <initializer_list>
#include <numbers>
#include <stdexcept>

namespace chart {
namespace {

namespace fs = std::filesystem;

using Dataset = std::unique_ptr<GDALDataset, decltype(&GDALClose)>;
using Transform = std::unique_ptr<OGRCoordinateTransformation, decltype(&OCTDestroyCoordinateTransformation)>;
using Feature = std::unique_ptr<OGRFeature, decltype(&OGRFeature::DestroyFeature)>;
using Geometry = std::unique_ptr<OGRGeometry>;

constexpr std::uintmax_t maxSourceBytes = 32ULL << 20;
constexpr auto maxExpandedArchive = 128ULL << 20;
constexpr int maxGridSide = 720;
constexpr std::uint32_t maxControls = 750'000;
constexpr std::uint32_t maxContourSegments = 250'000;
constexpr std::uint32_t maxPolygonBytes = 8U << 20;
constexpr float noData = -32768.0F;
constexpr std::array cacheMagic{'E', 'N', 'C', 'R', 'E', 'L', '6', '\0'};

class EncStaging {
public:
    explicit EncStaging(const fs::path& parent) {
        auto path = (parent / ".enc-XXXXXX").string();
        if (!::mkdtemp(path.data())) throw std::runtime_error("Cannot stage ENC relief");
        path_ = std::move(path);
    }
    ~EncStaging() {
        std::error_code ignored;
        fs::remove_all(path_, ignored);
    }
    EncStaging(const EncStaging&) = delete;
    EncStaging& operator=(const EncStaging&) = delete;
    const fs::path& path() const { return path_; }

private:
    fs::path path_;
};

std::optional<double> number(const OGRFeature& feature, const char* name) {
    const int index = feature.GetFieldIndex(name);
    if (index < 0 || !feature.IsFieldSetAndNotNull(index)) return std::nullopt;
    const double value = feature.GetFieldAsDouble(index);
    return std::isfinite(value) && std::abs(value) <= 12'000 ? std::optional{value} : std::nullopt;
}

template<class Visitor>
void visitLayer(GDALDataset& cell, const char* name, std::stop_token stop, Visitor visitor) {
    if (auto* layer = cell.GetLayerByName(name)) {
        layer->ResetReading();
        while (!stop.stop_requested()) {
            Feature feature(layer->GetNextFeature(), &OGRFeature::DestroyFeature);
            if (!feature) break;
            const auto* geometry = feature->GetGeometryRef();
            if (geometry && !geometry->IsEmpty()) visitor(*feature, *geometry);
        }
    }
}

Dataset openCell(const fs::path& path) {
    const char* drivers[]{"S57", nullptr};
    const char* options[]{"UPDATES=APPLY", "SPLIT_MULTIPOINT=OFF", "LIST_AS_STRING=OFF",
                          "PRESERVE_EMPTY_NUMBERS=OFF", nullptr};
    return Dataset(static_cast<GDALDataset*>(GDALOpenEx(path.c_str(), GDAL_OF_VECTOR, drivers, options, nullptr)),
                   &GDALClose);
}

struct CellInfo {
    OGREnvelope coverage;
    double longitude{};
    double compilationScale{};
};

CellInfo cellInfo(GDALDataset& cell, std::stop_token stop) {
    CellInfo info;
    const auto merge = [&](const OGRGeometry& geometry) {
        OGREnvelope extent;
        geometry.getEnvelope(&extent);
        info.coverage.Merge(extent);
    };
    visitLayer(cell, "M_COVR", stop, [&](const OGRFeature& feature, const OGRGeometry& geometry) {
        if (number(feature, "CATCOV") == 1.0) merge(geometry);
    });
    if (!info.coverage.IsInit()) {
        for (const auto* name : {"DEPARE", "DRGARE", "LNDARE"}) {
            visitLayer(cell, name, stop, [&](const OGRFeature&, const OGRGeometry& geometry) { merge(geometry); });
        }
    }
    if (info.coverage.IsInit()) {
        const auto& bounds = info.coverage;
        info.longitude = (bounds.MinX + bounds.MaxX) * 0.5;
        if (bounds.MaxX - bounds.MinX > 180) info.longitude = std::remainder(info.longitude + 180, 360);
    }
    if (auto* layer = cell.GetLayerByName("DSID")) {
        layer->ResetReading();
        if (auto header = Feature(layer->GetNextFeature(), &OGRFeature::DestroyFeature)) {
            const int scale = header->GetFieldIndex("DSPM_CSCL");
            if (scale >= 0 && header->IsFieldSetAndNotNull(scale)) info.compilationScale = header->GetFieldAsDouble(scale);
        }
    }
    return info;
}

Point projectedPosition(double longitude, double latitude, double referenceLongitude) {
    if (!std::isfinite(latitude) || std::abs(latitude) > 90) {
        const auto invalid = std::numeric_limits<double>::quiet_NaN();
        return {invalid, invalid};
    }
    return mercator(referenceLongitude + std::remainder(longitude - referenceLongitude, 360.0), latitude);
}

void collectProjectedPolygon(OGRMultiPolygon& output, const OGRGeometry& geometry, double longitude,
                             std::stop_token stop) {
    if (stop.stop_requested() || geometry.IsEmpty()) return;
    const auto type = wkbFlatten(geometry.getGeometryType());
    if (type == wkbMultiPolygon || type == wkbGeometryCollection) {
        for (const auto* part : *geometry.toGeometryCollection()) {
            collectProjectedPolygon(output, *part, longitude, stop);
        }
        return;
    }
    if (type != wkbPolygon) return;
    const auto& polygon = *geometry.toPolygon();
    if (!polygon.getExteriorRing()) return;
    auto projected = std::make_unique<OGRPolygon>();
    const auto append = [&](const OGRLinearRing& ring) {
        auto path = std::make_unique<OGRLinearRing>();
        for (int i = 0; i < ring.getNumPoints(); ++i) {
            if (stop.stop_requested()) return false;
            const auto point = projectedPosition(ring.getX(i), ring.getY(i), longitude);
            if (!std::isfinite(point.x) || !std::isfinite(point.y)) return false;
            path->addPoint(point.x, point.y);
        }
        path->closeRings();
        return path->getNumPoints() >= 4 && projected->addRingDirectly(path.release()) == OGRERR_NONE;
    };
    if (!append(*polygon.getExteriorRing())) return;
    for (int i = 0; i < polygon.getNumInteriorRings(); ++i) {
        if (!append(*polygon.getInteriorRing(i))) return;
    }
    output.addGeometryDirectly(projected.release());
}

Geometry mergePolygons(const OGRMultiPolygon& polygons) {
    if (polygons.getNumGeometries() == 1) return Geometry(polygons.getGeometryRef(0)->clone());
    return Geometry(polygons.UnionCascaded());
}

std::vector<unsigned char> encodePolygon(const Geometry& polygon, std::stop_token stop) {
    if (!polygon || polygon->IsEmpty() || !polygon->IsValid() || polygon->WkbSize() > maxPolygonBytes ||
        stop.stop_requested()) return {};
    std::vector<unsigned char> encoded(polygon->WkbSize());
    if (polygon->exportToWkb(wkbNDR, encoded.data()) != OGRERR_NONE) return {};
    return encoded;
}

Geometry collectCoverage(GDALDataset& cell, double longitude, std::stop_token stop) {
    OGRMultiPolygon included, excluded;
    visitLayer(cell, "M_COVR", stop, [&](const OGRFeature& feature, const OGRGeometry& geometry) {
        const auto category = number(feature, "CATCOV");
        if (category == 1.0) collectProjectedPolygon(included, geometry, longitude, stop);
        if (category == 2.0) collectProjectedPolygon(excluded, geometry, longitude, stop);
    });
    if (stop.stop_requested() || included.IsEmpty()) return {};

    // Never infer an overlap mask from chart bounds. Subtract actual encoded
    // no-data areas so a coarser chart can still fill holes in finer coverage.
    auto coverage = mergePolygons(included);
    if (!coverage || stop.stop_requested()) return {};
    if (!excluded.IsEmpty()) {
        auto noData = mergePolygons(excluded);
        if (!noData) return {};
        coverage.reset(coverage->Difference(noData.get()));
    }
    return coverage;
}

Geometry collectSurface(GDALDataset& cell, std::initializer_list<const char*> layers, double longitude,
                        const Geometry& coverage, std::stop_token stop) {
    OGRMultiPolygon polygons;
    for (const auto* layer : layers) {
        visitLayer(cell, layer, stop, [&](const OGRFeature&, const OGRGeometry& geometry) {
            collectProjectedPolygon(polygons, geometry, longitude, stop);
        });
    }
    if (stop.stop_requested() || polygons.IsEmpty()) return {};
    auto surface = mergePolygons(polygons);
    if (surface && coverage && coverage->IsValid() && !stop.stop_requested()) {
        surface.reset(surface->Intersection(coverage.get()));
    }
    return surface;
}

bool usableSounding(const OGRFeature& feature, bool hazard) {
    const int index = feature.GetFieldIndex("QUASOU");
    if (index < 0 || !feature.IsFieldSetAndNotNull(index)) return true;
    for (auto code = feature.GetFieldAsStringList(index); code && *code; ++code) {
        const std::string_view value = *code;
        if (value == "2" || value == "5" ||
            (hazard && (value == "3" || value == "4" || value == "7" || value == "8" || value == "9"))) {
            return false;
        }
    }
    return true;
}

class Observations {
public:
    Observations(EncReliefData& data, double referenceLongitude, std::stop_token stop)
        : data_(data), referenceLongitude_(referenceLongitude), stop_(stop) {}

    void geometry(const OGRGeometry& geometry, ReliefControlKind kind,
                  std::optional<double> elevation = std::nullopt) {
        if (stop_.stop_requested() || geometry.IsEmpty()) return;
        switch (wkbFlatten(geometry.getGeometryType())) {
        case wkbPoint: {
            const auto& point = *geometry.toPoint();
            if (elevation || point.Is3D()) {
                add(project(point.getX(), point.getY()), elevation.value_or(-point.getZ()), kind);
            }
            break;
        }
        case wkbLineString:
            if (elevation) contour(*geometry.toLineString(), kind, *elevation);
            break;
        case wkbMultiLineString:
        case wkbMultiPoint:
        case wkbGeometryCollection:
            for (const auto* part : *geometry.toGeometryCollection()) {
                this->geometry(*part, kind, elevation);
            }
            break;
        default:
            break;
        }
    }

    void shoreline(const OGRGeometry& geometry) {
        if (stop_.stop_requested() || geometry.IsEmpty()) return;
        const auto addLine = [&](const OGRLineString& boundary) {
            segments(boundary, [&](Point start, Point end, double, double) {
                if (data_.shorelines.size() < maxContourSegments) {
                    data_.shorelines.push_back({start, end, 0.0F});
                }
            });
        };
        switch (wkbFlatten(geometry.getGeometryType())) {
        case wkbLineString:
            addLine(*geometry.toLineString());
            break;
        case wkbPolygon: {
            const auto& polygon = *geometry.toPolygon();
            if (const auto* outer = polygon.getExteriorRing()) addLine(*outer);
            for (int i = 0; i < polygon.getNumInteriorRings(); ++i) {
                addLine(*polygon.getInteriorRing(i));
            }
            break;
        }
        case wkbMultiLineString:
        case wkbMultiPolygon:
        case wkbGeometryCollection:
            for (const auto* part : *geometry.toGeometryCollection()) shoreline(*part);
            break;
        default:
            break;
        }
    }

private:
    Point project(double longitude, double latitude) const {
        return projectedPosition(longitude, latitude, referenceLongitude_);
    }

    void add(Point position, double elevation, ReliefControlKind kind) {
        if (data_.controls.size() >= maxControls || !std::isfinite(position.x) || !std::isfinite(position.y) ||
            !std::isfinite(elevation) || std::abs(elevation) > 12'000) return;
        data_.controls.push_back({position, static_cast<float>(elevation), kind});
    }

    template<class Visitor>
    void segments(const OGRLineString& line, Visitor visitor) {
        if (line.getNumPoints() == 0) return;
        Point start = project(line.getX(0), line.getY(0));
        for (int i = 1; i < line.getNumPoints() && !stop_.stop_requested(); ++i) {
            Point end = project(line.getX(i), line.getY(i));
            if (std::isfinite(start.x) && std::isfinite(end.x)) {
                end.x = start.x + std::remainder(end.x - start.x, worldWidth);
            }
            const double length = std::hypot(end.x - start.x, end.y - start.y);
            if (std::isfinite(length) && length > 0) {
                visitor(start, end, line.getY(i), length);
            }
            start = end;
        }
    }

    void contour(const OGRLineString& line, ReliefControlKind kind, double elevation) {
        if (line.getNumPoints() == 0) return;
        add(project(line.getX(0), line.getY(0)), elevation, kind);
        segments(line, [&](Point start, Point end, double latitude, double length) {
            constexpr double sampleSpacing = 8.0;
            latitude = std::clamp(latitude, -maximumLatitude, maximumLatitude);
            const double groundLength = length * std::cos(latitude * (std::numbers::pi / 180.0));
            const double step = sampleSpacing / groundLength;
            for (double fraction = step;
                 fraction < 1 && data_.controls.size() < maxControls && !stop_.stop_requested(); fraction += step) {
                add({std::lerp(start.x, end.x, fraction), std::lerp(start.y, end.y, fraction)}, elevation, kind);
            }
            add(end, elevation, kind);
        });
    }

    EncReliefData& data_;
    double referenceLongitude_;
    std::stop_token stop_;
};

void collectHazards(GDALDataset& cell, Observations& observations, std::stop_token stop) {
    for (const auto* layer : {"UWTROC", "WRECKS", "OBSTRN", "MARCUL", "FSHFAC", "PONTON", "FLODOC",
                              "HULKES", "PILPNT", "PYLONS", "PIPSOL", "CBLSUB"}) {
        visitLayer(cell, layer, stop, [&](const OGRFeature& feature, const OGRGeometry& geometry) {
            const auto depth = number(feature, "VALSOU");
            if (!depth || !usableSounding(feature, true) || number(feature, "CONDTN") == 5.0 ||
                number(feature, "WATLEV") == 2.0 || number(feature, "BURDEP").value_or(0) > 0) return;
            if (geometry.getDimension() == 0) {
                observations.geometry(geometry, ReliefControlKind::depthLimit, -*depth);
            } else if (wkbFlatten(geometry.getGeometryType()) == wkbLineString) {
                const auto& line = *geometry.toLineString();
                OGRPoint middle;
                line.Value(line.get_Length() * 0.5, &middle);
                observations.geometry(middle, ReliefControlKind::depthLimit, -*depth);
            } else {
                // VALSOU on an area identifies its least depth, rather
                // than a depth measurement at every vertex.
                Geometry center(OGRGeometry::FromHandle(OGR_G_PointOnSurface(
                    OGRGeometry::ToHandle(const_cast<OGRGeometry*>(&geometry)))));
                if (center) observations.geometry(*center, ReliefControlKind::depthLimit, -*depth);
            }
        });
    }
}

void collectObservations(GDALDataset& cell, const CellInfo& info, EncReliefData& data, std::stop_token stop) {
    Observations observations(data, info.longitude, stop);
    // Record discrete soundings and least depths before filling the control
    // budget with samples along contour lines.
    visitLayer(cell, "SOUNDG", stop, [&](const OGRFeature& feature, const OGRGeometry& geometry) {
        if (usableSounding(feature, false)) observations.geometry(geometry, ReliefControlKind::depth);
    });
    collectHazards(cell, observations, stop);

    visitLayer(cell, "COALNE", stop, [&](const OGRFeature&, const OGRGeometry& geometry) {
        observations.shoreline(geometry);
    });
    visitLayer(cell, "SLCONS", stop, [&](const OGRFeature& feature, const OGRGeometry& geometry) {
        // Submerged, drying, awash and floating structures lie within
        // charted water and should not impose a zero-height coastline.
        const auto waterLevel = number(feature, "WATLEV");
        if (waterLevel == 3 || waterLevel == 4 || waterLevel == 5 || waterLevel == 7) return;
        observations.shoreline(geometry);
    });
    visitLayer(cell, "DEPCNT", stop, [&](const OGRFeature& feature, const OGRGeometry& geometry) {
        if (const auto depth = number(feature, "VALDCO")) observations.geometry(geometry, ReliefControlKind::depth, -*depth);
    });
}

std::optional<double> encProjection(const CellInfo& info, OGRSpatialReference& target) {
    const auto& coverage = info.coverage;
    // Match Experiment 1's projection origin. For very wide cells, retain
    // the ENC observations without allocating a continent-sized detail grid.
    if (!coverage.IsInit() || coverage.MaxX - coverage.MinX > 4.0 || coverage.MaxY - coverage.MinY > 4.0) {
        return std::nullopt;
    }
    OGRSpatialReference source;
    if (source.SetWellKnownGeogCS("WGS84") != OGRERR_NONE || target.SetWellKnownGeogCS("WGS84") != OGRERR_NONE ||
        target.SetAE((coverage.MinY + coverage.MaxY) * 0.5, info.longitude, 0, 0) != OGRERR_NONE) {
        return std::nullopt;
    }
    source.SetAxisMappingStrategy(OAMS_TRADITIONAL_GIS_ORDER);
    target.SetAxisMappingStrategy(OAMS_TRADITIONAL_GIS_ORDER);
    Transform transform(OGRCreateCoordinateTransformation(&source, &target), &OCTDestroyCoordinateTransformation);
    Bounds extent;
    if (!transform || !transform->TransformBounds(coverage.MinX, coverage.MinY, coverage.MaxX, coverage.MaxY,
                                                    &extent.west, &extent.south, &extent.east, &extent.north, 21) ||
        !extent.valid()) return std::nullopt;
    const auto wanted = std::clamp(info.compilationScale * 0.00028, harbor::minGridMeters, 8.0);
    const auto step = std::max(wanted, std::ceil(std::max(extent.east - extent.west, extent.north - extent.south) /
                                                (maxGridSide - 4)));
    return step <= harbor::maxGridMeters ? std::optional{step} : std::nullopt;
}

struct RasterGrid {
    Point origin;
    double step;
    int width;
    int height;

    [[nodiscard]] double column(double x) const { return (x - origin.x) / step; }
    [[nodiscard]] double row(double z) const { return (z - origin.y) / step; }
    [[nodiscard]] std::size_t index(int x, int y) const { return static_cast<std::size_t>(y) * width + x; }
    [[nodiscard]] std::size_t size() const { return static_cast<std::size_t>(width) * height; }
};

bool writeBathymetry(const harbor::Mesh& mesh, const OGRSpatialReference& reference, const fs::path& path,
                     double step, std::stop_token stop) {
    const auto code = harbor::materialCode(harbor::VertexMaterial::water);
    Bounds extent;
    for (const auto& vertex : mesh.vertices) {
        if (vertex.material == code) extent.include({vertex.x, vertex.z});
    }
    if (!extent.valid()) return false;
    const RasterGrid grid{{extent.west, extent.south}, step,
                          static_cast<int>(std::ceil((extent.east - extent.west) / step)) + 1,
                          static_cast<int>(std::ceil((extent.north - extent.south) / step)) + 1};
    if (grid.width <= 0 || grid.height <= 0 || grid.width > maxGridSide || grid.height > maxGridSide) return false;

    std::vector<float> heights(grid.size(), noData);
    bool found = false;
    for (std::size_t i = 0; i < mesh.indices.size(); i += 3) {
        if (stop.stop_requested()) return false;
        const auto& a = mesh.vertices[mesh.indices[i]];
        const auto& b = mesh.vertices[mesh.indices[i + 1]];
        const auto& c = mesh.vertices[mesh.indices[i + 2]];
        if (a.material != code || b.material != code || c.material != code) continue;

        const double abx = b.x - a.x, abz = b.z - a.z;
        const double acx = c.x - a.x, acz = c.z - a.z;
        const double area = abx * acz - abz * acx;
        if (std::abs(area) < 1e-6) continue;
        const auto [minX, maxX] = std::minmax({a.x, b.x, c.x});
        const auto [minZ, maxZ] = std::minmax({a.z, b.z, c.z});
        const int x0 = std::max(0, static_cast<int>(std::floor(grid.column(minX))));
        const int x1 = std::min(grid.width - 1, static_cast<int>(std::ceil(grid.column(maxX))));
        const int y0 = std::max(0, static_cast<int>(std::floor(grid.row(minZ))));
        const int y1 = std::min(grid.height - 1, static_cast<int>(std::ceil(grid.row(maxZ))));
        for (int y = y0; y <= y1; ++y) {
            for (int x = x0; x <= x1; ++x) {
                const auto index = grid.index(x, y);
                const double dx = grid.origin.x + x * step - a.x;
                const double dz = grid.origin.y + y * step - a.z;
                const double wb = (dx * acz - dz * acx) / area;
                const double wc = (abx * dz - abz * dx) / area;
                constexpr double tolerance = 1e-5;
                if (wb < -tolerance || wc < -tolerance || wb + wc > 1 + tolerance) continue;
                const auto elevation = static_cast<float>(a.y + wb * (b.y - a.y) + wc * (c.y - a.y));
                heights[index] = std::max(heights[index], elevation);
                found = true;
            }
        }
    }
    if (!found || stop.stop_requested()) return false;

    auto* driver = GetGDALDriverManager()->GetDriverByName("GTiff");
    if (!driver) throw std::runtime_error("GeoTIFF driver for ENC relief is unavailable");
    const char* options[] = {"COMPRESS=DEFLATE", "PREDICTOR=3", nullptr};
    Dataset raster(driver->Create(path.c_str(), grid.width, grid.height, 1, GDT_Float32, options), &GDALClose);
    double transform[] = {grid.origin.x - step * 0.5, step, 0, -grid.origin.y + step * 0.5, 0, -step};
    auto* band = raster ? raster->GetRasterBand(1) : nullptr;
    if (!band || raster->SetSpatialRef(&reference) != CE_None || raster->SetGeoTransform(transform) != CE_None ||
        band->SetUnitType("m") != CE_None || band->SetNoDataValue(noData) != CE_None ||
        band->RasterIO(GF_Write, 0, 0, grid.width, grid.height, heights.data(), grid.width, grid.height,
                       GDT_Float32, 0, 0, nullptr) != CE_None) {
        throw std::runtime_error("Cannot write ENC relief raster");
    }
    CPLErrorReset();
    raster.reset();
    if (CPLGetLastErrorType() >= CE_Failure) throw std::runtime_error("Cannot close ENC relief raster");
    return true;
}

template<class T>
bool read(std::istream& input, T& value) {
    return static_cast<bool>(input.read(reinterpret_cast<char*>(&value), sizeof(T)));
}

template<class T>
void write(std::ostream& output, const T& value) {
    output.write(reinterpret_cast<const char*>(&value), sizeof(T));
}

bool validPosition(Point point) {
    return std::abs(point.x) <= worldWidth * 2 && std::abs(point.y) <= worldWidth;
}

bool loadCache(const fs::path& bundle, EncReliefData& result, std::stop_token stop) {
    std::ifstream file(bundle / "observations", std::ios::binary);
    std::array<char, cacheMagic.size()> magic{};
    std::uint32_t count{}, shorelines{}, coverageBytes{}, landBytes{}, waterBytes{};
    std::uint8_t hasDepth{};
    if (!read(file, magic) || magic != cacheMagic || !read(file, hasDepth) || hasDepth > 1 ||
        !read(file, count) || count > maxControls || !read(file, shorelines) || shorelines > maxContourSegments ||
        !read(file, coverageBytes) || coverageBytes > maxPolygonBytes ||
        !read(file, landBytes) || landBytes > maxPolygonBytes ||
        !read(file, waterBytes) || waterBytes > maxPolygonBytes) {
        return false;
    }
    result.controls.reserve(count);
    for (std::uint32_t i = 0; i < count; ++i) {
        ReliefControl control{};
        std::uint8_t kind{};
        if (stop.stop_requested() || !read(file, control.position) || !validPosition(control.position) ||
            !read(file, control.elevation) || !(std::abs(control.elevation) <= 12'000) ||
            !read(file, kind) || kind > static_cast<std::uint8_t>(ReliefControlKind::depthLimit)) return false;
        control.kind = static_cast<ReliefControlKind>(kind);
        result.controls.push_back(control);
    }
    result.shorelines.reserve(shorelines);
    for (std::uint32_t i = 0; i < shorelines; ++i) {
        ReliefContourSegment segment{};
        if (stop.stop_requested() || !read(file, segment.start) || !validPosition(segment.start) ||
            !read(file, segment.end) || !validPosition(segment.end)) return false;
        result.shorelines.push_back(segment);
    }
    result.coverageWkb.resize(coverageBytes);
    if (coverageBytes && !file.read(reinterpret_cast<char*>(result.coverageWkb.data()), coverageBytes)) return false;
    result.landWkb.resize(landBytes);
    if (landBytes && !file.read(reinterpret_cast<char*>(result.landWkb.data()), landBytes)) return false;
    result.waterWkb.resize(waterBytes);
    if (waterBytes && !file.read(reinterpret_cast<char*>(result.waterWkb.data()), waterBytes)) return false;
    if (file.peek() != std::char_traits<char>::eof() || file.bad() || stop.stop_requested()) return false;

    if (hasDepth) {
        const auto path = bundle / "depth.tif";
        if (!fs::is_regular_file(path)) return false;
        const char* drivers[] = {"GTiff", nullptr};
        Dataset raster(static_cast<GDALDataset*>(GDALOpenEx(path.c_str(), GDAL_OF_RASTER, drivers, nullptr, nullptr)),
                       &GDALClose);
        if (!raster || raster->GetRasterCount() != 1 || !raster->GetSpatialRef()) return false;
        result.rasters.push_back({path, 0.0, false, ReliefRasterKind::encDepth});
    }
    return true;
}

bool saveObservations(const fs::path& bundle, const EncReliefData& data, bool hasDepth, std::stop_token stop) {
    std::ofstream file(bundle / "observations", std::ios::binary);
    file.exceptions(std::ios::badbit | std::ios::failbit);
    write(file, cacheMagic);
    write(file, static_cast<std::uint8_t>(hasDepth));
    write(file, static_cast<std::uint32_t>(data.controls.size()));
    write(file, static_cast<std::uint32_t>(data.shorelines.size()));
    write(file, static_cast<std::uint32_t>(data.coverageWkb.size()));
    write(file, static_cast<std::uint32_t>(data.landWkb.size()));
    write(file, static_cast<std::uint32_t>(data.waterWkb.size()));
    for (const auto& control : data.controls) {
        if (stop.stop_requested()) return false;
        write(file, control.position);
        write(file, control.elevation);
        write(file, static_cast<std::uint8_t>(control.kind));
    }
    for (const auto& segment : data.shorelines) {
        if (stop.stop_requested()) return false;
        write(file, segment.start);
        write(file, segment.end);
    }
    if (!data.coverageWkb.empty()) {
        file.write(reinterpret_cast<const char*>(data.coverageWkb.data()), data.coverageWkb.size());
    }
    if (!data.landWkb.empty()) file.write(reinterpret_cast<const char*>(data.landWkb.data()), data.landWkb.size());
    if (!data.waterWkb.empty()) file.write(reinterpret_cast<const char*>(data.waterWkb.data()), data.waterWkb.size());
    file.close();
    return true;
}

fs::path prepareSource(const fs::path& privateDirectory, std::string_view name, const EncSource& source,
                       const std::vector<fs::path>& files, bool loose, std::stop_token stop) {
    if (loose) {
        // Stage the base cell and updates together so both the observations
        // and the terrain are read from the same edition of the source.
        for (const auto& file : files) {
            if (stop.stop_requested()) return {};
            fs::copy_file(file, privateDirectory / file.filename());
        }
        return privateDirectory / source.path.filename();
    }
    auto paths = extractEncArchive(source.path, privateDirectory / "contents", stop, maxExpandedArchive);
    std::ranges::sort(paths);
    if (source.archiveIndex) {
        const auto index = *source.archiveIndex;
        return index < paths.size() && paths[index].stem() == name ? paths[index] : fs::path{};
    }
    const auto found = std::ranges::find_if(paths, [&](const fs::path& path) { return path.stem() == name; });
    return found != paths.end() ? *found : fs::path{};
}

} // namespace

std::optional<EncReliefData> prepareEncRelief(const fs::path& cacheDirectory, std::string_view cell,
                                              const EncSource& source, std::stop_token stop) {
    if (source.path.empty() || stop.stop_requested()) return std::nullopt;
    const auto files = encSourceFiles(source);
    if (files.empty()) return std::nullopt;
    std::uintmax_t total = 0;
    for (const auto& file : files) {
        std::error_code error;
        const auto size = fs::file_size(file, error);
        if (error || size > maxSourceBytes - total || stop.stop_requested()) return std::nullopt;
        total += size;
    }

    const auto selector = std::string(cell) + "#" +
        (source.archiveIndex ? std::to_string(*source.archiveIndex) : std::string{});
    const auto fingerprint = encSourcesFingerprint(files, stop, {}, cacheDirectory);
    if (!source.fingerprint.empty() && fingerprint != source.fingerprint) return std::nullopt;
    const auto cache = cacheDirectory / "relief-enc-v6";
    const auto target = cache / (fingerprint + "-" + encSourcesFingerprint({}, stop, selector));
    registerGdalDrivers();
    const auto key = target.filename().string();
    EncReliefData data;
    if (loadCache(target, data, stop)) {
        data.cacheKey = key;
        return data;
    }
    if (stop.stop_requested()) return std::nullopt;
    data = {};

    fs::create_directories(cache);
    const EncStaging temporary(cache);
    const auto base = prepareSource(temporary.path(), cell, source, files, source.path.extension() == ".000", stop);
    if (base.empty() || stop.stop_requested()) return std::nullopt;
    const auto dataset = openCell(base);
    if (!dataset) return std::nullopt;
    const auto info = cellInfo(*dataset, stop);
    const auto coverage = collectCoverage(*dataset, info.longitude, stop);
    data.coverageWkb = encodePolygon(coverage, stop);
    data.landWkb = encodePolygon(collectSurface(*dataset, {"LNDARE"}, info.longitude, coverage, stop), stop);
    // Use the charted footprint even for depth ranges that dry at chart datum.
    data.waterWkb = encodePolygon(collectSurface(*dataset, {"DEPARE", "DRGARE"}, info.longitude, coverage, stop),
                                  stop);
    collectObservations(*dataset, info, data, stop);
    if (stop.stop_requested()) return std::nullopt;

    const auto bundle = temporary.path() / "ready";
    fs::create_directory(bundle);
    bool hasDepth = false;
    OGRSpatialReference projection;
    if (const auto step = encProjection(info, projection)) {
        std::optional<harbor::Mesh> mesh;
        try {
            mesh.emplace(harbor::buildTerrain(base, *step));
        } catch (const std::runtime_error&) {
            // Some cells encode observations but no complete water areas.
            // Their exact ENC controls still complement regional relief.
        }
        if (mesh && !stop.stop_requested()) hasDepth = writeBathymetry(*mesh, projection, bundle / "depth.tif", *step, stop);
    }

    if (stop.stop_requested() ||
        (!hasDepth && data.controls.empty() && data.shorelines.empty() && data.coverageWkb.empty() &&
         data.landWkb.empty() && data.waterWkb.empty()) ||
        encSourcesFingerprint(files, stop, {}, cacheDirectory) != fingerprint || !saveObservations(bundle, data, hasDepth, stop)) {
        return std::nullopt;
    }
    std::error_code error;
    fs::rename(bundle, target, error);
    if (error) {
        // A concurrent preparation may have published the same snapshot.
        EncReliefData cached;
        if (loadCache(target, cached, stop)) {
            cached.cacheKey = key;
            return cached;
        }
        if (stop.stop_requested()) return std::nullopt;
        std::error_code repair;
        fs::rename(target, temporary.path() / "damaged", repair);
        if (!repair) fs::rename(bundle, target, repair);
        if (repair) throw std::runtime_error("Cannot publish ENC relief cache: " + repair.message());
    }
    if (hasDepth) data.rasters.push_back({target / "depth.tif", 0, false, ReliefRasterKind::encDepth});
    data.cacheKey = key;
    return data;
}

std::optional<EncReliefData> prepareEncRelief(const fs::path& cacheDirectory, std::string_view cell,
                                              std::stop_token stop) {
    if (stop.stop_requested()) return std::nullopt;
    const auto id = normalizeNoaaCell(cell);
    return prepareEncRelief(cacheDirectory, id, {cacheDirectory / "noaa" / (id + ".zip"), {}, {}}, stop);
}

} // namespace chart
