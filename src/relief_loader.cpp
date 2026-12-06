#include "relief_loader.hpp"

#include "charts.hpp"
#include "enc_relief.hpp"
#include "navigation.hpp"
#include "noaa.hpp"
#include "preparation_pool.hpp"

#include <array>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <limits>
#include <locale>
#include <map>
#include <mutex>
#include <numbers>
#include <ogr_api.h>
#include <ogr_geometry.h>
#include <set>
#include <sstream>
#include <stdexcept>
#include <system_error>
#include <thread>

#include <sys/stat.h>
#include <tuple>

namespace chart {
namespace {

namespace fs = std::filesystem;
constexpr double radians = std::numbers::pi / 180.0;
constexpr double earthRadius = 6371008.8;
constexpr std::size_t maxVisible = 24;

int meshIntervals(ReliefTile tile) {
    // Keep the interior grid proportional to the detail visible at this
    // scale. ENC rings and observations refine it independently.
    if (tile.zoom >= 17) return 128;
    if (tile.zoom >= 14) return 96;
    return 64;
}

using EncReliefKey = std::tuple<std::string, fs::path, std::optional<std::size_t>, std::string>;

EncReliefKey encReliefKey(const EncReliefCell& cell) {
    return {cell.name, cell.source.path, cell.source.archiveIndex, cell.source.fingerprint};
}

auto detailResolution(const EncReliefCell& cell) {
    const auto scale = cell.compilationScale ? cell.compilationScale : std::numeric_limits<std::uint32_t>::max();
    return std::pair{scale, -static_cast<int>(cell.usageBand)};
}

auto detailRank(const EncReliefCell& cell) {
    return std::pair{detailResolution(cell), std::string_view(cell.name)};
}

Bounds segmentBounds(const ReliefContourSegment& segment) {
    Bounds bounds;
    bounds.include(segment.start);
    bounds.include(segment.end);
    return bounds;
}

struct ChartCoverage {
    OGRGeometryUniquePtr geometry;
    OGRPreparedGeometryUniquePtr index;
    Bounds bounds;
    double worldOffset{};

    bool intersects(OGRGeometry& other) const {
        return index ? OGRPreparedGeometryIntersects(index.get(), OGRGeometry::ToHandle(&other)) != 0
                     : geometry->Intersects(&other);
    }

