#include "relief_mesh.hpp"

#include "relief_coast.hpp"

#include "elevation_raster.hpp"
#include "gdal_registration.hpp"
#include "xxhash64.hpp"

#include <array>
#include <algorithm>
#include <type_traits>
#include <fstream>
#include <cstring>
#include <charconv>
#include <cstdlib>
#include <gdal_priv.h>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <tuple>
#include <functional>
#include <cmath>
#include <ogr_spatialref.h>
#include <sys/stat.h>
#include <unistd.h>
#include <thread>
#include <utility>

namespace chart {
namespace {

namespace fs = std::filesystem;
using Dataset = std::unique_ptr<GDALDataset, decltype(&GDALClose)>;

constexpr int maxGridIntervals = 128;
constexpr int maxNetCdfDimension = 2048;
constexpr float maxElevation = 12'000.0F;
constexpr float missing = std::numeric_limits<float>::quiet_NaN();

std::optional<std::array<double, 2>> axisRange(const char* metadata) {
    if (!metadata) return std::nullopt;
    std::string_view range{metadata};
    if (!range.starts_with('{') || !range.ends_with('}')) return std::nullopt;
    range.remove_prefix(1);
    range.remove_suffix(1);
    const auto comma = range.find(',');
    if (comma == std::string_view::npos) return std::nullopt;
    std::array<double, 2> result{};
    const std::array endpoints{range.substr(0, comma), range.substr(comma + 1)};
    for (std::size_t i = 0; i < endpoints.size(); ++i) {
        auto endpoint = endpoints[i];
        const auto start = endpoint.find_first_not_of(' ');
        if (start == std::string_view::npos) return std::nullopt;
        endpoint.remove_prefix(start);
        const auto end = endpoint.data() + endpoint.size();
        const auto parsed = std::from_chars(endpoint.data(), end, result[i]);
        if (parsed.ec != std::errc{} || parsed.ptr != end || !std::isfinite(result[i])) return std::nullopt;
    }
    return result[0] < result[1] ? std::optional{result} : std::nullopt;
}

void alignEtopoGrid(GDALDataset& input, std::array<double, 6>& transform, double targetLongitude) {
    const int width = input.GetRasterXSize();
    const int height = input.GetRasterYSize();
    const auto longitude = axisRange(input.GetMetadataItem("longitude#actual_range"));
    const auto latitude = axisRange(input.GetMetadataItem("latitude#actual_range"));
    if (longitude && latitude && width > 1 && height > 1) {
        // Subset coordinate ranges describe the first and last sample centers.
        // GDAL uses them as cell edges for this ERDDAP dataset's node_offset.
        const auto stepX = ((*longitude)[1] - (*longitude)[0]) / (width - 1);
        const auto stepY = ((*latitude)[1] - (*latitude)[0]) / (height - 1);
        transform = {(*longitude)[0] - stepX * 0.5, stepX, 0.0, (*latitude)[1] + stepY * 0.5, 0.0, -stepY};
    }
    // ERDDAP reports 0..360 longitudes. Use the world copy nearest the target tile.
    const auto center = transform[0] + transform[1] * width * 0.5;
    transform[0] -= std::round((center - targetLongitude) / 360.0) * 360.0;
}

const OGRSpatialReference& spatialReference(int epsg) {
    // Looking up a projection in the PROJ database is slow. Keep one per
    // thread, as GDAL does not share these objects across threads safely.
    thread_local std::map<int, OGRSpatialReference> references;
    auto [found, inserted] = references.try_emplace(epsg);
    if (inserted) {
        if (found->second.importFromEPSG(epsg) != OGRERR_NONE) {
            references.erase(found);
            throw std::runtime_error("Cannot initialize EPSG:" + std::to_string(epsg));
        }
    }
    return found->second;
}

std::string fileIdentity(const fs::path& path) {
    struct stat status{};
    if (::stat(path.c_str(), &status) != 0) {
        throw std::runtime_error("Cannot read NOAA NetCDF relief grid " + path.string());
    }
    // Copying or touching a file cannot set its change time, so a replaced
    // download always has a new identity.
    return std::to_string(status.st_size) + "-" + std::to_string(status.st_mtim.tv_sec) + "." +
           std::to_string(status.st_mtim.tv_nsec) + "-" + std::to_string(status.st_ctim.tv_sec) + "." +
           std::to_string(status.st_ctim.tv_nsec);
}

// A converted grid. When the download's directory cannot be written, the
// conversion is a temporary file kept only while one mesh samples it.
class ConvertedGrid {
public:
    ConvertedGrid() = default;
    ConvertedGrid(fs::path path, bool temporary) : path_(std::move(path)), temporary_(temporary) {}
    ConvertedGrid(ConvertedGrid&& other) noexcept
        : path_(std::move(other.path_)), temporary_(std::exchange(other.temporary_, false)) {}
    ConvertedGrid& operator=(ConvertedGrid&&) = delete;
    ~ConvertedGrid() {
        if (!temporary_) return;
        std::error_code ignored;
        fs::remove(path_, ignored);
    }
    const fs::path& path() const { return path_; }

private:
    fs::path path_;
    bool temporary_{};
};

// Experiment 1 samples GeoTIFF or HGT. ERDDAP serves signed NOAA elevation
// samples in NetCDF, so copy the numeric band and georeference it. The copy
// is kept beside the download, named by the download's size, modification and
// change times, and reused until the download is replaced, instead of being
// converted again for every mesh built from it.
ConvertedGrid netCdfAsGeoTiff(const fs::path& source, double targetLongitude, std::stop_token stop) {
    registerGdalDrivers();
    const auto identity = fileIdentity(source);
    constexpr std::array<const char*, 2> drivers{"netCDF", nullptr};
    Dataset input(static_cast<GDALDataset*>(GDALOpenEx(source.c_str(), GDAL_OF_RASTER,
                  drivers.data(), nullptr, nullptr)), &GDALClose);
    auto* tiff = GetGDALDriverManager()->GetDriverByName("GTiff");
    std::array<double, 6> transform{};
    if (!input || !tiff || input->GetRasterCount() != 1 ||
        input->GetRasterXSize() > maxNetCdfDimension || input->GetRasterYSize() > maxNetCdfDimension ||
        input->GetGeoTransform(transform.data()) != CE_None) {
        throw std::runtime_error("Invalid NOAA NetCDF relief grid " + source.string());
    }
    const bool geographic = !input->GetSpatialRef() || input->GetSpatialRef()->IsGeographic();
    if (geographic) alignEtopoGrid(*input, transform, targetLongitude);

    // The world copy chosen for the target also selects the converted file.
    const auto suffix = ".x" + std::to_string(std::llround(transform[0] * 1e6)) + ".tif";
    auto output = source;
    output += "." + identity + suffix;
    std::error_code error;
    if (fs::is_regular_file(output, error)) return {output, false};
    // A read-only cache converts into the system temporary directory for each mesh.
    const auto directory = source.has_parent_path() ? source.parent_path() : fs::path{"."};
    const bool shared = ::access(directory.c_str(), W_OK) == 0;
    const auto unique = ".partial-" + std::to_string(::getpid()) + "-" +
                        std::to_string(std::hash<std::thread::id>{}(std::this_thread::get_id()));
    auto partial = output;
    partial += unique;
    // Experiment 1 recognizes GeoTIFF rasters by their extension.
    if (!shared) partial = fs::temp_directory_path() / (source.filename().string() + "." + identity + unique + suffix);
    const auto discard = [&] { fs::remove(partial, error); };
    const auto progress = [](double, const char*, void* token) {
        return static_cast<int>(!static_cast<const std::stop_token*>(token)->stop_requested());
    };
    {
        Dataset raster(tiff->CreateCopy(partial.c_str(), input.get(), false, nullptr, progress, &stop), &GDALClose);
        if (stop.stop_requested()) {
            raster.reset();
            discard();
            return {};
        }
        if (!raster) {
            discard();
            throw std::runtime_error("Cannot decode NOAA NetCDF relief grid " + source.string());
        }
        if (raster->SetGeoTransform(transform.data()) != CE_None) {
            raster.reset();
            discard();
            throw std::runtime_error("Cannot position NOAA NetCDF relief grid " + source.string());
        }
        // ERDDAP's ETOPO grid longitude and latitude are WGS 84 even when
        // the response omits a `grid_mapping` variable.
        if (!raster->GetSpatialRef() && raster->SetSpatialRef(&spatialReference(4326)) != CE_None) {
            raster.reset();
            discard();
            throw std::runtime_error("Cannot georeference NOAA NetCDF relief grid " + source.string());
        }
        // GDAL reports write failures while it closes the dataset.
        CPLErrorReset();
        raster.reset();
        if (CPLGetLastErrorType() >= CE_Failure) {
            discard();
            throw std::runtime_error("Cannot write the converted relief grid " + output.string());
        }
    }
    if (fileIdentity(source) != identity) {
        discard();
        throw std::runtime_error("NOAA NetCDF relief grid changed while converting " + source.string());
    }
    if (!shared) return {partial, true};
    fs::rename(partial, output, error);
    if (error) {
        discard();
        throw std::runtime_error("Cannot store the converted relief grid " + output.string());
    }
    // Remove conversions of earlier downloads of this grid.
    const auto prefix = source.filename().string() + ".";
    for (const auto& entry : fs::directory_iterator(source.parent_path(), error)) {
        const auto name = entry.path().filename().string();
        if (name.starts_with(prefix) && name.ends_with(suffix) && entry.path() != output &&
            name.find(".partial-") == std::string::npos) {
            std::error_code ignored;
            fs::remove(entry.path(), ignored);
        }
    }
    return {output, false};
}

// Match the diagonal and area-weighted face normals in Experiment 1's Surface.
// The halo gives each boundary vertex the same incident faces as the next tile.
using Face = std::array<std::uint32_t, 3>;

struct ElevationGrid {
    int width;
    double step;
    std::vector<float> elevation;
    std::vector<float> dry;
    std::vector<float> wet;
    std::vector<ReliefMaterial> material;

