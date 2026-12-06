#include "cache.hpp"
#include "navigation.hpp"
#include "noaa_catalog.hpp"
#include "noaa_raster.hpp"

#include <array>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <memory>
#include <numbers>
#include <stdexcept>
#include <string>

#include <unistd.h>

namespace {

namespace fs = std::filesystem;

void expect(bool value, const char* message) {
    if (!value) {
        throw std::runtime_error(message);
    }
}

bool close(double a, double b) {
    return std::abs(a - b) < 1e-7;
}

void testNavigation() {
    chart::Navigation navigation;
    navigation.fit({-4000, -2000, 4000, 2000}, {1000, 500});
    const chart::Point original{720, 150};
    const auto expected = navigation.worldAt(original);
    navigation.zoom(0.5, original);
    auto actual = navigation.worldAt(original);
    expect(close(expected.x, actual.x) && close(expected.y, actual.y), "Mouse zoom moved its anchor");

    const chart::Point destination{580, 360};
    navigation.transform(1.4, original, destination);
    actual = navigation.worldAt(destination);
    expect(close(expected.x, actual.x) && close(expected.y, actual.y), "Pinch moved its anchor");

    navigation.pan({-100, 40});
    actual = navigation.worldAt({destination.x - 100, destination.y + 40});
    expect(close(expected.x, actual.x) && close(expected.y, actual.y), "Drag moved its anchor");

    const chart::Chart east{"east", {chart::worldWidth * 0.5 - 100.0, -50.0,
                                       chart::worldWidth * 0.5 - 10.0, 50.0}, 0, 0, {}};
    const chart::Chart west{"west", {-chart::worldWidth * 0.5 + 10.0, -50.0,
                                       -chart::worldWidth * 0.5 + 100.0, 50.0}, 0, 0, {}};
    const std::array cellBounds{east.bounds, west.bounds};
    const auto bounds = chart::combinedBounds(cellBounds);
    expect(close(bounds.east - bounds.west, 200.0), "Initial extent crossed the long way around the world");
    navigation.fit(bounds, {500, 200});
    expect(close(std::abs(navigation.view().center.x), chart::worldWidth * 0.5), "Wrong dateline center");
}

void testOrientation() {
    const chart::Point viewport{1000, 500};
    chart::Navigation navigation;
    navigation.restore({{0, 0}, 1, 90, 60}, viewport);
    const auto right = navigation.worldAt({600, 250});
    const auto down = navigation.worldAt({500, 300});
    expect(close(right.x, 0) && close(right.y, 100), "Clockwise rotation did not turn north to the right");
    expect(close(down.x, 100) && close(down.y, 0), "Tilt did not compress the rotated vertical axis");

    const auto bounds = chart::viewportBounds(navigation.view(), viewport);
    expect(close(bounds.west, -500) && close(bounds.east, 500) &&
           close(bounds.south, -500) && close(bounds.north, 500),
           "The visible bounds did not account for rotation and tilt");

    const chart::Point anchor{690, 340};
    const chart::Point destination{235, 110};
    const auto anchored = navigation.worldAt(anchor);
    navigation.orient(125, -35, anchor);
    auto actual = navigation.worldAt(anchor);
    expect(close(actual.x, anchored.x) && close(actual.y, anchored.y), "Orientation moved its anchor");
    navigation.transform(0.5, anchor, destination, -80, 100);
    actual = navigation.worldAt(destination);
    expect(close(actual.x, anchored.x) && close(actual.y, anchored.y),
           "A simultaneous drag, zoom, and reorientation moved its anchor");
    expect(close(navigation.view().rotation, 135) && close(navigation.view().tilt, 80),
           "Rotation did not wrap or tilt did not clamp");

    navigation.restore({{0, 0}, 1, 0, 80}, viewport);
    const auto steepBounds = chart::viewportBounds(navigation.view(), viewport);
    const auto lowerEdge = navigation.worldAt({viewport.x * 0.5, viewport.y});
    expect(close(steepBounds.west, -500) && close(steepBounds.east, 500) &&
           close(steepBounds.south, lowerEdge.y) && steepBounds.south < -1000 &&
           close(steepBounds.north, -lowerEdge.y), "The 80-degree footprint omitted visible terrain");

    navigation.restore({chart::mercator(179.9, 42), 250, 25, 50}, viewport);
    const auto noaa = chart::noaaViewport(navigation.view(), viewport);
    expect(noaa.area.west > noaa.area.east, "The oriented NOAA viewport lost its antimeridian crossing");
    for (const auto& corner : {chart::Point{0, 0}, chart::Point{viewport.x, 0},
                               chart::Point{0, viewport.y}, viewport}) {
        const auto world = navigation.worldAt(corner);
        const double longitude = std::remainder(world.x * (360.0 / chart::worldWidth), 360.0);
        const double latitude = std::atan(std::sinh(world.y * (2.0 * std::numbers::pi / chart::worldWidth))) *
                                (180.0 / std::numbers::pi);
        constexpr double tolerance = 1e-7;
        expect((longitude >= noaa.area.west - tolerance || longitude <= noaa.area.east + tolerance) &&
               latitude >= noaa.area.south - tolerance && latitude <= noaa.area.north + tolerance,
               "The oriented NOAA viewport omitted a visible corner");
    }
}

void testNoaaArea(const fs::path& root) {
    const auto wrapped = chart::parseNoaaArea("170,51,-170,55");
    expect(wrapped.west == 170 && wrapped.east == -170, "Area parsing lost the dateline");
    for (const auto* invalid : {"-71,42,42", "-71,42,-70,42", "181,40,-70,42", "-71,42,-70,43,7"}) {
        bool rejected = false;
        try {
            (void)chart::parseNoaaArea(invalid);
        } catch (const std::invalid_argument&) {
            rejected = true;
        }
        expect(rejected, "Accepted malformed NOAA chart area");
    }

    fs::create_directories(root / "noaa");
    {
        std::ofstream catalog(root / "noaa" / "catalog-v1.txt");
        catalog << "NOAA-ENC-COVERAGE-1 5\n"
                << "US5TESTA 175 53 178 54\n"
                << "US2TESTA 173 51 181 55\n"
                << "US5TESTA -179 52 -176 54\n"
                << "US5TESTB -175 52 -171 54\n"
                << "US5TESTC -155 51 -150 55\n";
    }
    const auto cells = chart::noaaCellsForArea(wrapped, root, false, true);
    expect(cells == std::vector<std::string>{"US2TESTA", "US5TESTA", "US5TESTB"},
        "Area selection missed dateline coverage, duplicate removal, or chart ordering");
}

void testNoaaPrefetch(const fs::path& root) {
    const auto downloads = root / "noaa";
    fs::create_directories(downloads);
    {
        std::ofstream catalog(downloads / "catalog-v1.txt");
        catalog << "NOAA-ENC-COVERAGE-1 14\n"
                << "US1OVERV -180 -85 180 85\n"
                << "US5VISIB -70.1 41.9 -69.9 42.1\n"
                << "US5NEARV -71 42.06 -70.05 42.14\n"
                << "US5CENVA -70.02 42.089 -69.98 42.1\n"
                << "US6LOCAL -70.01 42.03 -69.99 42.04\n"
                << "US5BROAD -72 42.3 -50 42.6\n"
                << "US5NEARA -70.02 42.4 -69.98 42.5\n"
                << "US5NEARB -70.02 42.4 -69.98 42.5\n"
                << "US5NEARA -70.02 43.4 -69.98 43.5\n"
                << "US5EDGEA -70.02 45.3 -69.98 45.4\n"
                << "US5FARAA -70.02 45.36 -69.98 45.5\n"
                << "US5WRAPD -173 80.05 -172 80.1\n"
                << "US5WRAPE 175 81 176 81.1\n"
                << "US5WRAPF -152 80.2 -151 80.5\n";
    }
    const chart::NoaaViewport harbor{{-70.1, 41.9, -69.9, 42.1}, 5};
    const auto selected = chart::noaaCellsForViewportAndNearby(harbor, root, false, false);
    expect(selected.visible == std::vector<std::string>{"US1OVERV", "US5VISIB", "US5NEARV", "US5CENVA"},
        "Visible cells were not selected by usage band and nearest coverage");
    expect(selected.nearby == std::vector<std::string>{"US6LOCAL", "US5BROAD", "US5NEARA", "US5NEARB", "US5EDGEA"},
        "Nearby cells missed the 200 NM radius, nearest coverage order, or duplicate removal");

    const auto center = chart::mercator(179.9, 80.0);
    const auto world = chart::noaaViewport({center, chart::worldWidth / 1000}, {1000, 600});
    expect(world.area.west == -180.0 && world.area.east == 180.0, "Expected a whole-world viewport");
    const auto wrapped = chart::noaaCellsForViewportAndNearby(world, root, false, false);
    expect(wrapped.nearby == std::vector<std::string>{"US5WRAPE", "US5WRAPD"},
        "Nearby cells missed the actual viewport center or high-latitude antimeridian coverage");

    for (const auto* cell : {"US1OVERV", "US5VISIB", "US5BROAD", "US5EDGEA"}) {
        std::ofstream archive(downloads / (std::string(cell) + ".zip"));
    }
    const auto offline = chart::noaaCellsForViewportAndNearby(harbor, root, false, true);
    expect(offline.visible == std::vector<std::string>{"US1OVERV", "US5VISIB"} &&
            offline.nearby == std::vector<std::string>{"US5BROAD", "US5EDGEA"},
        "Offline selection included cells without cached ZIPs");
}

void testOfflineCoverage(const fs::path& root) {
    const auto downloads = root / "noaa";
    fs::create_directories(downloads);
    {
        std::ofstream catalog(downloads / "catalog-v1.txt");
        catalog << "NOAA-ENC-COVERAGE-1 5\n"
                << "US3WESTA 179 -1 180 0\n"
                << "US4WESTB 179 0 180 1\n"
                << "US5WESTC 179.2 -0.5 179.8 0.5\n"
                << "US5EASTA -180 -1 -179 1\n"
                << "US6EASTB -179.8 -0.8 -179.2 0.8\n";
    }
    for (const auto* cell : {"US3WESTA", "US4WESTB", "US5WESTC", "US5EASTA", "US6EASTB"}) {
        std::ofstream archive(downloads / (std::string(cell) + ".zip"));
    }
    const chart::NoaaViewport viewport{{179, -1, -179, 1}, 4};
    const std::vector<std::string> normal{"US3WESTA", "US4WESTB"};
    const std::vector<std::string> offline{"US3WESTA", "US4WESTB", "US5EASTA"};
    expect(chart::noaaCellsForViewport(viewport, root, false, false) == normal,
           "Online viewport selection bypassed the requested scale bands");
    expect(chart::noaaCellsForViewport(viewport, root, false, true) == offline,
           "Offline coverage missed a cached gap or loaded a redundant detail cell");
    expect(chart::noaaCellsForViewportAndNearby(viewport, root, false, true).visible == offline,
           "Offline viewport tracking lost the cached gap across the antimeridian");
}

void testNoaaSession(const fs::path& root) {
    expect(!chart::readNoaaSession(root), "A missing NOAA session should fall back to normal startup");
    const chart::NoaaSession source{{{-7900000.123456789, 5200000.987654321}, 3.141592653589793,
                                    -64.5, 80},
                                    {"US5BOSCD", "US5BOSCE"}};
    chart::writeNoaaSession(root, source);
    const auto restored = chart::readNoaaSession(root);
    expect(restored && restored->view.center.x == source.view.center.x &&
           restored->view.center.y == source.view.center.y &&
           restored->view.metersPerPixel == source.view.metersPerPixel &&
           restored->view.rotation == source.view.rotation && restored->view.tilt == source.view.tilt &&
           restored->cells == source.cells,
           "The cached NOAA session changed the viewport or chart IDs");
    std::ofstream(root / "last-noaa-view", std::ios::app) << "unexpected-data\n";
    expect(!chart::readNoaaSession(root), "Accepted a malformed NOAA session");
    std::ofstream(root / "last-noaa-view") << "NOAA-INTERACTIVE-VIEW-1\n-7900000 5200000 3 1\nUS5BOSCD\n";
    const auto legacy = chart::readNoaaSession(root);
    expect(legacy && legacy->view.rotation == 0 && legacy->view.tilt == 0 &&
           legacy->cells == std::vector<std::string>{"US5BOSCD"},
           "A legacy NOAA session did not restore as north-up and level");
}

void testCache(const fs::path& path) {
    const std::array<chart::Vertex, 6> vertices{{
        {0, 0, 0, 0, chart::color(70, 20, 200)},
        {4, 0, 2, 0, chart::color(70, 20, 201)},
        {0, 4, 0, 2, chart::color(70, 20, 202)},
        {0, 0, 0, 0, chart::color(255, 255, 255), 0.25F, 0.5F, -3.0F},
        {0, 0, 2, 0, chart::color(255, 255, 255), 0.75F, 0.5F, -3.0F},
        {0, 0, 0, 2, chart::color(255, 255, 255), 0.25F, 1.0F, -3.0F}
    }};
    const chart::Bounds bounds{100.0, 200.0, 104.0, 204.0};
    const chart::Chart source{
        "US5CACHE", bounds, 25000, 5,
        {{{100.0, 200.0}, bounds, 7, 12.0F, {vertices.begin(), vertices.end()},
            {{chart::ReliefKind::area, 0, 3}, {chart::ReliefKind::buoy, 3, 3}}}},
        std::make_shared<const chart::SymbolAtlas>(chart::SymbolAtlas{{0, 0, 0, 255}, 1, 1})
    };
    chart::writeCache(path, source);
    const auto restored = chart::readCache(path);
    expect(restored.name == source.name && restored.compilationScale == source.compilationScale &&
        restored.usageBand == source.usageBand && restored.bounds.north == source.bounds.north,
        "Cached chart metadata changed");
    expect(restored.tiles.size() == 1 && restored.tiles.front().vertices.size() == vertices.size() &&
        restored.tiles.front().vertices[2].offsetY == vertices[2].offsetY &&
        restored.tiles.front().vertices[2].rgba == vertices[2].rgba, "Cached chart vertices changed");
    const auto& solid = restored.tiles.front().vertices.front();
    const auto& textured = restored.tiles.front().vertices.back();
    expect(solid.u == -1 && solid.v == 0 && solid.offsetScale == 0, "Solid vertex defaults changed");
    expect(textured.u == vertices.back().u && textured.v == vertices.back().v &&
        textured.offsetScale == vertices.back().offsetScale, "Cached atlas vertex changed");
    const auto& ranges = restored.tiles.front().reliefRanges;
    expect(ranges.size() == 2 && ranges.front().kind == chart::ReliefKind::area &&
        ranges.back().kind == chart::ReliefKind::buoy && ranges.back().firstVertex == 3 &&
        ranges.back().vertexCount == 3, "Cached steep relief feature ranges changed");
    expect(!restored.atlas, "The source loader must attach the shared atlas after reading each chart");

    auto invalid = source;
    auto& vertex = invalid.tiles.front().vertices.back();
    auto rejectsWrite = [&]() {
        try {
            chart::writeCache(path, invalid);
            return false;
        } catch (const std::runtime_error&) {
            return true;
        }
    };
    vertex.v = 1.5F;
    expect(rejectsWrite(), "Accepted out-of-range atlas coordinates");
    vertex = vertices.back();
    vertex.offsetScale = std::numeric_limits<float>::infinity();
    expect(rejectsWrite(), "Accepted a non-finite reference scale");
    vertex = vertices.front();
    expect(rejectsWrite(), "Accepted mixed solid and atlas vertices in the same triangle");
    vertex = vertices.back();
    auto& range = invalid.tiles.front().reliefRanges.back();
    range.firstVertex = 0;
    expect(rejectsWrite(), "Accepted overlapping relief features");
    range.firstVertex = 3;
    range.vertexCount = 6;
    expect(rejectsWrite(), "Accepted a relief range beyond the tile vertices");
    range.vertexCount = 3;
    range.kind = static_cast<chart::ReliefKind>(255);
    expect(rejectsWrite(), "Accepted an unknown relief feature kind");
    range.kind = chart::ReliefKind::geographicLabel;
    vertex.x += 1;
    expect(rejectsWrite(), "Accepted a relief label with inconsistent anchors");
    expect(chart::readCache(path).tiles.front().vertices.back().u == vertices.back().u,
        "Failed cache writes replaced the previous mesh");

    auto rejects = [&]() {
        try {
            (void)chart::readCache(path);
            return false;
        } catch (const std::exception&) {
            return true;
        }
    };

    {
        std::fstream file(path, std::ios::in | std::ios::out | std::ios::binary);
        file.seekg(-8, std::ios::end);
        char byte{};
        file.get(byte);
        file.seekp(-1, std::ios::cur);
        file.put(static_cast<char>(byte ^ 1));
        expect(static_cast<bool>(file), "Could not corrupt cache fixture");
    }
    expect(rejects(), "Accepted corrupt mesh");

    chart::writeCache(path, source);
    fs::resize_file(path, fs::file_size(path) - 1);
    expect(rejects(), "Accepted truncated mesh");
}

} // namespace

