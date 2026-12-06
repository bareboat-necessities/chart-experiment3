#include "noaa_raster.hpp"

#include "noaa.hpp"

#include <openssl/sha.h>
#include <png.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cmath>
#include <charconv>
#include <cstdlib>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>

namespace chart {
namespace {

namespace fs = std::filesystem;

bool supportedViewport(Bounds bounds, std::uint32_t width, std::uint32_t height) {
    constexpr double limit = worldWidth / 2.0;
    return width != 0 && height != 0 && width <= maxNoaaRasterEdge && height <= maxNoaaRasterEdge &&
           static_cast<std::uint64_t>(width) * height <= maxNoaaRasterPixels &&
           bounds.valid() && bounds.west < bounds.east && bounds.south < bounds.north &&
           bounds.west >= -limit && bounds.east <= limit && bounds.south >= -limit && bounds.north <= limit;
}

std::string coordinate(double value) {
    // Fixed notation preserves the full precision without an exponent '+' in the URL.
    std::array<char, 512> text{};
    const auto [last, error] = std::to_chars(text.data(), text.data() + text.size(),
                                             value == 0.0 ? 0.0 : value, std::chars_format::fixed);
    if (error != std::errc{}) {
        throw std::runtime_error("Cannot format the NOAA chart extent");
    }
    return {text.data(), last};
}

std::string mapQuery(Bounds bounds, std::uint32_t width, std::uint32_t height) {
    return "SERVICE=WMS&VERSION=1.3.0&REQUEST=GetMap&LAYERS=0,1,2,3,4,5,6,7&STYLES="
           "&CRS=EPSG%3A3857&FORMAT=image%2Fpng&BBOX=" +
           coordinate(bounds.west) + "," + coordinate(bounds.south) + "," +
           coordinate(bounds.east) + "," + coordinate(bounds.north) +
           "&WIDTH=" + std::to_string(width) + "&HEIGHT=" + std::to_string(height);
}

std::string key(std::string_view query) {
    std::array<unsigned char, SHA256_DIGEST_LENGTH> digest{};
    if (SHA256(reinterpret_cast<const unsigned char*>(query.data()), query.size(), digest.data()) == nullptr) {
        throw std::runtime_error("Cannot compute the NOAA raster cache key");
    }
    constexpr std::string_view digits = "0123456789abcdef";
    std::string id;
    id.reserve(digest.size() * 2);
    for (const auto byte : digest) {
        id.push_back(digits[byte >> 4]);
        id.push_back(digits[byte & 15]);
    }
    return id;
}

class RasterPublication {
public:
    explicit RasterPublication(const fs::path& destination) : destination_(destination) {
        fs::create_directories(destination_.parent_path());
        auto stage = (destination_.parent_path() / ".noaa-raster-XXXXXX").string();
        if (::mkdtemp(stage.data()) == nullptr) {
            throw std::system_error(errno, std::generic_category(), "Create NOAA raster staging directory");
        }
        directory_ = std::move(stage);
    }

    RasterPublication(const RasterPublication&) = delete;
    RasterPublication& operator=(const RasterPublication&) = delete;

    ~RasterPublication() {
        std::error_code error;
        fs::remove_all(directory_, error);
    }

    [[nodiscard]] fs::path stagingFile() const { return directory_ / "chart.png"; }
    void publish() const { fs::rename(stagingFile(), destination_); }

private:
    fs::path destination_;
    fs::path directory_;
};

struct PngImage {
    png_image image{};