    std::uint32_t index(int x, int y) const { return static_cast<std::uint32_t>(y * width + x); }

    std::array<Face, 2> faces(int x, int y) const {
        const auto nw = index(x, y);
        const auto ne = index(x + 1, y);
        const auto sw = index(x, y + 1);
        const auto se = index(x + 1, y + 1);
        return {{Face{nw, sw, ne}, Face{ne, sw, se}}};
    }

    bool available(Face face) const {
        return std::ranges::all_of(face, [&](auto vertex) { return std::isfinite(elevation[vertex]); });
    }

    float interpolate(Point point, ReliefMaterial kind) const {
        const auto& values = kind == ReliefMaterial::land ? dry :
                             kind == ReliefMaterial::water ? wet : elevation;
        const double x = std::clamp(point.x / step + (width - 1) * 0.5, 0.0, width - 1.0);
        const double y = std::clamp((width - 1) * 0.5 - point.y / step, 0.0, width - 1.0);
        const int col = std::min(static_cast<int>(x), width - 2);
        const int row = std::min(static_cast<int>(y), width - 2);
        const double fx = x - col, fy = y - row;
        const std::array weights{(1 - fx) * (1 - fy), fx * (1 - fy), (1 - fx) * fy, fx * fy};
        const std::array indices{index(col, row), index(col + 1, row), index(col, row + 1), index(col + 1, row + 1)};
        double height = 0, weight = 0;
        for (std::size_t i = 0; i < indices.size(); ++i) {
            if (const float value = values[indices[i]]; std::isfinite(value)) {
                height += weights[i] * value;
                weight += weights[i];
            }
        }
        return weight > 0 ? static_cast<float>(height / weight) : 0.0F;
    }
};

float coastalHeight(float height, const ReliefCoast& coast, Point position, double step) {
    // Taper the display surface to the shared charted coast. Leave measured
    // heights to the observation pass, including drying heights on water.
    if (!std::isfinite(height) || height == 0) return 0.0F;
    const auto fraction = coast.shorelineDistance(position, step) / step;
    const auto weight = fraction * fraction * (3 - 2 * fraction);
    return static_cast<float>(height * weight);
}

ElevationGrid sample(Bounds tile, std::span<const ReliefRaster> rasters, int intervals, std::stop_token stop,
                     const ReliefCoast& coast, const std::vector<bool>& cut) {
    const auto step = (tile.east - tile.west) / intervals;
    const bool modulate = std::ranges::any_of(rasters, [](const ReliefRaster& source) {
        return source.kind == ReliefRasterKind::encDepth;
    }) && std::ranges::any_of(rasters, [](const ReliefRaster& source) {
        return source.kind == ReliefRasterKind::regional && !source.landOnly;
    });
    // Modulate the normal-computation halo as well as the visible knots.
    // An extra input ring makes this neighborhood identical across tiles.
    const int halo = modulate ? 2 : 1;
    const int width = intervals + 1 + halo * 2;
    const auto count = static_cast<std::size_t>(width) * width;
    std::vector<ReliefMaterial> material(count, ReliefMaterial::inferred);
    const auto position = [step, halo, intervals](int x, int y) {
        return Point{(x - halo - intervals * 0.5) * step, (intervals * 0.5 + halo - y) * step};
    };
    const auto cell = [&](int x, int y) {
        return cut[static_cast<std::size_t>(y) * intervals + x];
    };
    if (!coast.empty()) {
        for (int y = 0; y < width; ++y) {
            if (stop.stop_requested()) return {};
            for (int x = 0; x < width; ++x) {
                const int col = x - halo, row = y - halo;
                const auto i = static_cast<std::size_t>(y) * width + x;
                // A horizontal grid edge can only cross a ring in a square
                // touching the edge. Reuse the previous classification elsewhere.
                const bool reuse = !cut.empty() && col > 0 && col <= intervals && row > 0 && row < intervals &&
                                   !cell(col - 1, row - 1) && !cell(col - 1, row);
                material[i] = reuse ? material[i - 1] : coast.materialAt(position(x, y));
            }
        }
    }
    std::vector<float> regional(count, missing);
    std::vector<float> land(count, missing);
    std::vector<float> surveyedLand(count, missing);
    std::vector<float> charted(count, missing);
    std::vector<const ReliefRaster*> regionalSource(modulate ? count : 0);
    std::vector<const ReliefRaster*> chartSource(modulate ? count : 0);
    std::size_t missingSurface = count;
    std::size_t missingLand = count;
    std::size_t missingSurveyedLand = count;
    std::size_t missingCharted = count;
    const auto& webMercator = spatialReference(3857);
    for (const auto& source : rasters) {
        if (stop.stop_requested()) return {};
        const bool encoded = source.kind == ReliefRasterKind::encDepth;
        const bool landDem = source.kind == ReliefRasterKind::landDem;
        const bool landOnly = !encoded && (landDem || source.landOnly);
        auto& remaining = encoded ? missingCharted : landDem ? missingSurveyedLand : landOnly ? missingLand : missingSurface;
        if (!encoded && missingCharted == 0 && (landOnly || !modulate)) continue;
        if (remaining == 0) continue;
        std::optional<ConvertedGrid> converted;
        if (source.path.extension() == ".nc") {
            converted.emplace(netCdfAsGeoTiff(source.path, tile.center().x / metersPerDegree, stop));
        }
        const auto& path = converted ? converted->path() : source.path;
        if (stop.stop_requested()) return {};
        const std::array input{harbor::ElevationRaster{path, source.offsetMeters}};
        const auto elevations = harbor::sampleElevationRasters(input, webMercator, tile.west - halo * step,
            -(tile.north + halo * step), step, width, width);
        auto& target = encoded ? charted : landDem ? surveyedLand : landOnly ? land : regional;
        for (std::size_t i = 0; i < count; ++i) {
            const float value = elevations[i];
            // A land polygon is stronger evidence than a wet sample from
            // its own resampled grid or from a less detailed chart.
            if (encoded && material[i] == ReliefMaterial::land) continue;
            if (!std::isfinite(target[i]) && std::abs(value) <= maxElevation && (!landOnly || value >= 0)) {
                target[i] = value;
                if (modulate && !landOnly) (encoded ? chartSource : regionalSource)[i] = &source;
                --remaining;
            }
        }
    }
    const auto chartDepth = [&](std::size_t i) {
        if (std::isfinite(charted[i])) {
            // Compare curvature, not heights, so vertical datum offsets
            // cancel. Only adjust wholly submerged overlapping neighborhoods.
            // Encoded soundings, contours and shoal constraints pin the mesh later.
            if (!modulate || !(charted[i] < 0 && regional[i] < 0)) return charted[i];
            const auto water = [](float value) { return std::isfinite(value) && value < 0; };
            double correction = 0;
            for (const auto neighbor : {i - 1, i + 1, i - width, i + width}) {
                if (!water(charted[neighbor]) || !water(regional[neighbor])) return charted[i];
                // A stencil spanning two files might pick up a datum seam.
                if (chartSource[neighbor] != chartSource[i] || regionalSource[neighbor] != regionalSource[i]) {
                    return charted[i];
                }
                correction += (static_cast<double>(regional[i]) - regional[neighbor]) -
                              (static_cast<double>(charted[i]) - charted[neighbor]);
            }
            const auto limit = std::min(1.5, -static_cast<double>(charted[i]) * 0.25);
            return charted[i] + static_cast<float>(std::clamp(correction * 0.35 / 4.0, -limit, limit));
        }
        return missing;
    };
    const int gridWidth = intervals + 3;
    ElevationGrid grid{gridWidth, step, {}, {}, {}, {}};
    const auto gridSize = static_cast<std::size_t>(gridWidth) * gridWidth;
    grid.elevation.reserve(gridSize);
    if (!coast.empty()) {
        grid.dry.reserve(gridSize);
        grid.wet.reserve(gridSize);
        grid.material.reserve(gridSize);
    }
    for (int y = halo - 1; y <= intervals + halo + 1; ++y) {
        if (stop.stop_requested()) return {};
        for (int x = halo - 1; x <= intervals + halo + 1; ++x) {
            const auto i = static_cast<std::size_t>(y) * width + x;
            const auto depth = chartDepth(i);
            const auto kind = material[i];
            float height = regional[i];
            if (std::isfinite(depth)) height = depth;
            else if (std::isfinite(surveyedLand[i]) && (surveyedLand[i] > 0 || !(regional[i] < 0))) {
                height = surveyedLand[i];
            } else if (std::isfinite(land[i]) && !(regional[i] < 0)) {
                height = land[i];
            }
            if (!coast.empty()) {
                const auto dry = kind == ReliefMaterial::water ? missing :
                    std::isfinite(surveyedLand[i]) ? surveyedLand[i] :
                    std::isfinite(land[i]) ? land[i] : regional[i] >= 0 ? regional[i] : missing;
                const auto wet = kind == ReliefMaterial::land ? missing :
                    std::isfinite(depth) ? depth : regional[i] <= 0 ? regional[i] : missing;
                grid.dry.push_back(dry);
                grid.wet.push_back(wet);
                grid.material.push_back(kind);
                if (kind != ReliefMaterial::inferred) {
                    const int col = x - halo, row = y - halo;
                    const bool nearCoast = cut.empty() || col <= 0 || col >= intervals || row <= 0 || row >= intervals ||
                        cell(col - 1, row - 1) || cell(col, row - 1) || cell(col - 1, row) || cell(col, row);
                    const float elevation = kind == ReliefMaterial::land ? dry : wet;
                    height = nearCoast ? coastalHeight(elevation, coast, position(x, y), step) :
                             std::isfinite(elevation) ? elevation : 0.0F;
                }
            }
            grid.elevation.push_back(height);
        }
    }
    return grid;
}

using Normal = std::array<double, 3>;

std::vector<Normal> normals(const ElevationGrid& grid, std::stop_token stop) {
    std::vector<Normal> result(grid.elevation.size());
    for (int y = 0; y + 1 < grid.width; ++y) {
        if (stop.stop_requested()) return {};
        for (int x = 0; x + 1 < grid.width; ++x) {
            for (const auto face : grid.faces(x, y)) {
                if (!grid.available(face)) continue;
                const auto [a, b, c] = face;
                const auto offset = [&](std::uint32_t i) -> Normal {
                    const auto index = static_cast<int>(i);
                    const auto origin = static_cast<int>(a);
                    return {(index % grid.width - origin % grid.width) * grid.step,
                            (origin / grid.width - index / grid.width) * grid.step,
                            grid.elevation[i] - static_cast<double>(grid.elevation[a])};
                };
                const auto [bx, by, bz] = offset(b);
                const auto [cx, cy, cz] = offset(c);
                const Normal normal{by * cz - bz * cy, bz * cx - bx * cz, bx * cy - by * cx};
                for (const auto vertex : face) {
                    for (std::size_t axis = 0; axis < normal.size(); ++axis) result[vertex][axis] += normal[axis];
                }
            }
        }
    }
    return result;
}

Face meshFace(const ElevationGrid& grid, Face face) {
    const auto width = static_cast<std::uint32_t>(grid.width);
    for (auto& i : face) i = (i / width - 1) * (width - 2) + (i % width - 1);
    return face;
}

double cross(Point a, Point b) {
    return a.x * b.y - a.y * b.x;
}

std::optional<std::pair<Point, Point>> clippedLine(const ReliefContourSegment& segment, Point origin,
                                                    double half) {
    const Point start{std::remainder(segment.start.x - origin.x, worldWidth), segment.start.y - origin.y};
    const Point offset{std::remainder(segment.end.x - segment.start.x, worldWidth), segment.end.y - segment.start.y};
    if (!std::isfinite(start.x) || !std::isfinite(start.y) || !std::isfinite(offset.x) ||
        !std::isfinite(offset.y) || (offset.x == 0 && offset.y == 0)) return std::nullopt;

    double first = 0, last = 1;
    const auto axis = [&](double coordinate, double delta) {
        if (delta == 0) return std::abs(coordinate) <= half;
        const auto [a, b] = std::minmax({(-half - coordinate) / delta, (half - coordinate) / delta});
        first = std::max(first, a);
        last = std::min(last, b);
        return first < last;
    };
    if (!axis(start.x, offset.x) || !axis(start.y, offset.y) || first >= last) return std::nullopt;
    return std::pair{Point{start.x + offset.x * first, start.y + offset.y * first},
                     Point{start.x + offset.x * last, start.y + offset.y * last}};
}

constexpr std::size_t maxShorelineVertices = 200'000;

void appendShorelines(ReliefMesh& mesh, std::span<const ReliefContourSegment> shorelines,
                      std::stop_token stop) {
    const double half = (mesh.bounds.east - mesh.bounds.west) * 0.5;
    for (const auto& shoreline : shorelines) {
        if (stop.stop_requested() || mesh.shorelines.size() >= maxShorelineVertices) return;
        if (const auto line = clippedLine(shoreline, mesh.origin, half)) {
            const auto [start, end] = *line;
            mesh.shorelines.push_back({static_cast<float>(start.x), static_cast<float>(start.y), 0, 0, 0, 1});
            mesh.shorelines.push_back({static_cast<float>(end.x), static_cast<float>(end.y), 0, 0, 0, 1});
            mesh.minimumElevation = std::min(mesh.minimumElevation, 0.0F);
            mesh.maximumElevation = std::max(mesh.maximumElevation, 0.0F);
        }
    }
}

ReliefMesh shorelineWithoutSurface(Bounds tile, std::span<const ReliefContourSegment> shorelines,
                                  std::stop_token stop) {
    ReliefMesh mesh{tile, tile.center(), {}, {}};
    appendShorelines(mesh, shorelines, stop);
    if (stop.stop_requested() || mesh.shorelines.empty()) return {};
    return mesh;
}

// Refine only the grid cells hit by charted observations. Subdividing both
// faces at a shared edge keeps the regular mesh connected.
class RefinedSurface {
public:
    RefinedSurface(ReliefMesh& mesh, const ElevationGrid& grid)
        : mesh_(mesh), grid_(grid), side_(grid.width - 3), half_(side_ * grid.step * 0.5) {}