void testNoaaRasterPadding() {
    // A 1280 by 800 pixel view at 10 m per pixel off Boston.
    const chart::Bounds visible{-7911400.0, 5209000.0, -7898600.0, 5217000.0};
    const auto padded = chart::padNoaaRaster(visible, 1280, 800);
    expect(chart::noaaRasterCovers(padded, visible, 1280, 800), "Padded NOAA image does not cover its view");
    expect(close((padded.bounds.east - padded.bounds.west) / padded.width, 10.0) &&
               close((padded.bounds.north - padded.bounds.south) / padded.height, 10.0),
           "Padded NOAA image changed the portrayal scale");
    expect(padded.width >= 1280 + 2 * 320 && padded.height >= 800 + 2 * 200 &&
               padded.width % 128 == 0 && padded.height % 128 == 0,
           "NOAA image padding is not a quarter view on each side on the pixel grid");
    expect(static_cast<std::uint64_t>(padded.width) * padded.height <= chart::maxNoaaRasterPixels,
           "Padded NOAA image exceeds the pixel limit");

    // A small pan stays within the image and snaps to the same request.
    const chart::Bounds panned{visible.west + 900.0, visible.south - 400.0, visible.east + 900.0,
                               visible.north - 400.0};
    expect(chart::noaaRasterCovers(padded, panned, 1280, 800), "Small pan left the padded NOAA image");
    const auto again = chart::padNoaaRaster({visible.west + 30.0, visible.south, visible.east + 30.0,
                                             visible.north}, 1280, 800);
    expect(again.width == padded.width && again.height == padded.height &&
               again.bounds.west == padded.bounds.west && again.bounds.north == padded.bounds.north,
           "Nearby views do not share the snapped NOAA request");

    // A pan past the padding, or a zoom, needs another image.
    const chart::Bounds far{visible.west + 6000.0, visible.south, visible.east + 6000.0, visible.north};
    expect(!chart::noaaRasterCovers(padded, far, 1280, 800), "Distant pan reused the NOAA image");
    const chart::Bounds zoomed{visible.west + 100.0, visible.south + 100.0, visible.east - 100.0,
                               visible.north - 100.0};
    expect(!chart::noaaRasterCovers(padded, zoomed, 1280, 800), "Zoomed view reused the NOAA image");

    // Without room in the limits the view is requested exactly.
    const chart::Bounds wide{-7930000.0, 5200000.0, -7930000.0 + 3840.0 * 4, 5200000.0 + 2160.0 * 4};
    const auto full = chart::padNoaaRaster(wide, 3840, 2160);
    expect(full.width == 3840 && full.height == 2160 && full.bounds.west == wide.west,
           "NOAA image padding exceeded the size limits");
}

int main() {
    std::string temp = (fs::temp_directory_path() / "chart-tests-XXXXXX").string();
    if (::mkdtemp(temp.data()) == nullptr) {
        return 1;
    }
    int result = 0;
    try {
        testNavigation();
        testOrientation();
        testNoaaRasterPadding();
        testNoaaSession(fs::path(temp) / "session");
        testCache(fs::path(temp) / "cache.mesh");
        testNoaaArea(fs::path(temp));
        testNoaaPrefetch(fs::path(temp) / "prefetch");
        testOfflineCoverage(fs::path(temp) / "offline");
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        result = 1;
    }
    fs::remove_all(temp);
    return result;
}