    PngImage() { image.version = PNG_IMAGE_VERSION; }
    ~PngImage() { png_image_free(&image); }
    PngImage(const PngImage&) = delete;
    PngImage& operator=(const PngImage&) = delete;
};

Raster decodePng(const fs::path& path, Bounds bounds, std::uint32_t width, std::uint32_t height) {
    if (fs::file_size(path) > maxNoaaDisplayImageBytes) {
        throw std::runtime_error("NOAA chart image exceeds the PNG size limit");
    }
    PngImage png;
    if (!png_image_begin_read_from_file(&png.image, path.c_str())) {
        throw std::runtime_error("Cannot open NOAA chart PNG: " + std::string(png.image.message));
    }
    if (png.image.width != width || png.image.height != height) {
        throw std::runtime_error("NOAA chart PNG dimensions do not match the viewport");
    }
    png.image.format = PNG_FORMAT_RGBA;
    Raster raster{bounds, width, height, {}};
    raster.rgba.resize(PNG_IMAGE_SIZE(png.image));
    if (!png_image_finish_read(&png.image, nullptr, raster.rgba.data(), 0, nullptr)) {
        throw std::runtime_error("Cannot decode NOAA chart PNG: " + std::string(png.image.message));
    }
    return raster;
}

} // namespace

NoaaRasterExtent padNoaaRaster(Bounds visible, std::uint32_t width, std::uint32_t height) {
    const NoaaRasterExtent exact{visible, width, height};
    if (!supportedViewport(visible, width, height)) {
        return exact;
    }
    constexpr double limit = worldWidth / 2.0;
    constexpr double grid = 128.0; // Pixels.
    const double unitX = (visible.east - visible.west) / width;
    const double unitY = (visible.north - visible.south) / height;
    // A quarter of the view on each side is about 2.25 times the pixels; the
    // server renders that in about 1.3 times the time of the view alone.
    for (const double fraction : {0.25, 0.125, 0.0}) {
        const double padX = std::ceil(width * fraction) * unitX;
        const double padY = std::ceil(height * fraction) * unitY;
        const double stepX = grid * unitX;
        const double stepY = grid * unitY;
        const double west = std::max(-limit, std::floor((visible.west - padX) / stepX) * stepX);
        const double south = std::max(-limit, std::floor((visible.south - padY) / stepY) * stepY);
        const auto columns = static_cast<std::uint32_t>(
            std::floor((std::min(limit, std::ceil((visible.east + padX) / stepX) * stepX) - west) / unitX + 0.5));
        const auto rows = static_cast<std::uint32_t>(
            std::floor((std::min(limit, std::ceil((visible.north + padY) / stepY) * stepY) - south) / unitY + 0.5));
        const NoaaRasterExtent padded{{west, south, std::min(limit, west + columns * unitX),
                                       std::min(limit, south + rows * unitY)},
                                      columns, rows};
        if (supportedViewport(padded.bounds, columns, rows) &&
            noaaRasterCovers(padded, visible, width, height)) {
            return padded;
        }
    }
    return exact;
}

bool noaaRasterCovers(const NoaaRasterExtent& image, Bounds visible, std::uint32_t width,
                      std::uint32_t height) {
    if (image.width == 0 || image.height == 0 || width == 0 || height == 0) {
        return false;
    }
    const auto same = [](double a, double b) { return std::abs(a - b) <= 1e-9 * std::max(a, b); };
    const double unitX = (visible.east - visible.west) / width;
    const double unitY = (visible.north - visible.south) / height;
    // Allow rounding in the padded edges, a small fraction of one pixel.
    const double slackX = 1e-3 * unitX;
    const double slackY = 1e-3 * unitY;
    return same((image.bounds.east - image.bounds.west) / image.width, unitX) &&
           same((image.bounds.north - image.bounds.south) / image.height, unitY) &&
           image.bounds.west <= visible.west + slackX && image.bounds.east >= visible.east - slackX &&
           image.bounds.south <= visible.south + slackY && image.bounds.north >= visible.north - slackY;
}

std::optional<Raster> loadNoaaRaster(Bounds bounds, std::uint32_t width, std::uint32_t height,
                                    const fs::path& cacheDirectory, bool offline, bool refresh,
                                    std::stop_token stop) {
    if (stop.stop_requested() || !supportedViewport(bounds, width, height)) {
        return std::nullopt;
    }

    const auto query = mapQuery(bounds, width, height);
    const auto image = cacheDirectory / "noaa-raster-v1" / (key(query) + ".png");
    if ((!refresh || offline) && fs::is_regular_file(fs::symlink_status(image))) {
        try {
            auto raster = decodePng(image, bounds, width, height);
            if (!stop.stop_requested()) {
                return raster;
            }
        } catch (const std::runtime_error&) {
            // A damaged cache entry is a miss; an online request can replace it.
        }
    }
    if (offline || stop.stop_requested()) {
        return std::nullopt;
    }

    const RasterPublication publication(image);
    try {
        const auto stage = publication.stagingFile();
        downloadNoaaDisplayImage(query, stage, stop);
        auto raster = decodePng(stage, bounds, width, height);
        if (!stop.stop_requested()) {
            publication.publish();
            return raster;
        }
    } catch (const std::runtime_error&) {
        if (!stop.stop_requested()) {
            throw;
        }
    }
    return std::nullopt;
}

} // namespace chart