    bool covers(Point point) const {
        if (point.x < bounds.west || point.x > bounds.east || point.y < bounds.south || point.y > bounds.north) {
            return false;
        }
        OGRPoint candidate(point.x - worldOffset, point.y);
        return intersects(candidate);
    }
};

std::optional<ChartCoverage> chartCoverage(std::span<const unsigned char> wkb, Bounds tile) {
    OGRGeometry* result{};
    if (wkb.empty() || OGRGeometryFactory::createFromWkb(wkb.data(), nullptr, &result, wkb.size()) != OGRERR_NONE) {
        return std::nullopt;
    }
    OGRGeometryUniquePtr geometry(result);
    if (!geometry || geometry->IsEmpty()) return std::nullopt;
    OGREnvelope envelope;
    geometry->getEnvelope(&envelope);
    const double center = (envelope.MinX + envelope.MaxX) * 0.5;
    const double offset = std::round((tile.center().x - center) / worldWidth) * worldWidth;
    const Bounds bounds{envelope.MinX + offset, envelope.MinY, envelope.MaxX + offset, envelope.MaxY};
    if (!tile.intersects(bounds)) return std::nullopt;
    OGRPreparedGeometryUniquePtr index(OGRCreatePreparedGeometry(OGRGeometry::ToHandle(geometry.get())));
    return ChartCoverage{std::move(geometry), std::move(index), bounds, offset};
}

void appendUncovered(ReliefContourSegment segment, std::span<const ChartCoverage> masks,
                     std::vector<ReliefContourSegment>& output) {
    const auto bounds = segmentBounds(segment);
    for (std::size_t i = 0; i < masks.size(); ++i) {
        const auto& mask = masks[i];
        if (!bounds.intersects(mask.bounds)) continue;
        OGRLineString line;
        line.addPoint(segment.start.x - mask.worldOffset, segment.start.y);
        line.addPoint(segment.end.x - mask.worldOffset, segment.end.y);
        if (!mask.intersects(line)) continue;
        OGRGeometryUniquePtr difference(line.Difference(mask.geometry.get()));
        if (!difference) continue;
        const auto append = [&](const auto& visit, const OGRGeometry& part) -> void {
            const auto type = wkbFlatten(part.getGeometryType());
            if (type == wkbLineString) {
                const auto& remaining = *part.toLineString();
                for (int p = 1; p < remaining.getNumPoints(); ++p) {
                    const Point start{remaining.getX(p - 1) + mask.worldOffset, remaining.getY(p - 1)};
                    const Point end{remaining.getX(p) + mask.worldOffset, remaining.getY(p)};
                    appendUncovered({start, end, segment.elevation}, masks.subspan(i + 1), output);
                }
            } else if (type == wkbMultiLineString || type == wkbGeometryCollection) {
                for (const auto* child : *part.toGeometryCollection()) visit(visit, *child);
            }
        };
        append(append, *difference);
        return;
    }
    output.push_back(segment);
}

double latitude(double y) {
    return std::atan(std::sinh(y / (metersPerDegree / radians))) / radians;
}

Bounds geographic(Bounds bounds) {
    return {bounds.west / metersPerDegree, latitude(bounds.south),
            bounds.east / metersPerDegree, latitude(bounds.north)};
}

struct TileRange {
    int minX, maxX, minY, maxY;
    [[nodiscard]] std::size_t count() const {
        return static_cast<std::size_t>(maxX - minX + 1) * (maxY - minY + 1);
    }
};

TileRange tileRange(Bounds bounds, int zoom) {
    const int count = 1 << zoom;
    const double span = worldWidth / count;
    const auto index = [&](double coordinate) {
        return static_cast<int>(std::floor((coordinate + worldWidth * 0.5) / span));
    };
    const int minX = index(bounds.west);
    return {minX, std::clamp(index(bounds.east), minX, minX + count - 1),
            std::clamp(index(-bounds.north), 0, count - 1),
            std::clamp(index(-bounds.south), 0, count - 1)};
}

std::vector<ReliefTile> tilesIn(Bounds bounds, int zoom) {
    const auto range = tileRange(bounds, zoom);
    const int count = 1 << zoom;
    std::vector<ReliefTile> result;
    result.reserve(range.count());
    for (int y = range.minY; y <= range.maxY; ++y) {
        for (int x = range.minX; x <= range.maxX; ++x) {
            result.push_back({zoom, (x % count + count) % count, y});
        }
    }
    return result;
}

Bounds prefetchExtent(Point center, double angle) {
    const double latitudeRadians = latitude(center.y) * radians;
    const double latitudeDelta = angle / radians;
    const double longitudeDelta = std::sin(angle) >= std::cos(latitudeRadians) ? 180.0 :
        std::asin(std::sin(angle) / std::cos(latitudeRadians)) / radians;
    return {center.x - longitudeDelta * metersPerDegree,
            mercator(0, latitudeRadians / radians - latitudeDelta).y,
            center.x + longitudeDelta * metersPerDegree,
            mercator(0, latitudeRadians / radians + latitudeDelta).y};
}

double distanceRank(ReliefTile tile, Point center) {
    const auto bounds = geographic(reliefTileBounds(tile));
    const double sine = std::sin(center.y * radians);
    const double cosine = std::cos(center.y * radians);
    const double delta = std::abs(std::remainder(bounds.center().x - center.x, 360.0));
    const double gap = std::max(0.0, delta - (bounds.east - bounds.west) * 0.5);
    const double factor = cosine * std::cos(gap * radians);
    const auto proximity = [&](double lat) { return sine * std::sin(lat) + factor * std::cos(lat); };
    const double south = bounds.south * radians;
    const double north = bounds.north * radians;
    const double closest = std::clamp(std::atan2(sine, factor), south, north);
    return 1 - std::min(1.0, std::max({proximity(closest), proximity(south), proximity(north)}));
}

void sortByDistance(std::vector<ReliefTile>& tiles, Point center) {
    std::vector<std::pair<double, ReliefTile>> ranked;
    ranked.reserve(tiles.size());
    for (const auto tile : tiles) ranked.emplace_back(distanceRank(tile, center), tile);
    std::ranges::sort(ranked);
    std::ranges::transform(ranked, tiles.begin(), &std::pair<double, ReliefTile>::second);
}

enum class Source { etopo, usgs };
constexpr std::array sources{Source::etopo, Source::usgs};

ReliefTile sourceTile(Source source, ReliefTile tile) {
    // Oversampling ETOPO's 15 arc-second grid in tiny requests yields no
    // extra detail. Neighboring fine mesh tiles share a regional crop.
    constexpr int etopoZoom = 13;
    if (source == Source::etopo && tile.zoom > etopoZoom) {
        const int shift = tile.zoom - etopoZoom;
        return {etopoZoom, tile.x >> shift, tile.y >> shift};
    }
    return tile;
}

std::string_view sourceName(Source source) { return source == Source::etopo ? "etopo" : "3dep"; }

bool usgsCoverage(ReliefTile tile) {
    if (tile.zoom < 9) return false;
    const auto area = geographic(reliefTileBounds(tile));
    constexpr std::array ranges{
        Bounds{-125, 23, -65, 50}, Bounds{-180, 50, -129, 72}, Bounds{171, 50, 180, 54},
        Bounds{-161, 18, -154, 23}, Bounds{-68, 17, -64, 19},
        Bounds{144, 13, 147, 21}, Bounds{-171, -15, -168, -10}
    };
    return std::ranges::any_of(ranges, [&](Bounds range) { return area.intersects(range); });
}

fs::path rawPath(const fs::path& cache, Source source, ReliefTile tile, std::string_view suffix) {
    return cache / "relief-v1" / sourceName(source) / std::to_string(tile.zoom) /
           std::to_string(tile.x) / (std::to_string(tile.y) + std::string(suffix));
}

bool validRaw(const fs::path& path, bool netcdf) {
    std::error_code error;
    if (!fs::is_regular_file(fs::symlink_status(path, error))) return false;
    std::ifstream input(path, std::ios::binary);
    std::array<char, 4> signature{};
    if (!input.read(signature.data(), signature.size())) return false;
    if (netcdf) {
        return signature[0] == 'C' && signature[1] == 'D' && signature[2] == 'F' &&
               (signature[3] == 1 || signature[3] == 2 || signature[3] == 5);
    }
    return signature == std::array<char, 4>{'I', 'I', 42, 0} ||
           signature == std::array<char, 4>{'M', 'M', 0, 42};
}

fs::path cachedRaw(const fs::path& cache, Source source, ReliefTile tile) {
    const auto tiff = rawPath(cache, source, tile, ".tif");
    if (validRaw(tiff, false)) return tiff;
    if (source == Source::etopo) {
        const auto netcdf = rawPath(cache, source, tile, ".nc");
        if (validRaw(netcdf, true)) return netcdf;
    }
    return {};
}

std::string etopoQuery(Bounds bounds) {
    // ETOPO's axes start half a 15 arc-second sample inside -90° and 0°.
    // Select absolute integer indices and a globally aligned stride so
    // sampling agrees across overlapping crops.
    constexpr int samplesPerDegree = 240;
    const int stride = std::max(1, static_cast<int>(std::ceil(
        std::max(bounds.east - bounds.west, bounds.north - bounds.south) * samplesPerDegree / 192)));
    const auto indices = [&](double lo, double hi, int offset, int range) {
        const int last = range * samplesPerDegree - 1;
        const double firstPixel = (lo + offset) * samplesPerDegree - 0.5;
        const double lastPixel = (hi + offset) * samplesPerDegree - 0.5;
        const int first = std::max(0, (static_cast<int>(std::floor(firstPixel / stride)) - 1) * stride);
        const int end = std::min(last, (static_cast<int>(std::ceil(lastPixel / stride)) + 1) * stride);
        return "%5B" + std::to_string(first) + ":" + std::to_string(stride) + ":" +
               std::to_string(end) + "%5D";
    };
    // XYZ tiles at zoom one and above have an edge at the Greenwich seam.
    // Keep the padded crop on the tile's longitude axis near that edge.
    const bool west = bounds.center().x < 0;
    const double lonWest = west ? bounds.west + 360 : std::max(0.0, bounds.west);
    const double lonEast = west ? std::min(0.0, bounds.east) + 360 : bounds.east;
    return "https://oceanwatch.pifsc.noaa.gov/erddap/griddap/ETOPO_2022_v1_15s.nc?z" +
           indices(bounds.south, bounds.north, 90, 180) + indices(lonWest, lonEast, 0, 360);
}

std::string usgsQuery(Bounds bounds) {
    return "https://elevation.nationalmap.gov/arcgis/rest/services/3DEPElevation/ImageServer/exportImage?bbox=" +
        std::to_string(bounds.west) + "%2C" + std::to_string(bounds.south) + "%2C" +
        std::to_string(bounds.east) + "%2C" + std::to_string(bounds.north) +
        "&bboxSR=3857&imageSR=3857&size=300%2C300&format=tiff&pixelType=F32&noData=-9999"
        "&interpolation=RSP_BilinearInterpolation&adjustAspectRatio=false&f=image";
}

class StagingDirectory {
public:
    explicit StagingDirectory(const fs::path& parent) {
        fs::create_directories(parent);
        auto pattern = (parent / ".dem-download-XXXXXX").string();
        if (!mkdtemp(pattern.data())) {
            throw std::system_error(errno, std::generic_category(), "Create relief download staging directory");
        }
        path = pattern;
    }
    ~StagingDirectory() {
        std::error_code error;
        fs::remove_all(path, error);
    }
    fs::path path;
};

fs::path fetchRaw(const fs::path& cache, Source source, ReliefTile tile, std::stop_token stop) {
    if (const auto existing = cachedRaw(cache, source, tile); !existing.empty()) return existing;
    const bool etopo = source == Source::etopo;
    const auto output = rawPath(cache, source, tile, etopo ? ".nc" : ".tif");
    auto bounds = reliefTileBounds(tile);
    const double pad = (bounds.east - bounds.west) / meshIntervals(tile) * 2;
    bounds = {bounds.west - pad, bounds.south - pad, bounds.east + pad, bounds.north + pad};
    const auto query = etopo ? etopoQuery(geographic({std::max(-worldWidth * 0.5, bounds.west),
                                                     std::max(-worldWidth * 0.5, bounds.south),
                                                     std::min(worldWidth * 0.5, bounds.east),
                                                     std::min(worldWidth * 0.5, bounds.north)})) : usgsQuery(bounds);
    const StagingDirectory staging(output.parent_path());
    const auto pending = staging.path / output.filename();
    try {
        downloadReliefRaster(query, pending, stop);
    } catch (const std::exception&) {
        if (stop.stop_requested()) return {};
        downloadReliefRaster(query, pending, stop);
    }
    if (stop.stop_requested()) return {};
    if (!validRaw(pending, etopo)) throw std::runtime_error("Relief server returned an invalid elevation raster");
    fs::rename(pending, output);
    return output;
}

} // namespace

Bounds reliefTileBounds(ReliefTile tile) {
    const double span = worldWidth / (1 << tile.zoom);
    const double west = tile.x * span - worldWidth * 0.5;
    const double north = worldWidth * 0.5 - tile.y * span;
    return {west, north - span, west + span, north};
}

ReliefSelection selectReliefTiles(View view, Point logicalSize, unsigned prefetchNm) {
    if (!(view.metersPerPixel > 0) || !std::isfinite(view.metersPerPixel)) return {};
    // Terrain can enter the screen from beyond the flat footprint. Allow for
    // the renderer's maximum elevation displacement on each vertical edge.
    if (usesRelief(view)) logicalSize.y *= 1.7;
    const auto footprint = viewportBounds(view, logicalSize, 1);
    auto zoom = static_cast<int>(std::floor(std::clamp(
        std::log2(worldWidth / (view.metersPerPixel * 384)), 1.0, 18.0)));
    while (zoom > 1 && tileRange(footprint, zoom).count() > maxVisible) --zoom;

    ReliefSelection selection{tilesIn(footprint, zoom), {}};
    const Point center{view.center.x / metersPerDegree, latitude(view.center.y)};
    sortByDistance(selection.visible, center);
    if (prefetchNm == 0) return selection;

    const double angularRadius = prefetchNm * 1852.0 / earthRadius;
    const auto nearby = prefetchExtent(view.center, angularRadius);
    const auto limit = 1 - std::cos(angularRadius);
    const std::set<ReliefTile> visible(selection.visible.begin(), selection.visible.end());
    const auto eligible = [&](ReliefTile tile) {
        return !visible.contains(tile) && distanceRank(tile, center) <= limit;
    };

    // Keep a small ring at the present resolution for the next pan. Use
    // coarser tiles for the full radius so a detailed harbour view does not
    // produce hundreds of background requests.
    const double span = worldWidth / (1 << zoom);
    const Bounds ring{std::max(nearby.west, footprint.west - span),
                      std::max(nearby.south, footprint.south - span),
                      std::min(nearby.east, footprint.east + span),
                      std::min(nearby.north, footprint.north + span)};
    selection.nearby = tilesIn(ring, zoom);
    std::erase_if(selection.nearby, [&](ReliefTile tile) { return !eligible(tile); });
    sortByDistance(selection.nearby, center);
    if (selection.nearby.size() > 8) selection.nearby.resize(8);

    int coarse = std::min(zoom, 7);
    while (coarse > 1 && tileRange(nearby, coarse).count() > maxVisible) --coarse;
    for (const auto tile : tilesIn(nearby, coarse)) {
        if (eligible(tile) && std::ranges::find(selection.nearby, tile) == selection.nearby.end()) {
            selection.nearby.push_back(tile);
        }
    }
    sortByDistance(selection.nearby, center);
    return selection;
}

class ReliefLoader::Impl {
public:
    Impl(PreparationPool& preparation, fs::path cacheDirectory, bool offline, bool viewportOnly, unsigned prefetchNm,
         std::function<void()> wake)
        : preparation_(preparation), cache_(std::move(cacheDirectory)), offline_(offline), viewportOnly_(viewportOnly),
          prefetchNm_(viewportOnly ? 0 : prefetchNm), wake_(std::move(wake)) {
        for (std::size_t i = 0; i < sources.size(); ++i) {
            downloaders_[i] = std::jthread([this, i](std::stop_token stop) { load(i, stop); });
        }
    }

