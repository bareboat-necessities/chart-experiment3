#include "catalogue.hpp"
#include "enc_signals.hpp"
#include "enc_text.hpp"
#include "noaa.hpp"

#include EXPERIMENT2_ENC_HEADER
#include <chart1_patterns.hpp>
#include <portrayal.hpp>
#include <portrayal_bundle.hpp>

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
#include <set>
#include <stdexcept>
#include <syncstream>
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

PortrayalAtlas openAtlas(const std::filesystem::path& directory, const std::filesystem::path& catalogue,
                         bool offline, ChartPalette palette, std::stop_token stop) {
    try {
        return load_portrayal_atlas(directory, catalogue, true, palette);
    } catch (const std::runtime_error&) {
        if (offline || !catalogue.empty()) throw;
    }
    checkStop(stop);
    auto temporary = (directory / ".catalogue-XXXXXX").string();
    if (!mkdtemp(temporary.data())) throw std::runtime_error("Cannot create IHO catalogue staging directory");
    const auto cleanup = [](const std::string* path) {
        std::error_code error;
        std::filesystem::remove_all(*path, error);
    };
    const std::unique_ptr<const std::string, decltype(cleanup)> staging(&temporary, cleanup);
    const auto candidate = std::filesystem::path(*staging) / "bundle.zip";
    downloadPortrayalBundle(portrayal_catalogue_url, candidate, stop);
    checkStop(stop);
    auto atlas = load_portrayal_atlas(directory, candidate, true, palette);
    const auto destination = directory / "Signed101_PC_2.1.0.zip";
    std::filesystem::rename(candidate, destination);
    atlas.catalogue = destination;
    return atlas;
}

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

    void triangle(const std::array<Vertex, 3>& vertices, std::uint32_t order, bool reliefArea = false) {
        checkStop(stop_);
        const Point anchor = world(vertices[0].x, vertices[0].y);
        auto& batch = tile(anchor, order, 0);
        const auto first = static_cast<std::uint32_t>(batch.vertices.size());
        for (auto vertex : vertices) {
            const auto position = world(vertex.x, vertex.y);
            batch.bounds.include(position);
            vertex.x = static_cast<float>(position.x - batch.origin.x);
            vertex.y = static_cast<float>(position.y - batch.origin.y);
            batch.vertices.push_back(vertex);
        }
        if (reliefArea) batch.markRelief(ReliefKind::area, first);
    }

    void geometry(const std::array<Vertex, 3>& vertices, bool reliefArea = false) {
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
        triangle(vertices, paintOrder_, reliefArea);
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

    void symbol(const SymbolInstance& symbol, std::optional<ReliefKind> relief) {
        checkStop(stop_);
        const auto position = world(symbol.x, symbol.y);
        const auto cutoff = symbol.max_scale > 0
            ? static_cast<float>(symbol.max_scale * metresPerReferencePixel * stretch_) : 0;
        auto& batch = tile(position, std::numeric_limits<std::uint32_t>::max(), cutoff);
        const auto first = static_cast<std::uint32_t>(batch.vertices.size());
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
        if (relief) batch.markRelief(*relief, first);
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
        std::vector<Geometry> shapes;
        shapes.reserve(encoded.size());
        for (const auto& wkb : encoded) {
            checkStop(stop);
            auto shape = handle(GEOSGeomFromWKB_buf_r(context_, wkb.data(), wkb.size()));
            if (shape && GEOSisValid_r(context_, shape.get()) != 1) {
                shape = handle(GEOSMakeValid_r(context_, shape.get()));
            }
            if (!shape) {
                throw std::runtime_error("Cannot decode the ENC coverage geometry");
            }
            shapes.push_back(std::move(shape));
        }
        if (shapes.size() <= 1) return shapes.empty() ? handle() : std::move(shapes.front());
        // One cascaded union instead of re-unioning a growing result per polygon.
        std::vector<GEOSGeometry*> parts;
        parts.reserve(shapes.size());
        for (auto& shape : shapes) parts.push_back(shape.release());
        auto collection = handle(GEOSGeom_createCollection_r(context_, GEOS_GEOMETRYCOLLECTION, parts.data(),
                                                             static_cast<unsigned>(parts.size())));
        if (!collection) {
            for (auto* part : parts) GEOSGeom_destroy_r(context_, part);
            throw std::runtime_error("Cannot combine the ENC coverage geometry");
        }
        auto combined = handle(GEOSUnaryUnion_r(context_, collection.get()));
        if (!combined) {
            throw std::runtime_error("Cannot combine the ENC coverage geometry");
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
                tiles.triangle(vertices, 0, true);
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

struct ReliefAnchor {
    bool geographic{};
    bool otherText{};
    bool buoy{};
    unsigned topmarkSupports{};
    bool bodyMarked{};
    bool topmarkMarked{};
};

std::map<std::pair<float, float>, ReliefAnchor> reliefAnchors(const EncScene& scene) {
    std::map<std::pair<float, float>, ReliefAnchor> anchors;
    for (const auto& point : scene.points) {
        if (point.motif) continue;
        const auto field = [&](std::string_view name) -> std::string_view {
            const auto found = std::ranges::find(point.attributes, name,
                                                 &std::pair<std::string, std::string>::first);
            return found == point.attributes.end() ? std::string_view{} : std::string_view{found->second};
        };
        const auto placeClass = field("ENC_PLACE_CLASS");
        const bool geographic = placeClass.empty()
            ? reliefGeographicClass(point.acronym) && (!field("OBJNAM").empty() || !field("NOBJNM").empty())
            : reliefGeographicClass(placeClass) && !field("ENC_PLACE_NAME").empty();
        auto& anchor = anchors[{point.x, point.y}];
        anchor.geographic |= geographic;
        // The shared portrayal returns flattened sprites. If unlike text
        // sources share an anchor, omit the label rather than show an aid code.
        anchor.otherText |= !geographic;
        const bool buoy = point.acronym.starts_with("BOY") ||
                          (point.acronym == "MORFAC" && field("CATMOR") == "7");
        anchor.buoy |= buoy;
        anchor.topmarkSupports += buoy || point.acronym.starts_with("BCN") || point.acronym == "LITFLT";
    }
    return anchors;
}

} // namespace

struct CatalogueCompiler::Impl {
    Impl(const std::filesystem::path& directory, const std::filesystem::path& catalogue,
         bool offline, ChartPalette palette, std::stop_token stop)
        : engine(openAtlas(directory / "portrayal", catalogue, offline, palette, stop)),
          pixels(std::make_shared<const SymbolAtlas>(SymbolAtlas{
              std::move(engine.image.rgba), engine.image.width, engine.image.height, engine.colors.color("NODTA")})) {
        for (const auto& [name, symbol] : engine.symbols) {
            if (name.starts_with("$G_") || name.starts_with("$M_")) labels.emplace(symbol.u0, symbol.v0);
            if (name.starts_with("BOY")) buoyBodies.emplace(symbol.u0, symbol.v0);
            if (name.starts_with("TOPMAR")) topmarks.emplace(symbol.u0, symbol.v0);
        }
        for (const auto* name : {"LANDA", "LANDF", "DEPIT", "DEPVS", "DEPMS", "DEPMD", "DEPDW"}) {
            if (const auto fill = engine.colors.color(name)) reliefFills.insert(fill);
        }
    }

    PortrayalAtlas engine;
    std::shared_ptr<const SymbolAtlas> pixels;
    std::set<std::pair<float, float>> labels;
    std::set<std::pair<float, float>> buoyBodies;
    std::set<std::pair<float, float>> topmarks;
    std::set<std::uint32_t> reliefFills;
};

int prepareCatalogue(const std::filesystem::path& cacheDirectory, const std::filesystem::path& catalogue,
                     bool offline, std::stop_token stop) {
    const auto directory = cacheDirectory / "portrayal";
    const auto first = openAtlas(directory, catalogue, offline, ChartPalette::day, stop);
    checkStop(stop);
    // The archive is local now, so the remaining palettes never download.
    return !first.cache_hit + prepare_portrayal_catalogue(directory, catalogue, true);
}

CatalogueCompiler::CatalogueCompiler(const std::filesystem::path& cacheDirectory,
                                     const std::filesystem::path& catalogue, bool offline, ChartPalette palette,
                                     std::stop_token stop)
    : impl_(std::make_unique<Impl>(cacheDirectory, catalogue, offline, palette, stop)) {}

CatalogueCompiler::~CatalogueCompiler() = default;

std::shared_ptr<const SymbolAtlas> CatalogueCompiler::atlas() const {
    return impl_->pixels;
}

std::string_view CatalogueCompiler::atlasDigest() const {
    return impl_->engine.digest;
}

Chart CatalogueCompiler::compile(const std::filesystem::path& base, const PortrayalSettings& settings,
                                 std::stop_token stop, const NativePortrayalOptions& portrayal) const {
    checkStop(stop);
    // The atlas carries the prepared catalogue, so patterns and rules come
    // from memory rather than from the catalogue archive for every cell.
    auto patterns = read_chart1_patterns(impl_->engine, settings);
    patterns.palette = impl_->engine.colors;
    patterns.symbol_atlas = &impl_->engine;
    EncCellLayout layout;
    // The native renderer reads no per-feature information records.
    auto scene = read_enc(base, &layout, &patterns, settings, false);
    checkStop(stop);
    if (!settings.chart_one) {
        addFogLabels(scene);
    }
    if (!portrayal.showSoundings) scene.soundings.clear();
    auto anchors = reliefAnchors(scene);
    const auto baseTriangles = scene.triangles.size();
    std::vector<SymbolInstance> symbols;
    const auto stats = portray(scene, impl_->engine, symbols, settings, settings.chart_one);
    checkStop(stop);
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
        const std::array triangle{vertex(0), vertex(1), vertex(2)};
        // Keep the ordinary land and water background where relief has gaps.
        // Point portrayal appends light sectors and other marks to the scene.
        const bool reliefArea = i < baseTriangles && std::ranges::all_of(triangle, [&](const auto& point) {
            return impl_->reliefFills.contains(point.rgba);
        });
        tiles.geometry(triangle, reliefArea);
    }
    for (std::size_t i = 0; i + 1 < scene.lines.size(); i += 2) {
        tiles.line(scene.lines[i], scene.lines[i + 1]);
    }
    for (auto& symbol : symbols) {
        const auto glyph = std::pair{symbol.u0, symbol.v0};
        const bool text = impl_->labels.contains(glyph);
        if (portrayal.labelScale != 100 && text) {
            if (portrayal.labelScale == 0) continue;
            const auto original = symbol.max_scale > 0 ? symbol.max_scale : static_cast<float>(result.compilationScale);
            symbol.max_scale = original * (static_cast<float>(portrayal.labelScale) / 100.0F);
        }
        std::optional<ReliefKind> relief;
        if (const auto anchor = anchors.find({symbol.x, symbol.y}); anchor != anchors.end()) {
            auto& candidate = anchor->second;
            if (text && candidate.geographic && !candidate.otherText) {
                relief = ReliefKind::geographicLabel;
            } else if (candidate.buoy && !candidate.bodyMarked && impl_->buoyBodies.contains(glyph)) {
                candidate.bodyMarked = true;
                relief = ReliefKind::buoy;
            } else if (candidate.buoy && candidate.topmarkSupports == 1 && !candidate.topmarkMarked &&
                       impl_->topmarks.contains(glyph)) {
                // The shared engine lays out one body per record. Keep an
                // optional topmark only when its support is unambiguous.
                candidate.topmarkMarked = true;
                relief = ReliefKind::buoy;
            }
        }
        tiles.symbol(symbol, relief);
    }
    tiles.publish(scene.bounds);
    if (result.tiles.empty()) {
        throw std::runtime_error("The S-57 cell has no drawable catalogue features");
    }
    std::osyncstream(std::clog) << result.name << ": S-101 mapped " << stats.mapped_points << " points and "
              << stats.sounding_labels << " soundings (" << stats.unsupported_points << " unsupported points, "
              << stats.rule_errors << " rule errors, " << stats.missing_symbols << " missing symbols)\n";
    return result;
}

} // namespace chart
