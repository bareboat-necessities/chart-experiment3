#include "cache.hpp"
#include "navigation.hpp"

#include <array>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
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
    const auto bounds = chart::combinedBounds({east, west});
    expect(close(bounds.east - bounds.west, 200.0), "Initial extent crossed the long way around the world");
    navigation.fit(bounds, {500, 200});
    expect(close(std::abs(navigation.view().center.x), chart::worldWidth * 0.5), "Wrong dateline center");
}

void testCache(const fs::path& path) {
    const std::array<chart::Vertex, 3> vertices{{
        {0, 0, 0, 0, chart::color(70, 20, 200)},
        {4, 0, 2, 0, chart::color(70, 20, 201)},
        {0, 4, 0, 2, chart::color(70, 20, 202)}
    }};
    const chart::Bounds bounds{100.0, 200.0, 104.0, 204.0};
    const chart::Chart source{
        "US5CACHE", bounds, 25000, 5,
        {{{100.0, 200.0}, bounds, 7, 12.0F, {vertices.begin(), vertices.end()}}}
    };
    chart::writeCache(path, source);
    const auto restored = chart::readCache(path);
    expect(restored.name == source.name && restored.compilationScale == source.compilationScale &&
        restored.usageBand == source.usageBand && restored.bounds.north == source.bounds.north,
        "Cached chart metadata changed");
    expect(restored.tiles.size() == 1 && restored.tiles.front().vertices.size() == vertices.size() &&
        restored.tiles.front().vertices[2].offsetY == vertices[2].offsetY &&
        restored.tiles.front().vertices[2].rgba == vertices[2].rgba, "Cached chart vertices changed");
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
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        result = 1;
    }
    fs::remove_all(temp);
    return result;
}
