#include "navigation.hpp"
#include "preparation_pool.hpp"
#include "relief_loader.hpp"

#include <gdal_priv.h>
#include <ogr_spatialref.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <memory>
#include <numbers>
#include <semaphore>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

namespace {

constexpr int fixtureZoom = 10;
constexpr auto tileSize = chart::worldWidth / (1 << fixtureZoom);

std::filesystem::path reliefPath(const std::filesystem::path& cache, chart::ReliefTile tile) {
    return cache / "relief-v1" / "etopo" / std::to_string(tile.zoom) / std::to_string(tile.x) /
           (std::to_string(tile.y) + ".tif");
}

void writeReliefTile(const std::filesystem::path& cache, chart::ReliefTile tile, bool useNetcdf = false) {
    auto* driver = GetGDALDriverManager()->GetDriverByName(useNetcdf ? "MEM" : "GTiff");
    auto* netcdf = useNetcdf ? GetGDALDriverManager()->GetDriverByName("netCDF") : nullptr;
    if (!driver || (useNetcdf && !netcdf)) throw std::runtime_error("Relief fixture raster driver is unavailable");

    auto path = reliefPath(cache, tile);
    std::filesystem::create_directories(path.parent_path());
    constexpr int samples = 433;
    std::unique_ptr<GDALDataset, decltype(&GDALClose)> dataset(
        driver->Create(netcdf ? "" : path.c_str(), samples, samples, 1, GDT_Float32, nullptr), GDALClose);
    if (!dataset) throw std::runtime_error("Could not create relief test tile");

    const auto bounds = chart::reliefTileBounds(tile);
    const double pixelSize = (bounds.east - bounds.west) / 384;
    const double west = bounds.west - pixelSize * 24.5;
    const double north = bounds.north + pixelSize * 24.5;
    double geotransform[]{west, pixelSize, 0, north, 0, -pixelSize};
    if (useNetcdf) {
        const auto latitude = [](double y) {
            constexpr auto radians = std::numbers::pi / 180.0;
            return std::atan(std::sinh(y * radians / chart::metersPerDegree)) / radians;
        };
        geotransform[0] = west / chart::metersPerDegree + 360;
        geotransform[1] = pixelSize / chart::metersPerDegree;
        geotransform[3] = latitude(north);
        geotransform[5] = (latitude(north - samples * pixelSize) - geotransform[3]) / samples;
    }
    OGRSpatialReference coordinates;
    if (coordinates.importFromEPSG(useNetcdf ? 4326 : 3857) != OGRERR_NONE ||
        dataset->SetSpatialRef(&coordinates) != CE_None ||
        dataset->SetGeoTransform(geotransform) != CE_None) {
        throw std::runtime_error("Could not georeference relief test tile");
    }

    // Alternating raised and submerged ridges let the smoke test detect relief
    // even when a flat color or the orthographic camera alone would look similar.
    const auto center = chart::mercator(-71, 42.34);
    std::vector<float> elevation(samples * samples);
    for (int row = 0; row < samples; ++row) {
        const double latitude = geotransform[3] + (row + 0.5) * geotransform[5];
        const double dy = (useNetcdf ? chart::mercator(0, latitude).y : latitude) - center.y;
        for (int column = 0; column < samples; ++column) {
            const auto dx = west + (column + 0.5) * pixelSize - center.x;
            elevation[row * samples + column] = static_cast<float>(
                100 * std::cos(dx / 250.0) + 135 * std::sin((dy + dx) / 600.0));
        }
    }
    if (dataset->GetRasterBand(1)->RasterIO(GF_Write, 0, 0, samples, samples, elevation.data(),
                                           samples, samples, GDT_Float32, 0, 0) != CE_None) {
        throw std::runtime_error("Could not write relief test elevations");
    }
    if (netcdf) {
        path.replace_extension(".nc");
        std::unique_ptr<GDALDataset, decltype(&GDALClose)> output(
            netcdf->CreateCopy(path.c_str(), dataset.get(), true, nullptr, nullptr, nullptr), GDALClose);
        if (!output) throw std::runtime_error("Could not write relief NetCDF fixture");
    }
}

void writeBostonRelief(const std::filesystem::path& cache) {
    // Match the 640x400 Boston snapshot so changing the scheduler's zoom
    // thresholds does not invalidate the offline fixture.
    constexpr chart::Point viewport{640, 400};
    const auto lower = chart::mercator(-71.016, 42.326);
    const auto upper = chart::mercator(-70.973, 42.350);
    chart::Navigation navigation;
    navigation.fit({lower.x, lower.y, upper.x, upper.y}, viewport, 1, 0, 80);
    for (const auto tile : chart::selectReliefTiles(navigation.view(), viewport, 0).visible) {
        writeReliefTile(cache, tile, true);
    }
}

void testMesh(const std::filesystem::path& cache) {
    const chart::ReliefTile westTile{fixtureZoom, 309, 378};
    const chart::ReliefTile eastTile{fixtureZoom, 310, 378};
    writeReliefTile(cache, westTile);
    writeReliefTile(cache, eastTile);
    const std::array westRasters{chart::ReliefRaster{reliefPath(cache, westTile)}};
    const std::array eastRasters{chart::ReliefRaster{reliefPath(cache, eastTile)}};
    constexpr int intervals = 64;
    const auto westBounds = chart::reliefTileBounds(westTile);
    const auto eastBounds = chart::reliefTileBounds(eastTile);
    const auto west = chart::prepareReliefMesh(westBounds, westRasters, intervals);
    const auto east = chart::prepareReliefMesh(eastBounds, eastRasters, intervals);
    constexpr std::size_t side = intervals + 1;
    if (west.vertices.size() != side * side || east.vertices.size() != side * side ||
        west.indices.size() != intervals * intervals * 6 || west.indices.size() != east.indices.size()) {
        throw std::runtime_error("Relief did not produce a complete georeferenced tile mesh");
    }
    if (west.minimumElevation > -100 || west.maximumElevation < 100) {
        throw std::runtime_error("The mesh lost signed sea-floor depths or land elevations");
    }

    const std::array sources{westRasters[0], chart::ReliefRaster{westRasters[0].path, 400, true}};
    const auto refined = chart::prepareReliefMesh(westBounds, sources, intervals);
    if (refined.vertices.size() != west.vertices.size() ||
        std::abs(refined.minimumElevation - west.minimumElevation) > 1e-3F ||
        std::abs(refined.maximumElevation - west.maximumElevation - 400.0F) > 1e-3F) {
        throw std::runtime_error("Land-only data did not refine only the land elevations");
    }

    for (std::size_t row = 0; row < side; ++row) {
        const auto& a = west.vertices[row * side + intervals];
        const auto& b = east.vertices[row * side];
        if (std::abs(a.elevation - b.elevation) > 1e-3F ||
            std::abs(a.nx - b.nx) > 1e-4F || std::abs(a.ny - b.ny) > 1e-4F ||
            std::abs(a.nz - b.nz) > 1e-4F) {
            throw std::runtime_error("Adjacent relief tiles disagree at a shared edge");
        }
        if (a.nz <= 0 || std::abs(std::hypot(a.nx, a.ny, a.nz) - 1.0F) > 1e-5F) {
            throw std::runtime_error("Relief normals must point up and have unit length");
        }
    }
}

void testTileSelection() {
    const chart::ReliefTile tile{fixtureZoom, 310, 378};
    const auto bounds = chart::reliefTileBounds(tile);
    constexpr auto mpp = tileSize / 512;
    const chart::View view{{bounds.east - tileSize * 0.1, bounds.center().y}, mpp, 0, 80};
    const chart::Point viewport{40, 20};
    const auto visibleOnly = chart::selectReliefTiles(view, viewport, 0);
    if (visibleOnly.visible != std::vector{tile} || !visibleOnly.nearby.empty()) {
        throw std::runtime_error("Relief with zero prefetch radius should select only the visible tile");
    }

    const auto prefetched = chart::selectReliefTiles(view, viewport, 200);
    const auto firstDetail = std::ranges::find(prefetched.nearby, fixtureZoom, &chart::ReliefTile::zoom);
    if (prefetched.visible != visibleOnly.visible || firstDetail == prefetched.nearby.end() ||
        *firstDetail != chart::ReliefTile{fixtureZoom, tile.x + 1, tile.y} ||
        std::ranges::none_of(prefetched.nearby, [](auto entry) { return entry.zoom < fixtureZoom; })) {
        throw std::runtime_error("Relief prefetch should prioritize the closest detail tile and cover the wider radius");
    }

    const chart::View wraps{{chart::worldWidth * 0.5 - 50, bounds.center().y}, mpp, 0, 80};
    const auto crossing = chart::selectReliefTiles(wraps, viewport, 0);
    if (crossing.visible.size() != 2 ||
        std::ranges::find(crossing.visible, 0, &chart::ReliefTile::x) == crossing.visible.end() ||
        std::ranges::find(crossing.visible, 1023, &chart::ReliefTile::x) == crossing.visible.end()) {
        throw std::runtime_error("Relief viewport did not wrap across the antimeridian");
    }
}

chart::ReliefUpdate prepareTilePair(const std::filesystem::path& cache, unsigned workers, bool reenter) {
    chart::PreparationPool pool(workers);
    std::binary_semaphore available{0};
    chart::ReliefLoader loader(pool, cache, true, true, 0, [&] { available.release(); });
    const auto west = chart::reliefTileBounds({fixtureZoom, 309, 378});
    const chart::View view{{west.east, west.center().y}, tileSize / 512, 0, 80};
    const chart::Point viewport{40, 20};
    loader.requestViewport(view, viewport, false, true);
    if (reenter) {
        auto distant = view;
        distant.center.x += tileSize * 3;
        loader.requestViewport(distant, viewport, true, true);
        loader.requestViewport(view, viewport, false, true);
    }

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
    while (available.try_acquire_until(deadline)) {
        if (auto update = loader.take(); update && update->ready) {
            loader.cancel();
            loader.wait();
            return std::move(*update);
        }
    }
    throw std::runtime_error("Relief preparation did not finish after returning to the viewport");
}

void testParallelPreparation(const std::filesystem::path& cache) {
    const auto serial = prepareTilePair(cache, 1, false);
    const auto parallel = prepareTilePair(cache, 4, true);
    const std::vector<chart::ReliefTile> expected{{fixtureZoom, 309, 378}, {fixtureZoom, 310, 378}};
    if (serial.visible != expected || parallel.visible != expected ||
        serial.meshes.size() != expected.size() || parallel.meshes.size() != expected.size()) {
        throw std::runtime_error("Relief preparation did not return the visible tiles after panning");
    }
    const auto coordinates = [](const chart::ReliefVertex& point) {
        return std::tuple{point.x, point.y, point.elevation, point.nx, point.ny, point.nz};
    };
    for (std::size_t i = 0; i < expected.size(); ++i) {
        const auto& [serialTile, serialMesh] = serial.meshes[i];
        const auto& [parallelTile, parallelMesh] = parallel.meshes[i];
        if (serialTile != parallelTile || serialMesh->indices != parallelMesh->indices ||
            !std::ranges::equal(serialMesh->vertices, parallelMesh->vertices, {}, coordinates, coordinates)) {
            throw std::runtime_error("Parallel relief preparation changed the viewport mesh");
        }
    }
}

} // namespace

int main(int argc, char** argv) {
    std::filesystem::path cache;
    int result = 0;
    try {
        GDALAllRegister();
        if (argc == 3 && std::string_view(argv[1]) == "--write-boston-dem") {
            writeBostonRelief(argv[2]);
            return 0;
        }
        if (argc != 1) {
            std::cerr << "Usage: relief-tests [--write-boston-dem CACHE_DIR]\n";
            return 2;
        }
        auto temporary = (std::filesystem::temp_directory_path() / "chart-relief-test-XXXXXX").string();
        if (!mkdtemp(temporary.data())) throw std::runtime_error("Cannot create relief test cache");
        cache = temporary;
        testMesh(cache);
        testTileSelection();
        testParallelPreparation(cache);
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        result = 1;
    }
    if (!cache.empty()) std::filesystem::remove_all(cache);
    return result;
}