    ~Impl() {
        cancel();
        std::unique_lock lock(mutex_);
        changed_.wait(lock, [&] { return preparing_ == 0; });
    }

    bool request(View view, Point size, bool encBusy, bool enabled, std::span<const EncReliefCell> cells) {
        const auto selection = enabled ? selectReliefTiles(view, size, prefetchNm_) : ReliefSelection{};
        std::vector<ReliefTile> ids = selection.visible;
        ids.insert(ids.end(), selection.nearby.begin(), selection.nearby.end());
        const std::lock_guard lock(mutex_);
        if (cancelled_) return false;
        if (encBusy && !encBusy_) {
            for (const auto& tile : ordered_) stopDownloads(*tile);
        }
        encBusy_ = encBusy;
        auto visible = selection.visible;
        std::ranges::sort(visible);
        const bool changed = visible_ != visible;
        if (ids != ids_ || changed) {
            std::map<ReliefTile, std::shared_ptr<Tile>> next;
            std::vector<std::shared_ptr<Tile>> ordered;
            ordered.reserve(ids.size());
            for (const auto id : ids) {
                const auto found = tiles_.find(id);
                auto tile = found == tiles_.end() ? std::make_shared<Tile>(id) : found->second;
                const bool onScreen = std::ranges::binary_search(visible, id);
                if (!onScreen && tile->visible) {
                    tile->prepareStop.request_stop();
                }
                tile->visible = onScreen;
                next.emplace(id, tile);
                ordered.push_back(std::move(tile));
            }
            for (const auto& old : ordered_) {
                if (!next.contains(old->id)) {
                    stopDownloads(*old);
                    old->prepareStop.request_stop();
                }
            }
            ids_ = std::move(ids);
            visible_ = std::move(visible);
            tiles_ = std::move(next);
            ordered_ = std::move(ordered);
        }
        const auto oldEnc = enc_;
        enc_.clear();
        if (enabled) {
            std::vector<std::pair<double, const EncReliefCell*>> candidates;
            for (const auto& cell : cells) {
                if (!cell.bounds.valid() || !std::ranges::any_of(visible_, [&](ReliefTile tile) {
                    return intersects(cell.bounds, tile);
                })) continue;
                const auto x = view.center.x + std::remainder(cell.bounds.center().x - view.center.x, worldWidth);
                const double xGap = std::max(0.0, std::abs(x - view.center.x) - (cell.bounds.east - cell.bounds.west) / 2);
                const double yGap = std::max({0.0, cell.bounds.south - view.center.y, view.center.y - cell.bounds.north});
                candidates.emplace_back(std::hypot(xGap, yGap), &cell);
            }
            std::ranges::sort(candidates, {}, [](const auto& item) {
                return std::tuple{item.first, detailRank(*item.second), item.second->source.path,
                                  item.second->source.archiveIndex};
            });
            std::set<EncReliefKey> selected;
            for (const auto& [distance, candidate] : candidates) {
                const auto& cell = *candidate;
                const auto key = encReliefKey(cell);
                if (!selected.insert(key).second) continue;
                const auto found = std::ranges::find_if(oldEnc, [&](const auto& retained) {
                    return retained->key == key;
                });
                enc_.push_back(found != oldEnc.end() ? *found : std::make_shared<EncPart>(cell));
            }
        }
        for (const auto& cell : oldEnc) {
            if (std::ranges::find(enc_, cell) == enc_.end()) cell->stop.request_stop();
        }
        if (changed || enc_ != oldEnc) publish();
        schedulePreparation();
        changed_.notify_all();
        return changed;
    }