    void partition(const ReliefCoast& coast, const std::vector<bool>& cut, std::stop_token stop) {
        for (int cell = 0; cell < side_ * side_; ++cell) {
            if (stop.stop_requested()) return;
            if (!cut[cell]) continue;
            const auto faces = grid_.faces(cell % side_ + 1, cell / side_ + 1);
            std::vector<Face> pieces;
            for (const auto gridFace : faces) {
                const auto face = meshFace(grid_, gridFace);
                std::array<Point, 3> points;
                for (std::size_t i = 0; i < face.size(); ++i) {
                    const auto& vertex = mesh_.vertices[face[i]];
                    points[i] = {vertex.x, vertex.y};
                }
                if (const auto split = coast.split(points, cell % side_, cell / side_, side_)) {
                    for (const auto& piece : *split) {
                        if (piece.material == ReliefMaterial::inferred && !grid_.available(gridFace)) continue;
                        Face indices;
                        for (std::size_t i = 0; i < indices.size(); ++i) {
                            indices[i] = coastVertex(piece.points[i], piece.material, coast);
                        }
                        if (indices[0] != indices[1] && indices[1] != indices[2] && indices[2] != indices[0]) {
                            pieces.push_back(indices);
                        }
                    }
                } else if (grid_.available(gridFace)) {
                    Face inferred;
                    for (std::size_t i = 0; i < inferred.size(); ++i) {
                        inferred[i] = coastVertex(points[i], ReliefMaterial::inferred, coast);
                    }
                    pieces.push_back(inferred);
                }
            }
            refinements_.emplace(cell, std::move(pieces));
        }
    }

