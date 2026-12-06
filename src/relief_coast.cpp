#include "relief_coast.hpp"

#include <geos_c.h>
#include <ogr_geometry.h>

#include <map>
#include <stdexcept>

namespace chart {
namespace {

struct Context {
    GEOSContextHandle_t handle{GEOS_init_r()};

    Context() {
        if (!handle) throw std::runtime_error("Cannot initialize ENC coastal geometry");
    }
    ~Context() { GEOS_finish_r(handle); }
    Context(const Context&) = delete;
    Context& operator=(const Context&) = delete;
};

struct GeometryDeleter {
    GEOSContextHandle_t context{};

    void operator()(GEOSGeometry* shape) const { GEOSGeom_destroy_r(context, shape); }
};

using Geometry = std::unique_ptr<GEOSGeometry, GeometryDeleter>;

struct PreparedDeleter {
    GEOSContextHandle_t context{};

    void operator()(const GEOSPreparedGeometry* shape) const { GEOSPreparedGeom_destroy_r(context, shape); }
};

using Prepared = std::unique_ptr<const GEOSPreparedGeometry, PreparedDeleter>;

struct Area {
    Geometry geometry;
    Prepared prepared;
    Bounds bounds;
};

class TranslateToTile : public OGRDefaultGeometryVisitor {
public:
    explicit TranslateToTile(Point offset) : offset_(offset) {}

    void visit(OGRPoint* point) override {
        point->setX(point->getX() + offset_.x);
        point->setY(point->getY() + offset_.y);
    }

private:
    Point offset_;
};

std::array<Point, 4> corners(Bounds bounds) {
    return {{{bounds.west, bounds.south}, {bounds.east, bounds.south},
             {bounds.east, bounds.north}, {bounds.west, bounds.north}}};
}

double signedArea(std::array<Point, 3> points) {
    const auto [a, b, c] = points;
    return (b.x - a.x) * (c.y - a.y) - (c.x - a.x) * (b.y - a.y);
}

} // namespace

class ReliefCoast::Impl {
public:
    Impl(Bounds tile, std::span<const ReliefSurfaceMask> masks, std::stop_token stop) {
        const auto origin = tile.center();
        const auto halfWidth = (tile.east - tile.west) * 0.5;
        const auto halfHeight = (tile.north - tile.south) * 0.5;
        tile_ = {-halfWidth, -halfHeight, halfWidth, halfHeight};
        // Keep neighboring samples available for elevation and normal interpolation.
        constexpr double padding = 1.25;
        const Bounds clipBounds{-halfWidth * padding, -halfHeight * padding,
                                halfWidth * padding, halfHeight * padding};
        const auto clip = polygon(corners(clipBounds));
        Geometry land, water, claimed;
        for (const auto& mask : masks) {
            if (stop.stop_requested()) return;
            auto dry = decode(mask.landWkb, origin, clipBounds, clip.get());
            auto wet = decode(mask.waterWkb, origin, clipBounds, clip.get());
            // Resolve the finer charts first, and prefer explicit land when
            // a single chart encodes overlapping land and water polygons.
            dry = difference(std::move(dry), claimed.get());
            wet = difference(difference(std::move(wet), claimed.get()), dry.get());
            land = unite(std::move(land), std::move(dry));
            water = unite(std::move(water), std::move(wet));
            if (land && water) {
                claimed = checked(GEOSUnion_r(handle(), land.get(), water.get()), "combine ENC surface coverage");
            } else {
                const auto* single = land ? land.get() : water.get();
                if (single) claimed = checked(GEOSGeom_clone_r(handle(), single), "copy ENC surface coverage");
            }
        }
        land_ = prepare(polygonal(std::move(land)));
        water_ = prepare(polygonal(std::move(water)));
        if (land_.geometry && water_.geometry) {
            const auto dryEdge = checked(GEOSBoundary_r(handle(), land_.geometry.get()), "find charted land boundary");
            const auto wetEdge = checked(GEOSBoundary_r(handle(), water_.geometry.get()), "find charted water boundary");
            auto coast = checked(GEOSIntersection_r(handle(), dryEdge.get(), wetEdge.get()), "find charted shoreline");
            if (GEOSGeom_getDimensions_r(handle(), coast.get()) == 1) coast_ = prepare(std::move(coast));
        }
        const auto extent = polygon(corners(tile_));
        if (covers(land_, extent.get())) uniform_ = ReliefMaterial::land;
        if (covers(water_, extent.get())) uniform_ = ReliefMaterial::water;
    }