    std::optional<ReliefUpdate> take() {
        const std::lock_guard lock(mutex_);
        return std::exchange(update_, std::nullopt);
    }

    void wait() {
        std::unique_lock lock(mutex_);
        changed_.wait(lock, [&] { return cancelled_ || ready(); });
    }

    void cancel() {
        const std::lock_guard lock(mutex_);
        if (cancelled_) return;
        cancelled_ = true;
        for (const auto& tile : ordered_) {
            stopDownloads(*tile);
            tile->prepareStop.request_stop();
        }
        for (const auto& cell : enc_) cell->stop.request_stop();
        for (auto& worker : downloaders_) worker.request_stop();
        changed_.notify_all();
    }

private:
    enum class Phase { unchecked, missing, loading, done };

    struct Part {
        Phase phase{Phase::unchecked};
        fs::path path;
        std::stop_source stop;
    };

    struct MeshInput {
        struct Layer {
            std::pair<std::uint32_t, int> resolution;
            std::shared_ptr<const EncReliefData> data;

            bool operator==(const Layer&) const = default;
        };

        std::vector<ReliefRaster> rasters;
        std::vector<Layer> enc;

        bool operator==(const MeshInput& other) const {
            return enc == other.enc && std::ranges::equal(rasters, other.rasters, {},
                                                         &ReliefRaster::path, &ReliefRaster::path);
        }
    };

