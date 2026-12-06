#include "enc_relief.hpp"
#include "navigation.hpp"
#include "noaa.hpp"
#include "preparation_pool.hpp"
#include "relief_loader.hpp"

#include <gdal_priv.h>
#include <ogr_spatialref.h>
#include <ogrsf_frmts.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <memory>
#include <numbers>
#include <optional>
#include <semaphore>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

namespace {

constexpr int fixtureZoom = 10;
constexpr auto tileSize = chart::worldWidth / (1 << fixtureZoom);
constexpr float noElevation = -32768;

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

template<class Sample>
void writeElevationFixture(const std::filesystem::path& path, chart::Bounds tile, Sample sample) {
    constexpr int intervals = 40;
    constexpr int pixels = intervals + 8;
    const double step = (tile.east - tile.west) / intervals;
    const double west = tile.west - 3.5 * step;
    const double north = tile.north + 3.5 * step;
    auto* driver = GetGDALDriverManager()->GetDriverByName("GTiff");
    if (!driver) throw std::runtime_error("GTiff is unavailable for the relief fusion fixture");
    const std::unique_ptr<GDALDataset, decltype(&GDALClose)> raster(
        driver->Create(path.c_str(), pixels, pixels, 1, GDT_Float32, nullptr), GDALClose);
    double transform[]{west, step, 0, north, 0, -step};
    OGRSpatialReference coordinates;
    if (!raster || coordinates.importFromEPSG(3857) != CE_None || raster->SetSpatialRef(&coordinates) != CE_None ||
        raster->SetGeoTransform(transform) != CE_None) {
        throw std::runtime_error("Could not georeference the relief fusion fixture");
    }
    std::array<float, pixels * pixels> values{};
    for (int row = 0; row < pixels; ++row) {
        for (int column = 0; column < pixels; ++column) {
            values[row * pixels + column] = sample(west + (column + 0.5) * step, north - (row + 0.5) * step);
        }
    }
    auto* band = raster->GetRasterBand(1);
    if (band->SetNoDataValue(noElevation) != CE_None || band->SetUnitType("m") != CE_None ||
        band->RasterIO(GF_Write, 0, 0, pixels, pixels, values.data(), pixels, pixels, GDT_Float32, 0, 0,
                       nullptr) != CE_None) {
        throw std::runtime_error("Could not populate the relief fusion fixture");
    }
}

float heightAt(const chart::ReliefMesh& mesh, chart::Point point) {
    const auto vertex = std::ranges::find_if(mesh.vertices, [&](const chart::ReliefVertex& item) {
        return std::abs(mesh.origin.x + item.x - point.x) < 0.01 &&
               std::abs(mesh.origin.y + item.y - point.y) < 0.01;
    });
    if (vertex == mesh.vertices.end() || !std::isfinite(vertex->elevation)) {
        throw std::runtime_error("The mesh is missing a required geographic height");
    }
    return vertex->elevation;
}

OGRPolygon polygon(std::span<const chart::Point> points) {
    OGRLinearRing ring;
    for (const auto point : points) ring.addPoint(point.x, point.y);
    ring.closeRings();
    OGRPolygon area;
    if (area.addRing(&ring) != OGRERR_NONE) throw std::runtime_error("Cannot create the coastal fixture polygon");
    return area;
}

std::vector<unsigned char> encodePolygon(const OGRGeometry& area) {
    std::vector<unsigned char> bytes(area.WkbSize());
    if (area.exportToWkb(wkbNDR, bytes.data()) != OGRERR_NONE) {
        throw std::runtime_error("Cannot encode the coastal fixture polygon");
    }
    return bytes;
}

void expectSurface(const chart::ReliefMesh& mesh, chart::Point position,
                   std::optional<chart::ReliefMaterial> material, float lower, float upper);

void testChartedLandPriority(const std::filesystem::path& cache) {
    constexpr chart::Bounds tile{-200, -200, 200, 200};
    const auto fine = cache / "fine-chart-depth.tif";
    const auto coarse = cache / "coarse-chart-depth.tif";
    const auto regional = cache / "regional-bathymetry.tif";
    const auto dem = cache / "land-priority-dem.tif";
    writeElevationFixture(fine, tile, [](double x, double) { return x < 0 || (x > 60 && x < 95) ? -8.0F : noElevation; });
    writeElevationFixture(coarse, tile, [](double x, double) { return x < 180 ? -18.0F : noElevation; });
    writeElevationFixture(regional, tile, [](double, double) { return -28.0F; });
    writeElevationFixture(dem, tile, [](double x, double) { return x < 0 ? 9.0F : 0.0F; });
    const auto box = [](double west, double east) {
        return encodePolygon(polygon(std::array{chart::Point{west, -100}, chart::Point{east, -100},
                                                chart::Point{east, 80}, chart::Point{west, 80}}));
    };
    const auto fineLand = box(-110, -30);
    const auto fineWater = box(15, 100);
    const auto coarseLand = box(70, 160);
    const std::array masks{chart::ReliefSurfaceMask{fineLand, fineWater},
                           chart::ReliefSurfaceMask{coarseLand, {}}};
    const std::array sources{
        chart::ReliefRaster{fine, 0, false, chart::ReliefRasterKind::encDepth},
        chart::ReliefRaster{coarse, 0, false, chart::ReliefRasterKind::encDepth},
        chart::ReliefRaster{dem, 0, true, chart::ReliefRasterKind::landDem},
        chart::ReliefRaster{regional}
    };
    const auto mesh = chart::prepareReliefMesh(tile, sources, 40, {}, {}, {}, masks);
    using Material = chart::ReliefMaterial;
    expectSurface(mesh, {-70, -50}, Material::land, 8.99F, 9.01F);
    expectSurface(mesh, {-150, -50}, {}, -8.01F, -7.99F);
    expectSurface(mesh, {80, -50}, Material::water, -8.01F, -7.99F);
    expectSurface(mesh, {120, -50}, Material::land, -0.01F, 0.01F);
    expectSurface(mesh, {150, 110}, {}, -18.01F, -17.99F);
    expectSurface(mesh, {200, 110}, {}, -28.01F, -27.99F);
}

void expectSurface(const chart::ReliefMesh& mesh, chart::Point position,
                   std::optional<chart::ReliefMaterial> material, float lower, float upper) {
    const chart::Point point{position.x - mesh.origin.x, position.y - mesh.origin.y};
    const auto cross = [](chart::Point a, chart::Point b) { return a.x * b.y - a.y * b.x; };
    bool found = false;
    for (std::size_t face = 0; face < mesh.indices.size(); face += 3) {
        const auto& a = mesh.vertices.at(mesh.indices.at(face));
        const auto& b = mesh.vertices.at(mesh.indices.at(face + 1));
        const auto& c = mesh.vertices.at(mesh.indices.at(face + 2));
        const chart::Point ab{static_cast<double>(b.x) - a.x, static_cast<double>(b.y) - a.y};
        const chart::Point ac{static_cast<double>(c.x) - a.x, static_cast<double>(c.y) - a.y};
        const chart::Point ap{point.x - a.x, point.y - a.y};
        const double area = cross(ab, ac);
        if (std::abs(area) < 1e-10) continue;
        const double wb = cross(ap, ac) / area;
        const double wc = cross(ab, ap) / area;
        const double wa = 1 - wb - wc;
        if (std::min({wa, wb, wc}) < -0.00001) continue;
        const double height = wa * a.elevation + wb * b.elevation + wc * c.elevation;
        if ((material && (a.material != *material || b.material != *material || c.material != *material)) ||
            !(height >= lower && height <= upper)) {
            throw std::runtime_error("Wrong coastal surface at (" + std::to_string(position.x) + ", " +
                std::to_string(position.y) + "), elevation " + std::to_string(height));
        }
        found = true;
    }
    if (!found) {
        throw std::runtime_error("Missing coastal surface at (" + std::to_string(position.x) + ", " +
                                 std::to_string(position.y) + ")");
    }
}

void testCoastalSurface(const std::filesystem::path& cache) {
    constexpr chart::Bounds tile{-200, -200, 200, 200};
    const auto sea = cache / "coastal-enc-depth.tif";
    const auto regional = cache / "coastal-regional.tif";
    const auto dem = cache / "coastal-land-dem.tif";
    writeElevationFixture(sea, tile, [](double x, double y) {
        return x < 0 && y < -60 ? -8.0F : noElevation;
    });
    writeElevationFixture(regional, tile, [](double, double y) { return y > 80 ? -28.0F : 14.0F; });
    writeElevationFixture(dem, tile, [](double x, double) { return x >= 0 ? 12.0F : noElevation; });
    const std::array sources{
        chart::ReliefRaster{sea, 0, false, chart::ReliefRasterKind::encDepth},
        chart::ReliefRaster{dem, 0, true, chart::ReliefRasterKind::landDem},
        chart::ReliefRaster{regional}
    };
    constexpr chart::Point west{-250, -85.8}, east{250, 89.2};
    const auto mainland = polygon(std::array{west, east, chart::Point{250, 250}, chart::Point{-250, 250}});
    const auto ocean = polygon(std::array{chart::Point{-250, -250}, chart::Point{250, -250}, east, west});
    const auto island = polygon(std::array{chart::Point{62, -116}, chart::Point{68, -116},
                                          chart::Point{68, -112}, chart::Point{62, -112}});
    const auto inlet = polygon(std::array{chart::Point{-69, 114}, chart::Point{-59, 114},
                                         chart::Point{-59, 123}, chart::Point{-69, 123}});
    const OGRGeometryUniquePtr mainlandWithWater(mainland.Difference(&inlet));
    const OGRGeometryUniquePtr oceanWithLand(ocean.Difference(&island));
    OGRMultiPolygon land, water;
    if (!mainlandWithWater || !oceanWithLand ||
        land.addGeometry(mainlandWithWater.get()) != OGRERR_NONE || land.addGeometry(&island) != OGRERR_NONE ||
        water.addGeometry(oceanWithLand.get()) != OGRERR_NONE || water.addGeometry(&inlet) != OGRERR_NONE) {
        throw std::runtime_error("Cannot construct the coastal fixture with separate land and water");
    }
    const auto landWkb = encodePolygon(land);
    const auto waterWkb = encodePolygon(water);
    const std::array masks{chart::ReliefSurfaceMask{landWkb, waterWkb}};
    const std::array shorelines{chart::ReliefContourSegment{west, east, 0}};
    const std::array controls{
        chart::ReliefControl{{-47.5, -35.75}, -3.25F, chart::ReliefControlKind::depth},
        chart::ReliefControl{{48.125, -149.625}, 0.75F, chart::ReliefControlKind::depth},
        chart::ReliefControl{{80.75, 134.125}, -20.0F, chart::ReliefControlKind::depth}
    };
    const auto mesh = chart::prepareReliefMesh(tile, sources, 40, {}, controls, shorelines, masks);
    using Material = chart::ReliefMaterial;
    // Check both sides of an off-grid boundary. The regional source thinks
    // this part of the harbor is land. Exact coast samples must meet at zero.
    for (int x = -185; x <= 185; x += 5) {
        const double latitude = west.y + (x - west.x) * (east.y - west.y) / (east.x - west.x);
        expectSurface(mesh, {static_cast<double>(x), latitude}, {}, -0.04F, 0.04F);
        expectSurface(mesh, {static_cast<double>(x), latitude + 0.18}, Material::land, -0.001F, 14);
        expectSurface(mesh, {static_cast<double>(x), latitude - 0.18}, Material::water, -12, 0.001F);
    }
    // No regular mesh point falls inside the small island. Its boundaries
    // still prevent adjoining seabed from drawing over it.
    expectSurface(mesh, {64.8, -114.2}, Material::land, -0.001F, 12.01F);
    expectSurface(mesh, {64.8, -116.4}, Material::water, -28, 0.001F);
    expectSurface(mesh, {-63.8, 119.1}, Material::water, -28.01F, 0.001F);
    expectSurface(mesh, {-58.8, 119.1}, Material::land, -0.001F, 0.001F);
    expectSurface(mesh, {-140, -130}, Material::water, -8.01F, -7.99F);
    expectSurface(mesh, controls[0].position, Material::water, -3.26F, -3.24F);
    expectSurface(mesh, controls[1].position, Material::water, 0.74F, 0.76F);
    expectSurface(mesh, controls[2].position, Material::land, -0.001F, 12.01F);

    const std::array partialMasks{chart::ReliefSurfaceMask{{}, waterWkb}};
    const auto partial = chart::prepareReliefMesh(tile, sources, 40, {}, {}, shorelines, partialMasks);
    for (int x = 20; x <= 185; x += 5) {
        const double y = west.y + (x - west.x) * (east.y - west.y) / (east.x - west.x);
        expectSurface(partial, {static_cast<double>(x), y}, {}, -0.04F, 0.04F);
    }
}

void testEnrichedRelief(const std::filesystem::path& cache) {
    const chart::Bounds tile{-200, -200, 200, 200};
    const auto regional = cache / "regional.tif";
    const auto detailedLand = cache / "land-dem.tif";
    const auto shoreline = cache / "land-shoreline.tif";
    const auto chartDepth = cache / "enc-depth.tif";
    writeElevationFixture(regional, tile, [](double, double y) {
        return y < -45 ? -25.0F : y < 0 ? -5.0F : 20.0F;
    });
    writeElevationFixture(detailedLand, tile, [](double x, double y) { return x < 0 && y > 25 ? 42.0F : 30.0F; });
    writeElevationFixture(shoreline, tile, [](double x, double y) {
        return x > 60 && x < 160 && y > -35 && y < -5 ? 12.0F : noElevation;
    });
    writeElevationFixture(chartDepth, tile, [](double x, double y) {
        return x < 50 && y < -25 ? -7.0F : noElevation;
    });
    // Put the regional raster first to verify that provenance, rather than
    // arrival or argument order, protects finer charted observations.
    const std::array sources{
        chart::ReliefRaster{regional, 1.5},
        chart::ReliefRaster{shoreline, 0, true, chart::ReliefRasterKind::landDem},
        chart::ReliefRaster{detailedLand, 0, true},
        chart::ReliefRaster{chartDepth, 0, false, chart::ReliefRasterKind::encDepth}
    };
    const std::array controls{
        chart::ReliefControl{{132.25, -108.75}, -12.75F, chart::ReliefControlKind::depth},
        chart::ReliefControl{{-43.75, -98.25}, -3.25F, chart::ReliefControlKind::depth},
        chart::ReliefControl{{-85.25, -110.5}, -1.75F, chart::ReliefControlKind::depthLimit},
        chart::ReliefControl{{-110.25, -140.25}, 1.75F, chart::ReliefControlKind::depth}
    };
    const std::array shorelines{chart::ReliefContourSegment{{-160, 110}, {-60, 110}, 0}};
    const auto mesh = chart::prepareReliefMesh(tile, sources, 40, {}, controls, shorelines);
    if (mesh.indices.empty() || std::abs(heightAt(mesh, {-170, -170}) - (-7.0F)) > 0.05F ||
        std::abs(heightAt(mesh, {-150, 150}) - 42.0F) > 0.05F ||
        std::abs(heightAt(mesh, {160, 160}) - 30.0F) > 0.05F) {
        throw std::runtime_error("Relief fusion did not retain charted depths and the DEM's inland elevations");
    }
    if (std::abs(heightAt(mesh, {180, -170}) - (-23.5F)) > 0.05F) {
        throw std::runtime_error("Regional bathymetry did not fill the uncharted water with its configured datum offset");
    }
    if (std::abs(heightAt(mesh, {100, -20}) - 12.0F) > 0.05F ||
        std::abs(heightAt(mesh, {-100, -20}) - (-3.5F)) > 0.05F) {
        throw std::runtime_error("Only a known finer land DEM should recover dry footprints from coarse regional water");
    }
    for (const auto& control : controls) {
        if (std::abs(heightAt(mesh, control.position) - control.elevation) > 0.01F) {
            throw std::runtime_error("A relief control was rounded to the grid or overwritten by a coarser source");
        }
    }
    if (mesh.shorelines.size() < 2 || mesh.shorelines.size() % 2 != 0 ||
        std::ranges::any_of(mesh.shorelines, [](const chart::ReliefVertex& point) {
            return std::abs(point.y - 110.0F) > 0.01F || std::abs(point.elevation) > 0.01F;
        })) {
        throw std::runtime_error("The shoreline changed position or left the zero metre water datum");
    }
    const std::array<chart::Point, 3> coastPoints{{{-160, 110}, {-110, 110}, {-60, 110}}};
    for (const auto point : coastPoints) {
        if (std::abs(heightAt(mesh, point)) > 0.01F) {
            throw std::runtime_error("The terrain mesh did not meet water level at the charted shoreline");
        }
    }
}

void testSeabedShape(const std::filesystem::path& cache) {
    constexpr chart::Bounds tile{-200, -200, 200, 200};
    const auto chartDepth = cache / "depth-flat.tif";
    const auto regionalDepth = cache / "depth-depression.tif";
    writeElevationFixture(chartDepth, tile, [](double x, double) { return x < 80 ? -8.0F : noElevation; });
    writeElevationFixture(regionalDepth, tile, [](double x, double y) {
        return std::abs(x) < 5 && std::abs(y) < 5 ? -32.0F : -25.0F;
    });
    const std::array controls{
        chart::ReliefControl{{-20.25, 0}, -11.75F, chart::ReliefControlKind::depth},
        chart::ReliefControl{{20.25, 0}, -6.5F, chart::ReliefControlKind::depth}
    };
    float previousDepth = 0;
    for (const double offset : {0.0, 9.0}) {
        const std::array rasters{
            chart::ReliefRaster{chartDepth, 0, false, chart::ReliefRasterKind::encDepth},
            chart::ReliefRaster{regionalDepth, offset}
        };
        const auto mesh = chart::prepareReliefMesh(tile, rasters, 40, {}, controls);
        for (const auto& control : controls) {
            if (std::abs(heightAt(mesh, control.position) - control.elevation) > 0.01F) {
                throw std::runtime_error("Regional seabed shape displaced an original chart sounding");
            }
        }
        const auto depth = heightAt(mesh, {0, 0});
        if (depth > -8.2F || depth < -10.0F || (offset != 0 && std::abs(depth - previousDepth) > 0.01F) ||
            std::abs(heightAt(mesh, {150, 0}) - (offset - 25)) > 0.05F) {
            throw std::runtime_error("Regional seabed shape was lost or mixed the chart's depth with a second datum");
        }
        previousDepth = depth;
    }

    const auto chartRidge = cache / "depth-enc-ridge.tif";
    const auto regionalFlat = cache / "depth-regional-flat.tif";
    writeElevationFixture(chartRidge, tile, [](double x, double y) {
        return std::abs(x) < 5 && std::abs(y) < 5 ? -3.0F : -8.0F;
    });
    writeElevationFixture(regionalFlat, tile, [](double, double) { return -25.0F; });
    const std::array ridgeSources{
        chart::ReliefRaster{chartRidge, 0, false, chart::ReliefRasterKind::encDepth},
        chart::ReliefRaster{regionalFlat, 0}
    };
    const auto encOnly = chart::prepareReliefMesh(tile, std::span(ridgeSources).first(1), 40, {}, controls);
    const auto fused = chart::prepareReliefMesh(tile, ridgeSources, 40, {}, controls);
    if (std::abs(heightAt(encOnly, {0, 0}) - (-3.0F)) > 0.05F ||
        heightAt(fused, {0, 0}) > -3.2F || heightAt(fused, {0, 0}) < -4.0F ||
        std::abs(heightAt(fused, {40, 0}) - (-8.0F)) > 0.05F) {
        throw std::runtime_error("Supplemental bathymetry did not soften the unobserved ENC ridge without replacing it");
    }
}

void testObservedTileSeam(const std::filesystem::path& cache) {
    const auto path = cache / "charted-seam.tif";
    writeElevationFixture(path, {-100, -100, 100, 100}, [](double, double) { return -8.0F; });
    const std::array sources{chart::ReliefRaster{path, 0, false, chart::ReliefRasterKind::encDepth}};
    constexpr chart::Point seam{0, -33.125};
    const std::array controls{
        chart::ReliefControl{seam, -2.0F, chart::ReliefControlKind::depth},
        chart::ReliefControl{seam, -20.0F, chart::ReliefControlKind::depth},
        chart::ReliefControl{seam, -3.0F, chart::ReliefControlKind::depthLimit}
    };
    for (const auto bounds : {chart::Bounds{-100, -100, 0, 0}, chart::Bounds{0, -100, 100, 0}}) {
        const auto mesh = chart::prepareReliefMesh(bounds, sources, 20, {}, controls);
        const auto usesObservation = std::ranges::any_of(mesh.indices, [&](std::uint32_t index) {
            const auto& vertex = mesh.vertices.at(index);
            return std::abs(mesh.origin.x + vertex.x - seam.x) < 0.01 &&
                   std::abs(mesh.origin.y + vertex.y - seam.y) < 0.01;
        });
        if (!usesObservation || std::abs(heightAt(mesh, seam) - (-2.0F)) > 0.01F) {
            throw std::runtime_error("Adjacent relief tiles lost the finer chart sounding at their shared edge");
        }
    }
}

void testShorelineWithoutDem() {
    constexpr chart::Bounds bounds{-100, -100, 100, 100};
    const std::array shorelines{chart::ReliefContourSegment{{-130, -25}, {160, -25}, 0}};
    const auto coast = chart::prepareReliefMesh(bounds, {}, 20, {}, {}, shorelines);
    if (!coast.vertices.empty() || !coast.indices.empty() ||
        coast.shorelines.size() < 2 || coast.shorelines.size() % 2 != 0 ||
        std::abs(coast.shorelines.front().x + 100.0F) > 0.01F ||
        std::abs(coast.shorelines.back().x - 100.0F) > 0.01F ||
        std::ranges::any_of(coast.shorelines, [](const chart::ReliefVertex& point) {
            return std::abs(point.y + 25.0F) > 0.01F || std::abs(point.elevation) > 0.01F;
        })) {
        throw std::runtime_error("An encoded shoreline should remain at sea level where no DEM is available");
    }
}

void testObliqueShoreline(const std::filesystem::path& cache) {
    constexpr chart::Bounds bounds{-200, -200, 200, 200};
    const auto raster = cache / "oblique-shoreline.tif";
    writeElevationFixture(raster, bounds, [](double, double) { return 40.0F; });
    const std::array sources{chart::ReliefRaster{raster}};
    const std::array coast{chart::ReliefContourSegment{{-160.1, 111.7}, {-60.5, 148.9}, 0}};
    const auto mesh = chart::prepareReliefMesh(bounds, sources, 40, {}, {}, coast);
    const auto cross = [](chart::Point a, chart::Point b) { return a.x * b.y - a.y * b.x; };
    for (int i = 0; i <= 2000; ++i) {
        const double fraction = i / 2000.0;
        const auto& [start, end, elevation] = coast.front();
        const chart::Point point{std::lerp(start.x, end.x, fraction), std::lerp(start.y, end.y, fraction)};
        bool found = false;
        for (std::size_t face = 0; face < mesh.indices.size(); face += 3) {
            const auto& a = mesh.vertices[mesh.indices[face]];
            const auto& b = mesh.vertices[mesh.indices[face + 1]];
            const auto& c = mesh.vertices[mesh.indices[face + 2]];
            const chart::Point ab{static_cast<double>(b.x) - a.x, static_cast<double>(b.y) - a.y};
            const chart::Point ac{static_cast<double>(c.x) - a.x, static_cast<double>(c.y) - a.y};
            const chart::Point ap{point.x - a.x, point.y - a.y};
            const double area = cross(ab, ac);
            if (area <= 0) continue;
            const double wb = cross(ap, ac) / area;
            const double wc = cross(ab, ap) / area;
            const double wa = 1 - wb - wc;
            if (std::min({wa, wb, wc}) < -0.00001) continue;
            const double height = wa * a.elevation + wb * b.elevation + wc * c.elevation;
            if (std::abs(height - elevation) > 0.01) {
                throw std::runtime_error("The relief surface left zero between oblique shoreline observations");
            }
            found = true;
            break;
        }
        if (!found) throw std::runtime_error("The relief surface has a hole along the charted shoreline");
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

void testOriginalShoreline(const std::filesystem::path& archive, const std::filesystem::path& working,
                           std::span<const chart::ReliefContourSegment> shoreline) {
    const auto files = chart::extractEncArchive(archive, working);
    const char* drivers[]{"S57", nullptr};
    const char* options[]{"UPDATES=APPLY", nullptr};
    const std::unique_ptr<GDALDataset, decltype(&GDALClose)> raw(files.empty() ? nullptr : static_cast<GDALDataset*>(
        GDALOpenEx(files.front().c_str(), GDAL_OF_VECTOR, drivers, options, nullptr)), GDALClose);
    if (!raw || shoreline.empty()) throw std::runtime_error("The Boston ENC did not provide a usable shoreline");
    const auto matches = [](const OGRLineString& line, int index, chart::Point point) {
        const auto expected = chart::mercator(line.getX(index), line.getY(index));
        return std::hypot(expected.x - point.x, expected.y - point.y) < 1e-5;
    };
    std::size_t sample = 0;
    const auto checkLine = [&](const OGRLineString& line) {
        for (int i = 1; i < line.getNumPoints(); ++i) {
            if (line.getX(i - 1) == line.getX(i) && line.getY(i - 1) == line.getY(i)) continue;
            if (sample == shoreline.size() || !matches(line, i - 1, shoreline[sample].start) ||
                !matches(line, i, shoreline[sample].end) || shoreline[sample].elevation != 0) {
                throw std::runtime_error("ENC relief altered the original Boston shoreline geometry");
            }
            ++sample;
        }
    };
    for (const auto* layer : {"COALNE", "SLCONS"}) {
        auto* coast = raw->GetLayerByName(layer);
        if (!coast) throw std::runtime_error("The Boston ENC is missing an expected shoreline layer");
        const auto before = sample;
        while (auto* next = coast->GetNextFeature()) {
            const std::unique_ptr<OGRFeature, decltype(&OGRFeature::DestroyFeature)> feature(next, OGRFeature::DestroyFeature);
            if (std::string_view(layer) == "SLCONS") {
                const auto level = feature->GetFieldAsInteger("WATLEV");
                if (level == 3 || level == 4 || level == 5 || level == 7) continue;
            }
            const auto* geometry = feature->GetGeometryRef();
            if (!geometry || geometry->IsEmpty()) continue;
            if (wkbFlatten(geometry->getGeometryType()) == wkbLineString) {
                checkLine(*geometry->toLineString());
            } else if (wkbFlatten(geometry->getGeometryType()) == wkbPolygon) {
                const auto& polygon = *geometry->toPolygon();
                checkLine(*polygon.getExteriorRing());
                for (int i = 0; i < polygon.getNumInteriorRings(); ++i) checkLine(*polygon.getInteriorRing(i));
            }
        }
        if (sample == before) throw std::runtime_error("A Boston ENC shoreline layer contained no segments");
    }
    if (sample != shoreline.size()) throw std::runtime_error("ENC relief added lines to the charted Boston shoreline");
}

void testBusyEncRelief(const std::filesystem::path& cache, const std::filesystem::path& seed) {
    const std::string cell = "US5BOSCD";
    const auto archive = cache / "noaa" / (cell + ".zip");
    std::filesystem::create_directories(archive.parent_path());
    std::filesystem::copy_file(seed / "noaa" / (cell + ".zip"), archive);
    const auto southwest = chart::mercator(-71.025, 42.300);
    const auto northeast = chart::mercator(-70.950, 42.375);
    const std::array sources{chart::EncReliefCell{
        cell, {southwest.x, southwest.y, northeast.x, northeast.y}, chart::EncSource{archive, {}}, 20000, 5
    }};

    // Supply only the ENC archive and leave the ENC download queue busy for
    // the entire viewport request. Cached chart geometry still has to appear.
    chart::PreparationPool pool(2);
    std::counting_semaphore<64> available{0};
    chart::ReliefLoader loader(pool, cache, true, false, 0, [&] { available.release(); });
    const chart::View view{chart::mercator(-71.006, 42.333), 2, 0, 80};
    loader.requestViewport(view, {320, 200}, true, true, sources);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (available.try_acquire_until(deadline)) {
        const auto update = loader.take();
        if (!update || !update->ready) continue;
        const auto detail = chart::prepareEncRelief(cache, cell, sources.front().source);
        if (!detail || update->meshes.empty()) {
            throw std::runtime_error("A cached ENC did not provide any relief while the chart queue was busy");
        }
        if (detail->landWkb.empty()) throw std::runtime_error("The cached ENC did not retain its LNDARE geometry");
        OGRGeometry* decoded = nullptr;
        if (detail->coverageWkb.empty() || OGRGeometryFactory::createFromWkb(
                detail->coverageWkb.data(), nullptr, &decoded, detail->coverageWkb.size()) != OGRERR_NONE) {
            throw std::runtime_error("The cached ENC did not retain its M_COVR coverage geometry");
        }
        const OGRGeometryUniquePtr coverage(decoded);
        const OGRPoint center(view.center.x, view.center.y);
        if (!coverage || coverage->IsEmpty() || !coverage->IsValid() || !coverage->Intersects(&center)) {
            throw std::runtime_error("The cached ENC coverage did not include its Boston viewport in Web Mercator");
        }
        decoded = nullptr;
        if (detail->waterWkb.empty() || OGRGeometryFactory::createFromWkb(
                detail->waterWkb.data(), nullptr, &decoded, detail->waterWkb.size()) != OGRERR_NONE) {
            throw std::runtime_error("The cached ENC did not retain its DEPARE and DRGARE geometry");
        }
        const OGRGeometryUniquePtr water(decoded);
        if (!water || water->IsEmpty() || !water->IsValid()) {
            throw std::runtime_error("The charted water footprint was invalid");
        }
        const OGRGeometryUniquePtr outside(water->Difference(coverage.get()));
        if (!outside || (!outside->IsEmpty() && OGR_G_Area(OGRGeometry::ToHandle(outside.get())) > 0.001)) {
            throw std::runtime_error("The charted water footprint extended past M_COVR coverage");
        }
        testOriginalShoreline(archive, cache / "original-enc", detail->shorelines);
        if (std::ranges::none_of(update->meshes, [](const auto& tile) { return !tile.second->shorelines.empty(); })) {
            throw std::runtime_error("Offline relief omitted the chart's shoreline from the visible terrain");
        }
        for (const auto& control : detail->controls) {
            if (control.kind != chart::ReliefControlKind::depth || control.elevation >= 0) continue;
            for (const auto& [tile, mesh] : update->meshes) {
                (void)tile;
                const auto point = control.position;
                if (std::ranges::any_of(mesh->indices, [&](std::uint32_t index) {
                    const auto& vertex = mesh->vertices.at(index);
                    return std::abs(mesh->origin.x + vertex.x - point.x) < 0.025 &&
                           std::abs(mesh->origin.y + vertex.y - point.y) < 0.025 &&
                           std::abs(vertex.elevation - control.elevation) < 0.01F &&
                           vertex.material == chart::ReliefMaterial::water;
                })) return;
            }
        }
        throw std::runtime_error("Offline relief omitted the chart's original sounding positions and depths");
    }
    throw std::runtime_error("A busy chart download queue blocked relief from an already available ENC");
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
        const bool checkEnc = argc == 3 && std::string_view(argv[1]) == "--check-enc";
        if (argc != 1 && !checkEnc) {
            std::cerr << "Usage: relief-tests [--write-boston-dem CACHE_DIR | --check-enc SEED_CACHE]\n";
            return 2;
        }
        auto temporary = (std::filesystem::temp_directory_path() / "chart-relief-test-XXXXXX").string();
        if (!mkdtemp(temporary.data())) throw std::runtime_error("Cannot create relief test cache");
        cache = temporary;
        if (checkEnc) {
            testBusyEncRelief(cache, argv[2]);
        } else {
            testMesh(cache);
            testChartedLandPriority(cache);
            testCoastalSurface(cache);
            testEnrichedRelief(cache);
            testSeabedShape(cache);
            testObservedTileSeam(cache);
            testShorelineWithoutDem();
            testObliqueShoreline(cache);
            testTileSelection();
            testParallelPreparation(cache);
        }
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        result = 1;
    }
    if (!cache.empty()) std::filesystem::remove_all(cache);
    return result;
}