    bool empty() const { return !land_.geometry && !water_.geometry; }
    ReliefMaterial uniformMaterial() const { return uniform_; }

    ReliefMaterial materialAt(Point local) const {
        const Bounds pointBounds{local.x, local.y, local.x, local.y};
        if (uniform_ != ReliefMaterial::inferred &&
            local.x >= tile_.west && local.x <= tile_.east && local.y >= tile_.south && local.y <= tile_.north) {
            return uniform_;
        }
        const bool dry = land_.bounds.intersects(pointBounds);
        const bool wet = water_.bounds.intersects(pointBounds);
        if (!dry && !wet) return ReliefMaterial::inferred;
#if GEOS_VERSION_MAJOR > 3 || (GEOS_VERSION_MAJOR == 3 && GEOS_VERSION_MINOR >= 12)
        if (dry && GEOSPreparedIntersectsXY_r(handle(), land_.prepared.get(), local.x, local.y) == 1) {
            return ReliefMaterial::land;
        }
        if (wet && GEOSPreparedIntersectsXY_r(handle(), water_.prepared.get(), local.x, local.y) == 1) {
            return ReliefMaterial::water;
        }
#else
        const auto query = point(local);
        if (dry && covers(land_, query.get())) return ReliefMaterial::land;
        if (wet && covers(water_, query.get())) return ReliefMaterial::water;
#endif
        return ReliefMaterial::inferred;
    }

    std::vector<bool> cutCells(int intervals) const {
        std::vector<bool> cells(static_cast<std::size_t>(intervals) * intervals);
        const auto step = (tile_.east - tile_.west) / intervals;
        const auto markRing = [&](const GEOSGeometry* ring) {
            const auto* sequence = GEOSGeom_getCoordSeq_r(handle(), ring);
            unsigned int count{};
            if (!GEOSCoordSeq_getSize_r(handle(), sequence, &count)) {
                throw std::runtime_error("Cannot read an ENC boundary ring");
            }
            Point prior{};
            // Include both neighboring squares when an edge falls on a grid
            // line. Extra candidates are cheap and go through exact clipping.
            constexpr double margin = 0.00001;
            const auto gridCell = [&](double v) { return static_cast<int>(std::floor(v)); };
            for (unsigned int i = 0; i < count; ++i) {
                Point point;
                if (!GEOSCoordSeq_getXY_r(handle(), sequence, i, &point.x, &point.y)) {
                    throw std::runtime_error("Cannot read an ENC boundary vertex");
                }
                point = {(point.x - tile_.west) / step, (tile_.north - point.y) / step};
                if (i != 0) {
                    const auto [minY, maxY] = std::minmax(prior.y, point.y);
                    const double dy = point.y - prior.y;
                    const int first = std::max(0, gridCell(minY - margin));
                    const int last = std::min(intervals - 1, gridCell(maxY + margin));
                    for (int row = first; row <= last; ++row) {
                        const auto at = [&](double y) {
                            return std::lerp(prior.x, point.x, std::clamp((y - prior.y) / dy, 0.0, 1.0));
                        };
                        const double a = dy == 0 ? prior.x : at(row - margin);
                        const double b = dy == 0 ? point.x : at(row + 1 + margin);
                        const int left = std::max(0, gridCell(std::min(a, b) - margin));
                        const int right = std::min(intervals - 1, gridCell(std::max(a, b) + margin));
                        for (int col = left; col <= right; ++col) cells[row * intervals + col] = true;
                    }
                }
                prior = point;
            }
        };
        for (const auto* area : {&land_, &water_}) {
            if (!area->geometry) continue;
            visitPolygons(area->geometry.get(), [&](const GEOSGeometry* polygon) {
                markRing(GEOSGetExteriorRing_r(handle(), polygon));
                for (int i = 0; i < GEOSGetNumInteriorRings_r(handle(), polygon); ++i) {
                    markRing(GEOSGetInteriorRingN_r(handle(), polygon, i));
                }
            });
        }
        return cells;
    }