    void add(const ReliefControl& control, bool nominalShoreline = false) {
        if (!std::isfinite(control.position.x) || !std::isfinite(control.position.y) ||
            !std::isfinite(control.elevation) || std::abs(control.elevation) > maxElevation) return;
        constexpr std::size_t maxControls = 16'384;
        if (measurements_.size() >= maxControls) return;

        auto position = local(control.position);
        const double margin = grid_.step * tolerance;
        if (std::abs(position.x) > half_ + margin || std::abs(position.y) > half_ + margin) return;
        position.x = std::clamp(position.x, -half_, half_);
        position.y = std::clamp(position.y, -half_, half_);

        auto hits = locate(position);
        if (!nominalShoreline) {
            // Soundings and depth contours belong to the seabed, including
            // charted drying heights. A water observation cannot deform land.
            std::erase_if(hits, [&](const Hit& hit) {
                return mesh_.vertices[hit.face.front()].material == ReliefMaterial::land;
            });
        }
        if (hits.empty()) return;
        std::vector<std::uint32_t> existing;
        for (const auto& hit : hits) {
            for (const auto index : hit.face) {
                const auto& vertex = mesh_.vertices[index];
                if (std::abs(position.x - vertex.x) <= margin && std::abs(position.y - vertex.y) <= margin &&
                    std::ranges::find(existing, index) == existing.end()) {
                    existing.push_back(index);
                }
            }
        }
        if (!existing.empty()) {
            for (const auto index : existing) apply(index, control, nominalShoreline);
            return;
        }

        // Bound dense, sub-pixel samples in one grid square while keeping
        // the surrounding squares and distant parts of the tile independent.
        constexpr std::size_t maxFacesPerCell = 256;
        if (std::ranges::any_of(hits, [&](const Hit& hit) {
                const auto found = refinements_.find(hit.cell);
                return found != refinements_.end() && found->second.size() >= maxFacesPerCell;
            })) return;

        const auto elevation = height(hits.front());
        std::array<std::optional<std::uint32_t>, 3> inserted;
        for (auto hit = hits.rbegin(); hit != hits.rend(); ++hit) {
            const auto material = mesh_.vertices[hit->face.front()].material;
            auto& index = inserted[static_cast<std::size_t>(material)];
            if (!index) {
                index = static_cast<std::uint32_t>(mesh_.vertices.size());
                mesh_.vertices.push_back({static_cast<float>(position.x), static_cast<float>(position.y),
                                          elevation, 0, 0, 1, material});
                apply(*index, control, nominalShoreline);
            }
            auto& faces = editCell(hit->cell);
            faces.erase(faces.begin() + static_cast<std::ptrdiff_t>(hit->index));
            for (std::size_t edge = 0; edge < 3; ++edge) {
                if (hit->weights[edge] > tolerance) {
                    faces.push_back({hit->face[(edge + 1) % 3], hit->face[(edge + 2) % 3], *index});
                }
            }
        }
    }

