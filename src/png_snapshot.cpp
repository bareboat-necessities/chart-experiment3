#include "png_snapshot.hpp"

#include "raster.hpp"

#include <png.h>

#include <cerrno>
#include <cstdlib>
#include <limits>
#include <stdexcept>
#include <system_error>

namespace chart {
namespace {

class SnapshotPublication {
public:
    explicit SnapshotPublication(const std::filesystem::path& destination) : destination_(destination) {
        auto parent = destination.parent_path();
        if (parent.empty()) {
            parent = ".";
        }
        std::filesystem::create_directories(parent);
        auto pattern = (parent / ".enc-snapshot-XXXXXX").string();
        if (mkdtemp(pattern.data()) == nullptr) {
            throw std::system_error(errno, std::generic_category(), "Create PNG snapshot staging directory");
        }
        stage_ = pattern;
    }

    SnapshotPublication(const SnapshotPublication&) = delete;
    SnapshotPublication& operator=(const SnapshotPublication&) = delete;

    ~SnapshotPublication() {
        std::error_code error;
        std::filesystem::remove_all(stage_, error);
    }

    [[nodiscard]] std::filesystem::path file() const { return stage_ / "snapshot.png"; }
    void publish() const { std::filesystem::rename(file(), destination_); }

private:
    std::filesystem::path destination_;
    std::filesystem::path stage_;
};

} // namespace

void writePngSnapshot(const std::filesystem::path& destination, const Raster& raster) {
    if (raster.width == 0 || raster.height == 0 ||
        raster.width > PNG_UINT_31_MAX / 4 || raster.height > PNG_UINT_31_MAX ||
        raster.width > std::numeric_limits<std::size_t>::max() / raster.height / 4 ||
        raster.rgba.size() != static_cast<std::size_t>(raster.width) * raster.height * 4) {
        throw std::invalid_argument("Invalid RGBA size for the chart snapshot");
    }

    const SnapshotPublication output(destination);
    png_image image{};
    image.version = PNG_IMAGE_VERSION;
    image.width = raster.width;
    image.height = raster.height;
    image.format = PNG_FORMAT_RGBA;
    const auto file = output.file();
    const bool written = png_image_write_to_file(&image, file.c_str(), 0, raster.rgba.data(), 0, nullptr);
    png_image_free(&image);
    if (!written) {
        throw std::runtime_error("Cannot write chart snapshot " + destination.string() + ": " + image.message);
    }
    output.publish();
}

} // namespace chart