    std::optional<std::vector<CoastalFace>> split(std::array<Point, 3> vertices, int column, int row,
                                                  int intervals) const {
        const auto& [land, water] = clipBlock(column, row, intervals);
        Bounds bounds;
        for (const auto vertex : vertices) bounds.include(vertex);
        const bool dry = land.bounds.intersects(bounds);
        const bool wet = water.bounds.intersects(bounds);
        if (!dry && !wet) return std::nullopt;
        auto triangle = polygon(vertices);
        if (dry && covers(land, triangle.get())) return std::vector{oriented(vertices, ReliefMaterial::land)};
        if (wet && covers(water, triangle.get())) return std::vector{oriented(vertices, ReliefMaterial::water)};
        const bool meetsLand = dry && intersects(land, triangle.get());
        const bool meetsWater = wet && intersects(water, triangle.get());
        if (!meetsLand && !meetsWater) return std::nullopt;

        std::vector<CoastalFace> faces;
        const auto partition = [&](const Area& area, ReliefMaterial material) {
            const auto overlap = checked(GEOSIntersection_r(handle(), triangle.get(), area.geometry.get()),
                                         "clip relief to charted surface");
            if (GEOSGeom_getDimensions_r(handle(), overlap.get()) != 2) return;
            triangulate(overlap.get(), material, faces);
            triangle = difference(std::move(triangle), area.geometry.get());
        };
        if (meetsLand) partition(land, ReliefMaterial::land);
        if (meetsWater && triangle) partition(water, ReliefMaterial::water);
        if (faces.empty()) return std::nullopt;
        if (triangle) triangulate(triangle.get(), ReliefMaterial::inferred, faces);
        return faces;
    }

    double shorelineDistance(Point local, double limit) const {
        if (!coast_.geometry || !coast_.bounds.intersects(
                {local.x - limit, local.y - limit, local.x + limit, local.y + limit})) return limit;
        const auto query = point(local);
        double distance{};
        if (!GEOSPreparedDistance_r(handle(), coast_.prepared.get(), query.get(), &distance)) return limit;
        return std::min(limit, distance);
    }

private:
    const std::array<Area, 2>& clipBlock(int column, int row, int intervals) const {
        constexpr int side = 8;
        const auto key = std::tuple{column / side, row / side, intervals};
        const auto [entry, inserted] = blocks_.try_emplace(key);
        if (!inserted) return entry->second;
        const double step = (tile_.east - tile_.west) / intervals;
        const double x = tile_.west + (column / side * side) * step;
        const double y = tile_.north - (row / side * side) * step;
        // Keep cut triangles away from block edges so all blocks reproduce
        // the same exact boundary, even along a shared grid edge.
        const auto clip = polygon(corners({x - step, y - (side + 1) * step, x + (side + 1) * step, y + step}));
        for (const auto* area : {&land_, &water_}) {
            if (intersects(*area, clip.get())) {
                entry->second[area == &land_ ? 0 : 1] = prepare(polygonal(checked(
                    GEOSIntersection_r(handle(), area->geometry.get(), clip.get()), "crop coastal grid block")));
            }
        }
        return entry->second;
    }

    GEOSContextHandle_t handle() const { return context_.handle; }

    Geometry checked(GEOSGeometry* shape, const char* operation) const {
        if (!shape) throw std::runtime_error(std::string("Cannot ") + operation);
        return Geometry(shape, {handle()});
    }

    Geometry point(Point local) const {
        return checked(GEOSGeom_createPointFromXY_r(handle(), local.x, local.y), "create relief sample point");
    }