    void triangulate(std::stop_token stop) {
        for (int cell = 0; cell < side_ * side_; ++cell) {
            if (stop.stop_requested()) return;
            visitCell(cell, [&](const Face& face, std::size_t) {
                mesh_.indices.insert(mesh_.indices.end(), face.begin(), face.end());
            });
        }
        if (!measurements_.empty() || !coastVertices_.empty()) updateNormals(stop);
    }

    void pinShorelines(std::span<const ReliefContourSegment> shorelines, const ReliefCoast& coast,
                       std::stop_token stop) {
        const double coastMargin = grid_.step * 0.5;
        for (const auto& segment : shorelines) {
            if (stop.stop_requested()) return;
            const auto line = clippedLine(segment, mesh_.origin, half_);
            if (!line) continue;
            const auto [start, end] = *line;
            const Point middle{(start.x + end.x) * 0.5, (start.y + end.y) * 0.5};
            const double halfLength = std::hypot(end.x - middle.x, end.y - middle.y);
            if (coast.shorelineDistance(middle, coastMargin) + halfLength < coastMargin) continue;

            const auto pin = [&](double fraction) {
                const Point point{std::lerp(start.x, end.x, fraction), std::lerp(start.y, end.y, fraction)};
                // The polygon surface already meets at zero near a shared
                // coast. A nearby parallel line would cut a second trench.
                if (coast.shorelineDistance(point, coastMargin) < coastMargin) return;
                add({{mesh_.origin.x + point.x, mesh_.origin.y + point.y}, 0, ReliefControlKind::depth}, true);
            };

            // Split the end faces first. Each remaining stretch cuts through
            // a face from edge to edge, so pinning those crossings creates a
            // continuous zero-height edge along the original shoreline.
            pin(0);
            pin(1);
            for (const auto fraction : edgeCrossings(start, end)) {
                if (stop.stop_requested()) return;
                pin(fraction);
            }
        }
    }

private:
    struct Hit {
        int cell;
        std::size_t index;
        Face face;
        std::array<double, 3> weights;
    };

    struct Measurement {
        bool fixed{};
        float shallowerLimit{-std::numeric_limits<float>::infinity()};
    };

    static constexpr double tolerance = 0.00005;