    struct Tile {
        explicit Tile(ReliefTile tile) : id(tile) {}
        ReliefTile id;
        bool visible{};
        std::array<Part, sources.size()> parts;
        MeshInput prepared;
        std::shared_ptr<const ReliefMesh> mesh;
        std::stop_source prepareStop;
    };

    struct EncPart {
        explicit EncPart(EncReliefCell value) : cell(std::move(value)), key(encReliefKey(cell)) {}
        EncReliefCell cell;
        EncReliefKey key;
        std::shared_ptr<const EncReliefData> data;
        std::stop_source stop;
        bool done{};
    };

    static void stopDownloads(Tile& tile) {
        for (auto& part : tile.parts) part.stop.request_stop();
    }

    bool active(const Tile& tile) const {
        const auto current = tiles_.find(tile.id);
        return current != tiles_.end() && current->second.get() == &tile;
    }

    static Bounds tileWithHalo(ReliefTile id) {
        const auto tile = reliefTileBounds(id);
        const double halo = (tile.east - tile.west) / meshIntervals(id) * 2;
        return {tile.west - halo, tile.south - halo, tile.east + halo, tile.north + halo};
    }

    static bool intersects(Bounds cell, ReliefTile id) {
        const auto tile = tileWithHalo(id);
        const double shift = std::round((tile.center().x - cell.center().x) / worldWidth) * worldWidth;
        return tile.intersects({cell.west + shift, cell.south, cell.east + shift, cell.north});
    }

