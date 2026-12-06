#include "charts.hpp"
#include "relief_mesh.hpp"
#include "renderer.hpp"

#include <SDL.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <memory>
#include <optional>
#include <stdexcept>
#include <utility>

namespace {

constexpr int width = 640;
constexpr int height = 400;

constexpr auto areaColor = chart::color(32, 64, 96);
constexpr auto reliefAreaColor = chart::color(52, 64, 76);
constexpr auto labelColor = chart::color(250, 0, 250);
constexpr auto soundingColor = chart::color(0, 250, 250);
constexpr auto otherSymbolColor = chart::color(250, 110, 0);
constexpr auto firstBuoyColor = chart::color(200, 0, 40);
constexpr auto secondBuoyColor = chart::color(40, 200, 0);
constexpr auto separateBuoyColor = chart::color(0, 40, 200);

void expect(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

struct Video {
    Video() {
        if (SDL_Init(SDL_INIT_VIDEO) != 0) throw std::runtime_error(SDL_GetError());
    }
    ~Video() { SDL_Quit(); }
};

std::array<chart::Point, 6> triangles(chart::Bounds bounds) {
    const chart::Point southwest{bounds.west, bounds.south}, southeast{bounds.east, bounds.south};
    const chart::Point northwest{bounds.west, bounds.north}, northeast{bounds.east, bounds.north};
    return {southwest, southeast, northeast, southwest, northeast, northwest};
}

void addMarker(chart::Tile& tile, chart::Point anchor, std::uint32_t color,
               std::optional<chart::ReliefKind> relief = std::nullopt) {
    tile.bounds.include(anchor);
    const auto first = static_cast<std::uint32_t>(tile.vertices.size());
    for (const auto offset : triangles({-12, -9, 12, 9})) {
        tile.vertices.push_back({static_cast<float>(anchor.x), static_cast<float>(anchor.y),
                                 static_cast<float>(offset.x), static_cast<float>(offset.y), color, 0.5F, 0.5F});
    }
    if (relief) tile.reliefRanges.push_back({*relief, first, 6});
}

chart::Chart testChart() {
    auto atlas = std::make_shared<chart::SymbolAtlas>();
    atlas->width = atlas->height = 1;
    atlas->rgba = {255, 255, 255, 255};
    atlas->background = chart::color(40, 45, 50);
    chart::Chart fixture;
    fixture.atlas = std::move(atlas);
    fixture.bounds = {-10000, -10000, 10000, 10000};
    chart::Tile area;
    area.bounds = fixture.bounds;
    for (const auto point : triangles(area.bounds)) {
        area.vertices.push_back({static_cast<float>(point.x), static_cast<float>(point.y), 0, 0, areaColor});
    }
    area.reliefRanges.push_back({chart::ReliefKind::area, 0, 6});
    fixture.tiles.push_back(std::move(area));

    chart::Tile symbols;
    symbols.order = 10;
    addMarker(symbols, {0, 300}, labelColor, chart::ReliefKind::geographicLabel);
    addMarker(symbols, {250, -130}, soundingColor);
    addMarker(symbols, {-130, 155}, otherSymbolColor);
    addMarker(symbols, {-280, 0}, firstBuoyColor, chart::ReliefKind::buoy);
    addMarker(symbols, {-245, 0}, secondBuoyColor, chart::ReliefKind::buoy);
    addMarker(symbols, {130, 0}, separateBuoyColor, chart::ReliefKind::buoy);
    fixture.tiles.push_back(std::move(symbols));
    return fixture;
}

std::shared_ptr<chart::ReliefMesh> surface(chart::Bounds bounds, float elevation,
                                          chart::ReliefMaterial material = chart::ReliefMaterial::inferred) {
    auto mesh = std::make_shared<chart::ReliefMesh>();
    mesh->bounds = bounds;
    mesh->minimumElevation = mesh->maximumElevation = elevation;
    for (const auto point : triangles(bounds)) {
        mesh->indices.push_back(static_cast<std::uint32_t>(mesh->vertices.size()));
        mesh->vertices.push_back({static_cast<float>(point.x), static_cast<float>(point.y),
                                  elevation, 0, 0, 1, material});
    }
    return mesh;
}

chart::Raster snapshot(chart::Renderer& renderer, chart::View view) {
    renderer.requestSnapshot();
    for (int attempt = 0; attempt < 50; ++attempt) {
        SDL_PumpEvents();
        if (renderer.draw(view)) {
            if (auto raster = renderer.takeSnapshot()) return std::move(*raster);
        }
        SDL_Delay(10);
    }
    throw std::runtime_error("Relief renderer did not produce a snapshot");
}

std::uint32_t pixel(const chart::Raster& image, int x, int y) {
    const auto index = (static_cast<std::size_t>(y) * image.width + x) * 4;
    return chart::color(image.rgba[index], image.rgba[index + 1], image.rgba[index + 2]);
}

bool hasColor(const chart::Raster& image, std::uint32_t color) {
    for (std::size_t index = 0; index < image.rgba.size(); index += 4) {
        if (chart::color(image.rgba[index], image.rgba[index + 1], image.rgba[index + 2]) == color) return true;
    }
    return false;
}

void testDecluttering(chart::Renderer& renderer, const chart::Chart& chart) {
    renderer.addChart(chart);
    // Partial DEM coverage puts a symbol in the uncovered area and an isolated
    // buoy on the shaded surface, so either half of the compositing path is tested.
    renderer.setRelief({surface({-155, -2400, 155, 2400}, 10)});
    const auto flat = snapshot(renderer, {{0, 0}, 2, 0, 60});
    for (const auto color : {labelColor, soundingColor, otherSymbolColor, firstBuoyColor, secondBuoyColor,
                             separateBuoyColor}) {
        expect(hasColor(flat, color), "The normal chart should render all fixture symbols at 60 degrees");
    }

    const auto far = snapshot(renderer, {{0, 0}, 10, 0, 80});
    expect(hasColor(far, labelColor), "A geographical label should remain visible in the relief overview");
    for (const auto color : {soundingColor, otherSymbolColor, firstBuoyColor, secondBuoyColor, separateBuoyColor}) {
        expect(!hasColor(far, color), "The relief overview should hide soundings and other symbols including buoys");
    }

    for (const double rotation : {0.0, 90.0}) {
        const auto close = snapshot(renderer, {{0, 0}, 2, rotation, 80});
        expect(hasColor(close, reliefAreaColor) && !hasColor(close, areaColor),
               "A muted chart area should fill gaps in the relief");
        expect(hasColor(close, labelColor), "A geographical label should remain visible at close range");
        expect(!hasColor(close, soundingColor) && !hasColor(close, otherSymbolColor),
               "Soundings and unselected symbols should stay hidden at close range");
        expect(hasColor(close, separateBuoyColor), "A nonoverlapping buoy should be visible at close range");
        expect(hasColor(close, firstBuoyColor) != hasColor(close, secondBuoyColor),
               "Overlapping buoy footprints should produce exactly one marker at close range");
    }

    renderer.setRelief({});
    const auto noDem = snapshot(renderer, {{0, 0}, 2, 0, 80});
    expect(hasColor(noDem, reliefAreaColor) && hasColor(noDem, labelColor) &&
           !hasColor(noDem, soundingColor) && !hasColor(noDem, otherSymbolColor),
           "Steep relief decluttering should also apply while the DEM is unavailable");
    renderer.removeChart(chart);
}

double surfaceRow(const chart::Raster& image, int x) {
    const auto background = pixel(image, x, 0);
    int count = 0, total = 0;
    for (int y = 1; y < static_cast<int>(image.height); ++y) {
        if (pixel(image, x, y) != background) {
            ++count;
            total += y;
        }
    }
    expect(count > 0, "A relief elevation test surface was not visible");
    return static_cast<double>(total) / count;
}

void testExaggeration(chart::Renderer& renderer) {
    renderer.setRelief({surface({-160, -80, -100, 80}, 20), surface({-30, -80, 30, 80}, 0),
                        surface({100, -80, 160, 80}, -5)});
    const auto image = snapshot(renderer, {{0, 0}, 2, 0, 80});
    const double seaLevel = surfaceRow(image, width / 2);
    const double landRise = seaLevel - surfaceRow(image, width / 2 - 65);
    const double seabedDrop = surfaceRow(image, width / 2 + 65) - seaLevel;
    // At 2 m/px these shallow offsets measure about 20 px and 30 px
    // before the renderer tapers the displacement toward its screen limit.
    expect(landRise >= 18.5 && landRise <= 21, "Land projection should reflect the twofold elevation scale");
    expect(seabedDrop >= 28.3 && seabedDrop <= 31,
           "Shallow seabed projection should reflect the twelvefold depth scale");
}

void testChartedMaterials(chart::Renderer& renderer) {
    renderer.setRelief({surface({-220, -80, -100, 80}, 0, chart::ReliefMaterial::land),
                        surface({-50, -80, 50, 80}, 0),
                        surface({100, -80, 220, 80}, 2, chart::ReliefMaterial::water)});
    const auto image = snapshot(renderer, {{0, 0}, 2, 0, 80});
    const auto dry = pixel(image, width / 2 - 80, height / 2);
    const auto seaLevel = pixel(image, width / 2, height / 2);
    const auto drying = pixel(image, width / 2 + 80, height / 2);
    expect((dry & 0xffU) > ((dry >> 16) & 0xffU) && dry != seaLevel,
           "Charted dry land at zero elevation should keep the land color");
    expect(drying == seaLevel && drying != pixel(image, 0, 0),
           "A charted drying area above zero should keep the shallow seabed color");
}

void testSteepShoreline(chart::Renderer& renderer) {
    const chart::Bounds bounds{-280, -180, 280, 180};
    const chart::View standardView{{0, 0}, 2, 0, 60};
    const chart::View steepView{{0, 0}, 2, 0, 80};
    for (const bool withDem : {false, true}) {
        if (withDem) renderer.setRelief({surface(bounds, 0)});
        else renderer.setRelief({});
        const auto standard = snapshot(renderer, standardView);
        const auto unmarked = snapshot(renderer, steepView);

        auto mesh = withDem ? surface(bounds, 0) : std::make_shared<chart::ReliefMesh>();
        mesh->bounds = bounds;
        mesh->shorelines = {{-180, 55, 0, 0, 0, 1}, {180, 55, 0, 0, 0, 1}};
        renderer.setRelief({mesh});
        expect(snapshot(renderer, standardView).rgba == standard.rgba,
               "The steep shoreline pass should leave the standard chart unchanged");

        const auto marked = snapshot(renderer, steepView);
        // At 2 m/px with 80-degree tilt, the encoded zero-height shoreline
        // projects near row 195 independently of any relief exaggeration.
        int coastPixels = 0;
        for (int y = 190; y < 201; ++y) {
            for (int x = 240; x < 400; ++x) {
                coastPixels += pixel(marked, x, y) != pixel(unmarked, x, y);
            }
        }
        expect(coastPixels > 30, "The original shoreline should remain visible at water level in steep relief");
    }
}

void testBostonMetadata(const std::filesystem::path& cache) {
    chart::ChartSources sources;
    sources.cacheDirectory = cache;
    sources.noaaCells = {"US5BOSCD"};
    sources.offline = true;
    sources.allowBasicPortrayal = false;
    std::array<std::size_t, 3> tagged{};
    std::size_t vertices = 0;
    chart::streamCharts(sources, [&](chart::Chart cell) {
        for (const auto& tile : cell.tiles) {
            vertices += tile.vertices.size();
            for (const auto& range : tile.reliefRanges) {
                switch (range.kind) {
                case chart::ReliefKind::area: tagged[0] += range.vertexCount; break;
                case chart::ReliefKind::geographicLabel: tagged[1] += range.vertexCount; break;
                case chart::ReliefKind::buoy: tagged[2] += range.vertexCount; break;
                }
            }
        }
    });
    expect(tagged[0] > 0 && tagged[1] > 0 && tagged[2] > 0,
           "The Boston ENC should provide relief areas, geographical labels and buoys");
    expect(tagged[0] + tagged[1] + tagged[2] < vertices,
           "The Boston ENC should omit soundings and other chart content from its relief metadata");
}

} // namespace

int main(int argc, char** argv) {
    try {
        if (argc == 2) testBostonMetadata(argv[1]);
        if (argc > 2) throw std::runtime_error("Usage: relief-render-tests [BOSTON_CACHE]");
        const Video video;
        const std::unique_ptr<SDL_Window, decltype(&SDL_DestroyWindow)> window(
            SDL_CreateWindow("Relief rendering test", SDL_WINDOWPOS_UNDEFINED, SDL_WINDOWPOS_UNDEFINED,
                             width, height, SDL_WINDOW_VULKAN), SDL_DestroyWindow);
        if (!window) throw std::runtime_error(SDL_GetError());
        const auto fixture = testChart();
        chart::Renderer renderer(window.get(), {.samples = 1});
        testDecluttering(renderer, fixture);
        testExaggeration(renderer);
        testChartedMaterials(renderer);
        testSteepShoreline(renderer);
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
