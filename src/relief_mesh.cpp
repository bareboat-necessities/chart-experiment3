#include "relief_mesh.hpp"

#include "elevation_raster.hpp"
#include "gdal_registration.hpp"

#include <array>
#include <charconv>
#include <cstdlib>
#include <gdal_priv.h>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string_view>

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

class NetCdfCopy {
public:
    NetCdfCopy() = default;
    NetCdfCopy(const NetCdfCopy&) = delete;
    NetCdfCopy& operator=(const NetCdfCopy&) = delete;

    ~NetCdfCopy() {
        if (!directory_.empty()) {
            std::error_code error;
            fs::remove_all(directory_, error);
        }
    }

    fs::path toGeoTiff(const fs::path& source, double targetLongitude, std::stop_token stop) {
        // Experiment 1 samples GeoTIFF or HGT. ERDDAP serves signed NOAA
        // elevation samples in NetCDF, so copy the numeric band and georeference.
        registerGdalDrivers();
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

        auto staging = (fs::temp_directory_path() / "chart-relief-XXXXXX").string();
        if (!mkdtemp(staging.data())) throw std::runtime_error("Cannot create relief grid staging directory");
        directory_ = staging;
        const auto output = directory_ / "elevation.tif";
        const auto progress = [](double, const char*, void* token) {
            return static_cast<int>(!static_cast<const std::stop_token*>(token)->stop_requested());
        };
        Dataset raster(tiff->CreateCopy(output.c_str(), input.get(), false, nullptr, progress, &stop), &GDALClose);
        if (stop.stop_requested()) return {};
        if (!raster) throw std::runtime_error("Cannot decode NOAA NetCDF relief grid " + source.string());
        if (!input->GetSpatialRef() || input->GetSpatialRef()->IsGeographic()) {
            alignEtopoGrid(*input, transform, targetLongitude);
        }
        if (raster->SetGeoTransform(transform.data()) != CE_None) {
            throw std::runtime_error("Cannot position NOAA NetCDF relief grid " + source.string());
        }
        if (!raster->GetSpatialRef()) {
            // ERDDAP's ETOPO grid longitude and latitude are WGS 84 even when
            // the response omits a `grid_mapping` variable.
            OGRSpatialReference wgs84;
            if (wgs84.importFromEPSG(4326) != OGRERR_NONE || raster->SetSpatialRef(&wgs84) != CE_None) {
                throw std::runtime_error("Cannot georeference NOAA NetCDF relief grid " + source.string());
            }
        }
        return output;
    }

private:
    fs::path directory_;
};

// Match the diagonal and area-weighted face normals in Experiment 1's Surface.
// The halo gives each boundary vertex the same incident faces as the next tile.
using Face = std::array<std::uint32_t, 3>;

struct ElevationGrid {
    int width;
    double step;
    std::vector<float> elevation;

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
};

ElevationGrid sample(Bounds tile, std::span<const ReliefRaster> rasters, int intervals, std::stop_token stop) {
    const auto width = intervals + 3;
    const auto step = (tile.east - tile.west) / intervals;
    const auto count = static_cast<std::size_t>(width) * width;
    ElevationGrid grid{width, step, std::vector<float>(count, missing)};
    std::vector<float> land(count, missing);
    std::size_t missingSurface = count;
    std::size_t missingLand = count;
    OGRSpatialReference webMercator;
    if (webMercator.importFromEPSG(3857) != OGRERR_NONE) {
        throw std::runtime_error("Cannot initialize Web Mercator relief projection");
    }
    for (const auto& source : rasters) {
        if (stop.stop_requested()) return {};
        auto& remaining = source.landOnly ? missingLand : missingSurface;
        // Detailed ENC or DEM coverage may already fill the whole tile.
        // Lower-priority sources only supply holes in their own layer.
        if (remaining == 0) continue;
        NetCdfCopy netCdf;
        const auto path = source.path.extension() == ".nc" ?
            netCdf.toGeoTiff(source.path, tile.center().x / metersPerDegree, stop) : source.path;
        if (stop.stop_requested()) return {};
        const std::array input{harbor::ElevationRaster{path, source.offsetMeters}};
        const auto elevations = harbor::sampleElevationRasters(input, webMercator, tile.west - step,
            -(tile.north + step), step, width, width);
        auto& target = source.landOnly ? land : grid.elevation;
        for (std::size_t i = 0; i < count; ++i) {
            const float value = elevations[i];
            if (!std::isfinite(target[i]) && std::abs(value) <= maxElevation && (!source.landOnly || value >= 0)) {
                target[i] = value;
                --remaining;
            }
        }
    }
    for (std::size_t i = 0; i < count; ++i) {
        if (std::isfinite(land[i]) && !(grid.elevation[i] < 0)) grid.elevation[i] = land[i];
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

} // namespace

ReliefMesh prepareReliefMesh(Bounds tile, std::span<const ReliefRaster> rasters, int gridIntervals,
                             std::stop_token stop) {
    const double width = tile.east - tile.west;
    const double height = tile.north - tile.south;
    if (!tile.valid() || width <= 0 || width > worldWidth || std::abs(width - height) > width * 1e-9 ||
        gridIntervals < 1 || gridIntervals > maxGridIntervals) {
        throw std::invalid_argument("Invalid Web Mercator relief tile or grid spacing");
    }
    if (rasters.empty() || stop.stop_requested()) return {};
    const auto grid = sample(tile, rasters, gridIntervals, stop);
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
                static_cast<float>(nx), static_cast<float>(ny), static_cast<float>(nz)});
        }
    }
    const auto toMeshIndex = [&](std::uint32_t i) {
        const auto width = static_cast<std::uint32_t>(grid.width);
        return (i / width - 1) * (width - 2) + (i % width - 1);
    };
    for (int y = 1; y <= gridIntervals; ++y) {
        if (stop.stop_requested()) return {};
        for (int x = 1; x <= gridIntervals; ++x) {
            for (const auto face : grid.faces(x, y)) {
                if (grid.available(face)) {
                    for (const auto index : face) mesh.indices.push_back(toMeshIndex(index));
                }
            }
        }
    }
    if (mesh.indices.empty()) return {};
    return mesh;
}

} // namespace chart