    MeshInput inputs(const Tile& tile) const {
        MeshInput result;
        std::vector<const EncPart*> detail;
        for (const auto& cell : enc_) {
            if (cell->data && intersects(cell->cell.bounds, tile.id)) detail.push_back(cell.get());
        }
        std::ranges::sort(detail, [](const auto* left, const auto* right) {
            const auto a = detailRank(left->cell);
            const auto b = detailRank(right->cell);
            return a != b ? a < b : left->key < right->key;
        });
        for (const auto* cell : detail) {
            result.enc.push_back({detailResolution(cell->cell), cell->data});
            const auto& rasters = cell->data->rasters;
            result.rasters.insert(result.rasters.end(), rasters.begin(), rasters.end());
        }
        if (!tile.parts[1].path.empty()) {
            result.rasters.push_back({tile.parts[1].path, 0, true, ReliefRasterKind::landDem});
        }
        if (!tile.parts[0].path.empty()) result.rasters.push_back({tile.parts[0].path, 0, false});
        return result;
    }

    static bool needsMesh(const Tile& tile, const MeshInput& input) {
        return tile.prepared != input;
    }

    bool canPrepareMesh(const Tile& tile) const {
        // Headless preparation and snapshots consume the final mesh. Let
        // independent tile downloads and ENC rasters settle first so the
        // same mesh does not have to be built once per incoming source.
        if (!viewportOnly_) return true;
        if (std::ranges::any_of(tile.parts, [](const auto& part) { return part.phase != Phase::done; })) {
            return false;
        }
        return std::ranges::none_of(enc_, [&](const auto& cell) {
            return !cell->done && intersects(cell->cell.bounds, tile.id);
        });
    }

    bool ready() const {
        return std::ranges::all_of(enc_, [](const auto& cell) { return cell->done; }) &&
               std::ranges::all_of(visible_, [&](ReliefTile id) {
            const auto& tile = *tiles_.at(id);
            return std::ranges::all_of(tile.parts, [](const auto& part) { return part.phase == Phase::done; }) &&
                   !needsMesh(tile, inputs(tile));
        });
    }

    void publish() {
        const bool notify = !update_;
        update_.emplace();
        update_->visible = visible_;
        update_->ready = ready();
        for (const auto id : visible_) {
            if (const auto& mesh = tiles_.at(id)->mesh) update_->meshes.emplace_back(id, mesh);
        }
        if (notify && wake_) wake_();
    }

    std::shared_ptr<Tile> nextPart(std::size_t source) {
        for (const auto& tile : ordered_) {
            if (tile->parts[source].phase == Phase::unchecked) return tile;
        }
        if (!encBusy_) {
            for (const auto& tile : ordered_) {
                if (tile->parts[source].phase == Phase::missing) return tile;
            }
        }
        return {};
    }

    void load(std::size_t index, std::stop_token shutdown) {
        const Source source = sources[index];
        std::unique_lock lock(mutex_);
        std::shared_ptr<Tile> tile;
        bool warned = false;
        std::chrono::steady_clock::time_point retryAfter{};
        while (changed_.wait(lock, shutdown, [&] { return (tile = nextPart(index)) != nullptr; })) {
            if (shutdown.stop_requested()) return;
            auto& part = tile->parts[index];
            const bool checking = part.phase == Phase::unchecked;
            part.phase = Phase::loading;
            part.stop = std::stop_source{};
            const auto token = part.stop.get_token();
            const std::stop_callback cancelJob(shutdown, [source = part.stop]() mutable { source.request_stop(); });
            const bool available = source == Source::etopo || usgsCoverage(tile->id);
            const bool onScreen = tile->visible;
            const auto id = tile->id;
            const auto requested = sourceTile(source, id);
            lock.unlock();
            fs::path path;
            bool exact = false;
            try {
                if (checking) {
                    path = cachedRaw(cache_, source, id);
                    if (path.empty() && requested != id) path = cachedRaw(cache_, source, requested);
                    exact = !path.empty();
                    if (!exact && onScreen) {
                        auto parent = requested;
                        while (parent.zoom > 1 && path.empty()) {
                            parent = {parent.zoom - 1, parent.x / 2, parent.y / 2};
                            path = cachedRaw(cache_, source, parent);
                        }
                    }
                } else if (available && std::chrono::steady_clock::now() >= retryAfter) {
                    path = fetchRaw(cache_, source, requested, token);
                }
            } catch (const std::exception& error) {
                if (!token.stop_requested()) {
                    retryAfter = std::chrono::steady_clock::now() + std::chrono::seconds(30);
                    if (!warned) {
                        std::cerr << "Relief " << sourceName(source) << ": " << error.what() << '\n';
                        warned = true;
                    }
                }
            }
            lock.lock();
            if (shutdown.stop_requested()) return;
            if (!active(*tile)) continue;
            if (!path.empty()) part.path = std::move(path);
            const bool missing = available && !offline_ && ((checking && !exact) || token.stop_requested());
            part.phase = missing ? Phase::missing : Phase::done;
            if (tile->visible && ready()) publish();
            schedulePreparation();
            changed_.notify_all();
        }
    }