    std::uint32_t coastVertex(Point point, ReliefMaterial material, const ReliefCoast& coast) {
        const auto x = static_cast<float>(point.x), y = static_cast<float>(point.y);
        const auto gridPoint = gridPosition(point);
        const int col = std::clamp(static_cast<int>(std::lround(gridPoint.x)), 0, side_);
        const int row = std::clamp(static_cast<int>(std::lround(gridPoint.y)), 0, side_);
        const auto regularIndex = static_cast<std::uint32_t>(row * (side_ + 1) + col);
        const auto& regular = mesh_.vertices[regularIndex];
        if (regular.x == x && regular.y == y && regular.material == material) return regularIndex;
        const auto index = static_cast<std::uint32_t>(mesh_.vertices.size());
        const auto [entry, inserted] = coastVertices_.try_emplace(std::tuple{x, y, material}, index);
        if (!inserted) return entry->second;
        // Use one elevation at a shared position even when the two faces
        // use different colors. Land and water meet at charted zero.
        const auto heightAt = [&](Point p) {
            const auto kind = coast.materialAt(p);
            const auto height = grid_.interpolate(p, kind);
            return kind == ReliefMaterial::inferred ? height : coastalHeight(height, coast, p, grid_.step);
        };
        const auto elevation = heightAt(point);
        ReliefVertex vertex{x, y, elevation, 0, 0, 1, material};
        if (std::abs(x) >= half_ - grid_.step * tolerance || std::abs(y) >= half_ - grid_.step * tolerance) {
            // Use the raster halo for normals shared with neighboring tiles.
            const auto dx = heightAt({point.x - grid_.step, point.y}) - heightAt({point.x + grid_.step, point.y});
            const auto dy = heightAt({point.x, point.y - grid_.step}) - heightAt({point.x, point.y + grid_.step});
            const auto length = std::hypot(dx, dy, 2 * grid_.step);
            vertex.nx = static_cast<float>(dx / length);
            vertex.ny = static_cast<float>(dy / length);
            vertex.nz = static_cast<float>(2 * grid_.step / length);
        }
        mesh_.vertices.push_back(vertex);
        mesh_.minimumElevation = std::min(mesh_.minimumElevation, elevation);
        mesh_.maximumElevation = std::max(mesh_.maximumElevation, elevation);
        return index;
    }

    Point local(Point position) const {
        return {std::remainder(position.x - mesh_.origin.x, worldWidth), position.y - mesh_.origin.y};
    }

    Point gridPosition(Point point) const {
        return {(point.x + half_) / grid_.step, (half_ - point.y) / grid_.step};
    }

    template<class Visitor>
    void visitCellsAt(Point point, Visitor visit) const {
        const auto [x, y] = gridPosition(point);
        const auto cellAt = [&](double value) {
            return static_cast<int>(std::floor(std::clamp(value, 0.0, side_ - 1.0)));
        };
        for (int row = cellAt(y - tolerance); row <= cellAt(y + tolerance); ++row) {
            for (int col = cellAt(x - tolerance); col <= cellAt(x + tolerance); ++col) {
                visit(row * side_ + col);
            }
        }
    }

    std::vector<double> edgeCrossings(Point start, Point end) const {
        const double length = std::hypot(end.x - start.x, end.y - start.y);
        if (!(length > 0)) return {};
        const Point direction{(end.x - start.x) / length, (end.y - start.y) / length};
        const double margin = grid_.step * 1e-7;
        const double fractionMargin = margin / length;
        std::vector<double> gridBreaks{0, 1};
        const auto addGridBreaks = [&](double a, double b) {
            const auto [low, high] = std::minmax(a, b);
            for (int edge = static_cast<int>(std::floor(low)) + 1; edge < high; ++edge) {
                gridBreaks.push_back((edge - a) / (b - a));
            }
        };
        const auto first = gridPosition(start);
        const auto last = gridPosition(end);
        addGridBreaks(first.x, last.x);
        addGridBreaks(first.y, last.y);
        std::ranges::sort(gridBreaks);

        std::vector<double> crossings;
        const auto record = [&](Point displacement) {
            const double along = (direction.x * displacement.x + direction.y * displacement.y) / length;
            if (along > fractionMargin && along < 1.0 - fractionMargin) crossings.push_back(along);
        };
        const auto visitEdge = [&](std::uint32_t first, std::uint32_t last) {
            const auto& a = mesh_.vertices[first];
            const auto& b = mesh_.vertices[last];
            const Point da{a.x - start.x, a.y - start.y};
            const Point db{b.x - start.x, b.y - start.y};
            const double sideA = cross(direction, da);
            const double sideB = cross(direction, db);
            if (std::abs(sideA) <= margin) record(da);
            if (std::abs(sideB) <= margin) record(db);
            if ((sideA < -margin && sideB > margin) || (sideB < -margin && sideA > margin)) {
                const double fraction = sideA / (sideA - sideB);
                record({std::lerp(da.x, db.x, fraction), std::lerp(da.y, db.y, fraction)});
            }
        };
        for (std::size_t i = 1; i < gridBreaks.size(); ++i) {
            const auto middle = (gridBreaks[i - 1] + gridBreaks[i]) * 0.5;
            visitCellsAt({std::lerp(start.x, end.x, middle), std::lerp(start.y, end.y, middle)}, [&](int cell) {
                visitCell(cell, [&](Face face, std::size_t) {
                    for (std::size_t j = 0; j < face.size(); ++j) visitEdge(face[j], face[(j + 1) % face.size()]);
                });
            });
        }
        std::ranges::sort(crossings);
        const auto duplicates = std::ranges::unique(crossings, [fractionMargin](double a, double b) {
            return b - a <= fractionMargin;
        });
        crossings.erase(duplicates.begin(), duplicates.end());
        return crossings;
    }

    template<class Visitor>
    void visitCell(int cell, Visitor visit) const {
        if (const auto found = refinements_.find(cell); found != refinements_.end()) {
            const auto& faces = found->second;
            for (std::size_t i = 0; i < faces.size(); ++i) visit(faces[i], i);
        } else {
            std::size_t index = 0;
            for (const auto face : grid_.faces(cell % side_ + 1, cell / side_ + 1)) {
                if (grid_.available(face)) visit(meshFace(grid_, face), index++);
            }
        }
    }

    std::vector<Face>& editCell(int cell) {
        if (const auto found = refinements_.find(cell); found != refinements_.end()) return found->second;
        std::vector<Face> faces;
        visitCell(cell, [&](Face face, std::size_t) { faces.push_back(face); });
        return refinements_.emplace(cell, std::move(faces)).first->second;
    }