    Geometry polygon(std::span<const Point> points) const {
        const auto count = static_cast<unsigned int>(points.size());
        auto* sequence = GEOSCoordSeq_create_r(handle(), count + 1, 2);
        if (!sequence) throw std::runtime_error("Cannot allocate a relief polygon");
        for (unsigned int i = 0; i <= count; ++i) {
            const auto& [x, y] = points[i % count];
            if (!GEOSCoordSeq_setX_r(handle(), sequence, i, x) ||
                !GEOSCoordSeq_setY_r(handle(), sequence, i, y)) {
                GEOSCoordSeq_destroy_r(handle(), sequence);
                throw std::runtime_error("Cannot set a relief polygon vertex");
            }
        }
        auto ring = checked(GEOSGeom_createLinearRing_r(handle(), sequence), "create relief polygon ring");
        return checked(GEOSGeom_createPolygon_r(handle(), ring.release(), nullptr, 0), "create relief polygon");
    }

    Geometry decode(std::span<const unsigned char> wkb, Point origin, Bounds limit, const GEOSGeometry* clip) const {
        if (wkb.empty()) return {};
        OGRGeometry* result{};
        if (OGRGeometryFactory::createFromWkb(wkb.data(), nullptr, &result, wkb.size()) != OGRERR_NONE) return {};
        const OGRGeometryUniquePtr shape(result);
        if (!shape || shape->IsEmpty()) return {};
        OGREnvelope envelope;
        shape->getEnvelope(&envelope);
        const auto x = (envelope.MinX + envelope.MaxX) * 0.5;
        const auto shift = std::round((origin.x - x) / worldWidth) * worldWidth;
        const Point offset{shift - origin.x, -origin.y};
        if (!limit.intersects({envelope.MinX + offset.x, envelope.MinY + offset.y,
                              envelope.MaxX + offset.x, envelope.MaxY + offset.y})) return {};
        TranslateToTile translate(offset);
        shape->accept(&translate);
        auto local = checked(shape->exportToGEOS(handle()), "decode charted surface polygon");
        if (GEOSisValid_r(handle(), local.get()) != 1) return {};
        return polygonal(checked(GEOSIntersection_r(handle(), local.get(), clip), "crop charted surface to relief tile"));
    }

    Geometry difference(Geometry subject, const GEOSGeometry* mask) const {
        if (!subject || !mask) return subject;
        auto result = checked(GEOSDifference_r(handle(), subject.get(), mask), "resolve overlapping ENC surfaces");
        if (GEOSisEmpty_r(handle(), result.get()) == 1) return {};
        return result;
    }

    Geometry unite(Geometry a, Geometry b) const {
        if (!a) return b;
        if (!b) return a;
        return checked(GEOSUnion_r(handle(), a.get(), b.get()), "join ENC surface polygons");
    }

    template <class Visitor>
    void visitPolygons(const GEOSGeometry* shape, const Visitor& visit) const {
        const auto type = GEOSGeomTypeId_r(handle(), shape);
        if (type == GEOS_POLYGON) {
            if (GEOSisEmpty_r(handle(), shape) == 0) visit(shape);
        } else if (type == GEOS_MULTIPOLYGON || type == GEOS_GEOMETRYCOLLECTION) {
            for (int i = 0; i < GEOSGetNumGeometries_r(handle(), shape); ++i) {
                visitPolygons(GEOSGetGeometryN_r(handle(), shape, i), visit);
            }
        }
    }

    Geometry polygonal(Geometry shape) const {
        if (!shape || GEOSisEmpty_r(handle(), shape.get()) == 1) return {};
        const auto type = GEOSGeomTypeId_r(handle(), shape.get());
        if (type == GEOS_POLYGON || type == GEOS_MULTIPOLYGON) return shape;
        std::vector<Geometry> polygons;
        visitPolygons(shape.get(), [&](const GEOSGeometry* part) {
            polygons.push_back(checked(GEOSGeom_clone_r(handle(), part), "copy clipped ENC polygon"));
        });
        if (polygons.empty()) return {};
        if (polygons.size() == 1) return std::move(polygons.front());
        std::vector<GEOSGeometry*> parts;
        parts.reserve(polygons.size());
        for (auto& part : polygons) parts.push_back(part.release());
        return checked(GEOSGeom_createCollection_r(handle(), GEOS_MULTIPOLYGON, parts.data(),
            static_cast<unsigned int>(parts.size())), "collect clipped ENC polygons");
    }

