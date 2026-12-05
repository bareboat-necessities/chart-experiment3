#include "cache.hpp"
#include "navigation.hpp"
#include "noaa_catalog.hpp"

#include <array>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <memory>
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
        {{{100.0, 200.0}, bounds, 7, 12.0F, {vertices.begin(), vertices.end()}}},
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

int main() {
    std::string temp = (fs::temp_directory_path() / "chart-tests-XXXXXX").string();
    if (::mkdtemp(temp.data()) == nullptr) {
        return 1;
    }
    int result = 0;
    try {
        testNavigation();
        testCache(fs::path(temp) / "cache.mesh");
        testNoaaArea(fs::path(temp));
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        result = 1;
    }
    fs::remove_all(temp);
    return result;
}