    std::optional<std::array<double, 3>> weights(const Face& face, Point point) const {
        const auto& a = mesh_.vertices[face[0]];
        const auto& b = mesh_.vertices[face[1]];
        const auto& c = mesh_.vertices[face[2]];
        const Point ab{static_cast<double>(b.x) - a.x, static_cast<double>(b.y) - a.y};
        const Point ac{static_cast<double>(c.x) - a.x, static_cast<double>(c.y) - a.y};
        const Point ap{point.x - a.x, point.y - a.y};
        const double area = cross(ab, ac);
        if (!(area > grid_.step * grid_.step * 1e-12)) return std::nullopt;
        const double wb = cross(ap, ac) / area;
        const double wc = cross(ab, ap) / area;
        const double wa = 1.0 - wb - wc;
        if (wa < -tolerance || wb < -tolerance || wc < -tolerance) return std::nullopt;
        return std::array{wa, wb, wc};
    }

    std::vector<Hit> locate(Point point) const {
        std::vector<Hit> hits;
        visitCellsAt(point, [&](int cell) {
            visitCell(cell, [&](const Face& face, std::size_t index) {
                if (auto hit = weights(face, point)) hits.push_back({cell, index, face, *hit});
            });
        });
        return hits;
    }

    float height(const Hit& hit) const {
        double elevation = 0;
        for (std::size_t i = 0; i < 3; ++i) elevation += hit.weights[i] * mesh_.vertices[hit.face[i]].elevation;
        return static_cast<float>(elevation);
    }

    void apply(std::uint32_t index, const ReliefControl& control, bool nominalShoreline) {
        auto& observation = measurements_[index];
        auto& elevation = mesh_.vertices[index].elevation;
        if (nominalShoreline) {
            // An encoded survey observation can coincide with a charted
            // shoreline. The nominal shoreline should not move it.
            if (!observation.fixed && !std::isfinite(observation.shallowerLimit)) elevation = 0;
        } else if (control.kind == ReliefControlKind::depthLimit) {
            observation.shallowerLimit = std::max(observation.shallowerLimit, control.elevation);
            elevation = std::max(elevation, observation.shallowerLimit);
        } else if (!observation.fixed) {
            // The loader submits the finest chart first. Coarser coincident
            // observations cannot move a pinned sounding or contour.
            observation.fixed = true;
            elevation = std::max(control.elevation, observation.shallowerLimit);
        }
        mesh_.minimumElevation = std::min(mesh_.minimumElevation, elevation);
        mesh_.maximumElevation = std::max(mesh_.maximumElevation, elevation);
    }

    void updateNormals(std::stop_token stop) {
        std::vector<Normal> summed(mesh_.vertices.size());
        for (std::size_t i = 0; i < mesh_.indices.size(); i += 3) {
            if (stop.stop_requested()) return;
            const auto a = mesh_.indices[i], b = mesh_.indices[i + 1], c = mesh_.indices[i + 2];
            const auto& origin = mesh_.vertices[a];
            const auto edge = [&](std::uint32_t index) -> Normal {
                const auto& vertex = mesh_.vertices[index];
                return {static_cast<double>(vertex.x) - origin.x, static_cast<double>(vertex.y) - origin.y,
                        static_cast<double>(vertex.elevation) - origin.elevation};
            };
            const auto [bx, by, bz] = edge(b);
            const auto [cx, cy, cz] = edge(c);
            const Normal normal{by * cz - bz * cy, bz * cx - bx * cz, bx * cy - by * cx};
            for (const auto index : {a, b, c}) {
                for (std::size_t axis = 0; axis < normal.size(); ++axis) summed[index][axis] += normal[axis];
            }
        }
        for (std::size_t i = 0; i < summed.size(); ++i) {
            auto& vertex = mesh_.vertices[i];
            // Regular boundary vertices retain the sampled halo normals so
            // neighboring tiles shade the same underlying edge.
            const double margin = grid_.step * tolerance;
            if (std::abs(vertex.x) >= half_ - margin || std::abs(vertex.y) >= half_ - margin) continue;
            const auto [nx, ny, nz] = summed[i];
            if (const double length = std::hypot(nx, ny, nz); length > 0) {
                vertex.nx = static_cast<float>(nx / length);
                vertex.ny = static_cast<float>(ny / length);
                vertex.nz = static_cast<float>(nz / length);
            }
        }
    }