    std::shared_ptr<Tile> nextMesh() {
        for (const auto& tile : ordered_) {
            if (!tile->visible || preparingTiles_.contains(tile->id) || !canPrepareMesh(*tile)) continue;
            if (needsMesh(*tile, inputs(*tile))) return tile;
        }
        return {};
    }

    std::shared_ptr<EncPart> nextEnc() {
        // These sources are already on disk. Their visible relief work can
        // run while the ENC downloader warms areas outside the current view.
        const auto found = std::ranges::find_if(enc_, [&](const auto& cell) {
            return !cell->done && !preparingCells_.contains(cell->key);
        });
        return found != enc_.end() ? *found : nullptr;
    }

    // The coordinator, download workers and finishing jobs call this with
    // mutex_ held. No preparation worker waits for a download or another job.
    void schedulePreparation() {
        while (!cancelled_ && preparing_ < preparation_.size()) {
            if (auto tile = nextMesh()) {
                tile->prepareStop = std::stop_source{};
                preparingTiles_.insert(tile->id);
                try {
                    preparation_.post(PreparationPriority::visibleRelief, [this, tile] { prepareMesh(*tile); });
                } catch (...) {
                    preparingTiles_.erase(tile->id);
                    throw;
                }
            } else if (auto cell = nextEnc()) {
                cell->stop = std::stop_source{};
                preparingCells_.insert(cell->key);
                try {
                    preparation_.post(PreparationPriority::visibleRelief, [this, cell] { prepareEnc(cell); });
                } catch (...) {
                    preparingCells_.erase(cell->key);
                    throw;
                }
            } else {
                break;
            }
            ++preparing_;
        }
    }

    void preparationFinished() {
        --preparing_;
        changed_.notify_all();
        schedulePreparation();
    }

    void prepareEnc(const std::shared_ptr<EncPart>& cell) {
        const auto token = cell->stop.get_token();
        std::optional<EncReliefData> data;
        try {
            if (!token.stop_requested()) {
                const auto& source = cell->cell.source;
                data = source.path.empty() ? prepareEncRelief(cache_, cell->cell.name, token)
                                           : prepareEncRelief(cache_, cell->cell.name, source, token);
            }
        } catch (const std::exception& error) {
            if (!token.stop_requested()) std::cerr << "ENC relief " << cell->cell.name << ": " << error.what() << '\n';
        }
        const std::lock_guard lock(mutex_);
        if (!cancelled_ && !token.stop_requested() && std::ranges::find(enc_, cell) != enc_.end()) {
            if (data) cell->data = std::make_shared<const EncReliefData>(std::move(*data));
            cell->done = true;
            if (ready()) publish();
        }
        preparingCells_.erase(cell->key);
        preparationFinished();
    }

    // Names every input of a mesh, so a stored mesh is reused only when the
    // tile, rasters and prepared ENC data are all unchanged.
    static std::optional<std::string> meshCacheKey(ReliefTile tile, const MeshInput& input) {
        std::ostringstream key;
        key.imbue(std::locale::classic());
        key.precision(std::numeric_limits<double>::max_digits10);
        key << RELIEF_MESH_VERSION << '|' << tile.zoom << ',' << tile.x << ',' << tile.y << '|' << meshIntervals(tile);
        for (const auto& raster : input.rasters) {
            struct stat info {};
            if (::stat(raster.path.c_str(), &info) != 0) return std::nullopt;
            // The change time identifies a replaced raster even if its size and modification time match.
            key << '|' << raster.path.string() << ':' << info.st_size << ':' << info.st_mtim.tv_sec << '.'
                << info.st_mtim.tv_nsec << ':' << info.st_ctim.tv_sec << '.' << info.st_ctim.tv_nsec << ':'
                << raster.offsetMeters << ':' << raster.landOnly << ':'
                << static_cast<int>(raster.kind);
        }
        for (const auto& layer : input.enc) {
            if (!layer.data || layer.data->cacheKey.empty()) return std::nullopt;
            key << '|' << layer.resolution.first << ',' << layer.resolution.second << ':' << layer.data->cacheKey;
        }
        return key.str();
    }