    Area prepare(Geometry shape) const {
        if (!shape || GEOSisEmpty_r(handle(), shape.get()) == 1) return {};
        Bounds bounds;
        if (!GEOSGeom_getXMin_r(handle(), shape.get(), &bounds.west) ||
            !GEOSGeom_getYMin_r(handle(), shape.get(), &bounds.south) ||
            !GEOSGeom_getXMax_r(handle(), shape.get(), &bounds.east) ||
            !GEOSGeom_getYMax_r(handle(), shape.get(), &bounds.north)) {
            throw std::runtime_error("Cannot bound charted surface geometry");
        }
        Prepared prepared(GEOSPrepare_r(handle(), shape.get()), {handle()});
        if (!prepared) throw std::runtime_error("Cannot index charted surface geometry");
        return {std::move(shape), std::move(prepared), bounds};
    }

    bool covers(const Area& area, const GEOSGeometry* geometry) const {
        return area.prepared && GEOSPreparedCovers_r(handle(), area.prepared.get(), geometry) == 1;
    }

    bool intersects(const Area& area, const GEOSGeometry* geometry) const {
        return area.prepared && GEOSPreparedIntersects_r(handle(), area.prepared.get(), geometry) == 1;
    }

    static CoastalFace oriented(std::array<Point, 3> points, ReliefMaterial material) {
        if (signedArea(points) < 0) std::swap(points[1], points[2]);
        return {points, material};
    }

    void triangulate(const GEOSGeometry* shape, ReliefMaterial material, std::vector<CoastalFace>& faces) const {
        const auto emit = [&](const GEOSGeometry* triangle) {
            const auto* ring = GEOSGetExteriorRing_r(handle(), triangle);
            const auto* coordinates = GEOSGeom_getCoordSeq_r(handle(), ring);
            std::array<Point, 3> points;
            for (unsigned int i = 0; i < points.size(); ++i) {
                if (!GEOSCoordSeq_getX_r(handle(), coordinates, i, &points[i].x) ||
                    !GEOSCoordSeq_getY_r(handle(), coordinates, i, &points[i].y)) {
                    throw std::runtime_error("Cannot read clipped relief triangle");
                }
            }
            if (signedArea(points) != 0) faces.push_back(oriented(points, material));
        };
        visitPolygons(shape, [&](const GEOSGeometry* part) {
            const auto* ring = GEOSGetExteriorRing_r(handle(), part);
            if (GEOSGetNumInteriorRings_r(handle(), part) == 0 && GEOSGetNumCoordinates_r(handle(), ring) == 4) {
                emit(part);
                return;
            }
            const auto triangles = checked(GEOSConstrainedDelaunayTriangulation_r(handle(), part),
                                           "triangulate charted coastal relief");
            visitPolygons(triangles.get(), emit);
        });
    }

    Context context_;
    Bounds tile_;
    Area land_, water_, coast_;
    mutable std::map<std::tuple<int, int, int>, std::array<Area, 2>> blocks_;
    ReliefMaterial uniform_{ReliefMaterial::inferred};
};

ReliefCoast::ReliefCoast(Bounds tile, std::span<const ReliefSurfaceMask> masks, std::stop_token stop) {
    if (!masks.empty()) impl_ = std::make_unique<Impl>(tile, masks, stop);
}

ReliefCoast::~ReliefCoast() = default;

bool ReliefCoast::empty() const { return !impl_ || impl_->empty(); }

ReliefMaterial ReliefCoast::uniformMaterial() const {
    return impl_ ? impl_->uniformMaterial() : ReliefMaterial::inferred;
}

ReliefMaterial ReliefCoast::materialAt(Point local) const {
    return impl_ ? impl_->materialAt(local) : ReliefMaterial::inferred;
}

std::vector<bool> ReliefCoast::cutCells(int intervals) const {
    return impl_ ? impl_->cutCells(intervals) : std::vector<bool>{};
}

std::optional<std::vector<CoastalFace>> ReliefCoast::split(std::array<Point, 3> local, int column, int row,
                                                          int intervals) const {
    return impl_ ? impl_->split(local, column, row, intervals) : std::nullopt;
}

double ReliefCoast::shorelineDistance(Point local, double limit) const {
    return impl_ ? impl_->shorelineDistance(local, limit) : limit;
}

} // namespace chart