    ReliefMesh& mesh_;
    const ElevationGrid& grid_;
    int side_;
    double half_;
    std::map<int, std::vector<Face>> refinements_;
    std::map<std::uint32_t, Measurement> measurements_;
    std::map<std::tuple<float, float, ReliefMaterial>, std::uint32_t> coastVertices_;
};

} // namespace

ReliefMesh prepareReliefMesh(Bounds tile, std::span<const ReliefRaster> rasters, int gridIntervals,
                             std::stop_token stop, std::span<const ReliefControl> controls,
                             std::span<const ReliefContourSegment> shorelines,
                             std::span<const ReliefSurfaceMask> surfaceMasks) {
    const double width = tile.east - tile.west;
    const double height = tile.north - tile.south;
    if (!tile.valid() || width <= 0 || width > worldWidth || std::abs(width - height) > width * 1e-9 ||
        gridIntervals < 1 || gridIntervals > maxGridIntervals) {
        throw std::invalid_argument("Invalid Web Mercator relief tile or grid spacing");
    }
    if (stop.stop_requested()) return {};
    const ReliefCoast coast(tile, surfaceMasks, stop);
    if (rasters.empty() && coast.empty()) return shorelineWithoutSurface(tile, shorelines, stop);
    const auto cut = coast.uniformMaterial() == ReliefMaterial::inferred ? coast.cutCells(gridIntervals) :
                     std::vector<bool>{};
    const auto grid = sample(tile, rasters, gridIntervals, stop, coast, cut);
    if (stop.stop_requested()) return {};
    const auto normal = normals(grid, stop);
    if (stop.stop_requested()) return {};

    ReliefMesh mesh{tile, tile.center(), {}, {}};
    mesh.vertices.reserve(static_cast<std::size_t>(gridIntervals + 1) * (gridIntervals + 1));
    mesh.indices.reserve(static_cast<std::size_t>(gridIntervals) * gridIntervals * 6);
    mesh.minimumElevation = std::numeric_limits<float>::infinity();
    mesh.maximumElevation = -std::numeric_limits<float>::infinity();
    for (int y = 1; y <= gridIntervals + 1; ++y) {
        if (stop.stop_requested()) return {};
        for (int x = 1; x <= gridIntervals + 1; ++x) {
            const auto index = grid.index(x, y);
            auto [nx, ny, nz] = normal[index];
            if (const auto length = std::hypot(nx, ny, nz); length > 0.0) {
                nx /= length;
                ny /= length;
                nz /= length;
            } else {
                nz = 1.0;
            }
            const auto elevation = grid.elevation[index];
            const bool valid = std::isfinite(elevation);
            if (valid) {
                mesh.minimumElevation = std::min(mesh.minimumElevation, elevation);
                mesh.maximumElevation = std::max(mesh.maximumElevation, elevation);
            }
            mesh.vertices.push_back({static_cast<float>((x - 1) * grid.step - width * 0.5),
                static_cast<float>(height * 0.5 - (y - 1) * grid.step), valid ? elevation : 0,
                static_cast<float>(nx), static_cast<float>(ny), static_cast<float>(nz),
                grid.material.empty() ? ReliefMaterial::inferred : grid.material[index]});
        }
    }
    RefinedSurface surface(mesh, grid);
    if (!cut.empty()) surface.partition(coast, cut, stop);
    for (const auto& control : controls) {
        if (stop.stop_requested()) return {};
        surface.add(control);
    }
    surface.pinShorelines(shorelines, coast, stop);
    surface.triangulate(stop);
    if (stop.stop_requested()) return {};
    if (mesh.indices.empty()) return shorelineWithoutSurface(tile, shorelines, stop);
    appendShorelines(mesh, shorelines, stop);
    if (stop.stop_requested()) return {};
    return mesh;
}

namespace {

constexpr std::array<char, 8> reliefMeshMagic{'R', 'E', 'L', 'M', 'E', 'S', 'H', '1'};
constexpr std::uint64_t maxReliefMeshBytes = 256ULL << 20;

struct ReliefMeshHeader {
    Bounds bounds;
    Point origin;
    std::uint64_t vertexCount;
    std::uint64_t indexCount;
    std::uint64_t shorelineCount;
    float minimumElevation;
    float maximumElevation;
};
static_assert(sizeof(ReliefMeshHeader) == 80);
static_assert(std::is_trivially_copyable_v<ReliefVertex> && sizeof(ReliefVertex) == 28);

} // namespace

std::optional<ReliefMesh> readReliefMesh(const fs::path& path) {
    std::ifstream input(path, std::ios::binary | std::ios::ate);
    if (!input) return std::nullopt;
    const auto length = static_cast<std::uint64_t>(input.tellg());
    if (length < reliefMeshMagic.size() + sizeof(ReliefMeshHeader) + sizeof(std::uint64_t) ||
        length > maxReliefMeshBytes) {
        return std::nullopt;
    }
    input.seekg(0);
    std::vector<char> bytes(length);
    if (!input.read(bytes.data(), static_cast<std::streamsize>(length))) return std::nullopt;
    const auto payload = length - sizeof(std::uint64_t);
    Xxh64 checksum;
    checksum.add(bytes.data(), payload);
    std::uint64_t expected{};
    std::memcpy(&expected, bytes.data() + payload, sizeof(expected));
    if (expected != checksum.value() || !std::equal(reliefMeshMagic.begin(), reliefMeshMagic.end(), bytes.data())) {
        return std::nullopt;
    }
    ReliefMeshHeader header{};
    std::memcpy(&header, bytes.data() + reliefMeshMagic.size(), sizeof(header));
    const auto counts = header.vertexCount * sizeof(ReliefVertex) + header.indexCount * sizeof(std::uint32_t) +
                        header.shorelineCount * sizeof(ReliefVertex);
    if (header.vertexCount > maxReliefMeshBytes || header.indexCount > maxReliefMeshBytes ||
        header.shorelineCount > maxReliefMeshBytes ||
        reliefMeshMagic.size() + sizeof(header) + counts != payload) {
        return std::nullopt;
    }
    ReliefMesh mesh;
    mesh.bounds = header.bounds;
    mesh.origin = header.origin;
    mesh.minimumElevation = header.minimumElevation;
    mesh.maximumElevation = header.maximumElevation;
    const char* cursor = bytes.data() + reliefMeshMagic.size() + sizeof(header);
    const auto take = [&](auto& values, std::uint64_t count) {
        values.resize(count);
        if (count != 0) std::memcpy(values.data(), cursor, count * sizeof(values[0]));
        cursor += count * sizeof(values[0]);
    };
    take(mesh.vertices, header.vertexCount);
    take(mesh.indices, header.indexCount);
    take(mesh.shorelines, header.shorelineCount);
    if (std::ranges::any_of(mesh.indices, [&](std::uint32_t index) { return index >= mesh.vertices.size(); })) {
        return std::nullopt;
    }
    return mesh;
}

void writeReliefMesh(const fs::path& path, const ReliefMesh& mesh) {
    fs::create_directories(path.parent_path());
    auto partial = path;
    partial += ".partial-" + std::to_string(::getpid()) + "-" +
               std::to_string(std::hash<std::thread::id>{}(std::this_thread::get_id()));
    {
        std::ofstream output(partial, std::ios::binary | std::ios::trunc);
        Xxh64 checksum;
        const auto write = [&](const void* data, std::size_t size) {
            output.write(static_cast<const char*>(data), static_cast<std::streamsize>(size));
            checksum.add(data, size);
        };
        const ReliefMeshHeader header{mesh.bounds, mesh.origin, mesh.vertices.size(), mesh.indices.size(),
                                      mesh.shorelines.size(), mesh.minimumElevation, mesh.maximumElevation};
        write(reliefMeshMagic.data(), reliefMeshMagic.size());
        write(&header, sizeof(header));
        write(mesh.vertices.data(), mesh.vertices.size() * sizeof(ReliefVertex));
        write(mesh.indices.data(), mesh.indices.size() * sizeof(std::uint32_t));
        write(mesh.shorelines.data(), mesh.shorelines.size() * sizeof(ReliefVertex));
        const auto value = checksum.value();
        output.write(reinterpret_cast<const char*>(&value), sizeof(value));
        if (!output) {
            output.close();
            std::error_code ignored;
            fs::remove(partial, ignored);
            return;
        }
    }
    std::error_code error;
    fs::rename(partial, path, error);
    if (error) fs::remove(partial, error);
}

} // namespace chart