    static ReliefMesh buildMesh(ReliefTile tile, const MeshInput& input, std::stop_token stop) {
        const auto limit = tileWithHalo(tile);
        const auto centerX = limit.center().x;
        const auto rebase = [centerX](Point point) {
            point.x = centerX + std::remainder(point.x - centerX, worldWidth);
            return point;
        };
        std::vector<ReliefControl> controls;
        std::vector<ReliefContourSegment> shorelines;
        std::vector<ChartCoverage> coverage;
        std::vector<ReliefSurfaceMask> surfaceMasks;
        std::size_t finerCount = 0;
        for (std::size_t cell = 0; cell < input.enc.size(); ++cell) {
            if (stop.stop_requested()) return {};
            const auto& [resolution, data] = input.enc[cell];
            if (cell == 0 || resolution != input.enc[cell - 1].resolution) finerCount = coverage.size();
            const auto finer = std::span(coverage).first(finerCount);
            if (!data->landWkb.empty() || !data->waterWkb.empty()) {
                surfaceMasks.push_back({data->landWkb, data->waterWkb});
            }
            for (auto point : data->controls) {
                point.position = rebase(point.position);
                const auto p = point.position;
                if (p.x >= limit.west && p.x <= limit.east && p.y >= limit.south && p.y <= limit.north &&
                    std::ranges::none_of(finer, [&](const auto& mask) { return mask.covers(p); })) {
                    controls.push_back(point);
                }
            }
            for (auto segment : data->shorelines) {
                const double dx = std::remainder(segment.end.x - segment.start.x, worldWidth);
                segment.start = rebase(segment.start);
                segment.end.x = segment.start.x + dx;
                if (limit.intersects(segmentBounds(segment))) appendUncovered(segment, finer, shorelines);
            }
            if (resolution != input.enc.back().resolution) {
                auto mask = chartCoverage(data->coverageWkb, limit);
                if (!mask) mask = chartCoverage(data->landWkb, limit);
                if (mask) coverage.push_back(std::move(*mask));
            }
        }
        return prepareReliefMesh(reliefTileBounds(tile), input.rasters, meshIntervals(tile), stop,
                                 controls, shorelines, surfaceMasks);
    }

    void prepareMesh(Tile& tile) {
        std::unique_lock lock(mutex_);
        const auto token = tile.prepareStop.get_token();
        if (!cancelled_ && !token.stop_requested() && active(tile) && tile.visible && canPrepareMesh(tile)) {
            // Collect the newest inputs as the task starts. A fast-arriving
            // second raster can refine the mesh without building it twice.
            auto input = inputs(tile);
            lock.unlock();
            std::shared_ptr<const ReliefMesh> mesh;
            std::string error;
            try {
                if (!input.rasters.empty() || !input.enc.empty()) {
                    // Reuse a mesh built from identical inputs in this or an earlier session.
                    const auto key = meshCacheKey(tile.id, input);
                    const auto file = key ? cache_ / "relief-mesh-v1" / (encSourcesFingerprint({}, token, *key) + ".mesh")
                                          : fs::path{};
                    auto stored = file.empty() ? std::nullopt : readReliefMesh(file);
                    auto result = stored ? std::move(*stored) : buildMesh(tile.id, input, token);
                    if (!stored && !file.empty() && !token.stop_requested()) {
                        try {
                            writeReliefMesh(file, result);
                        } catch (const std::exception&) {
                            // The mesh cache is optional; keep the mesh that was built.
                        }
                    }
                    if (!result.indices.empty() || !result.shorelines.empty()) {
                        mesh = std::make_shared<ReliefMesh>(std::move(result));
                    }
                }
            } catch (const std::exception& failure) {
                error = failure.what();
            }
            lock.lock();
            if (!cancelled_ && !token.stop_requested() && active(tile) && tile.visible) {
                if (!error.empty() && !warnedMesh_) {
                    std::cerr << "Relief mesh: " << error << '\n';
                    warnedMesh_ = true;
                }
                // Show the first complete mesh while any newer inputs wait.
                // Keep an existing mesh until a replacement uses those inputs.
                const bool latest = input == inputs(tile);
                if (latest || (mesh && !tile.mesh)) {
                    tile.prepared = std::move(input);
                    tile.mesh = std::move(mesh);
                    publish();
                }
            }
        }
        preparingTiles_.erase(tile.id);
        preparationFinished();
    }

    PreparationPool& preparation_;
    fs::path cache_;
    bool offline_;
    bool viewportOnly_;
    unsigned prefetchNm_;
    std::function<void()> wake_;
    std::mutex mutex_;
    std::condition_variable_any changed_;
    bool encBusy_{true};
    bool cancelled_{};
    bool warnedMesh_{};
    std::size_t preparing_{};
    std::vector<ReliefTile> ids_, visible_;
    std::map<ReliefTile, std::shared_ptr<Tile>> tiles_;
    std::vector<std::shared_ptr<Tile>> ordered_;
    std::vector<std::shared_ptr<EncPart>> enc_;
    std::set<ReliefTile> preparingTiles_;
    std::set<EncReliefKey> preparingCells_;
    std::optional<ReliefUpdate> update_;
    std::array<std::jthread, sources.size()> downloaders_;
};

ReliefLoader::ReliefLoader(PreparationPool& preparation, fs::path cacheDirectory,
                           bool offline, bool viewportOnly, unsigned prefetchNm,
                           std::function<void()> wake)
    : impl_(std::make_unique<Impl>(preparation, std::move(cacheDirectory), offline, viewportOnly, prefetchNm,
                                  std::move(wake))) {}

ReliefLoader::~ReliefLoader() = default;

bool ReliefLoader::requestViewport(View view, Point logicalSize, bool encBusy, bool enabled,
                                   std::span<const EncReliefCell> encCells) {
    return impl_->request(view, logicalSize, encBusy, enabled, encCells);
}

std::optional<ReliefUpdate> ReliefLoader::take() { return impl_->take(); }
void ReliefLoader::wait() { impl_->wait(); }
void ReliefLoader::cancel() { impl_->cancel(); }

} // namespace chart
