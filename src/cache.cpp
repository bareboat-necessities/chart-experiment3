#include "cache.hpp"
#include "navigation.hpp"
#include "noaa.hpp"
#include "xxhash64.hpp"

#include <zlib.h>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <array>
#include <bit>
#include <cerrno>
#include <cstdlib>
#include <fstream>
#include <iomanip>
#include <locale>
#include <span>
#include <stdexcept>
#include <system_error>
#include <type_traits>

namespace chart {
namespace {

namespace fs = std::filesystem;

// Advance the little-endian format signature whenever this layout changes.
// Version 4 has the layout of version 3 with an XXH64 trailer instead of CRC-32.
constexpr std::array<char, 8> cacheMagic{'E', 'N', 'C', 'M', 'E', 'S', 'H', '4'};
constexpr std::array<char, 8> crcCacheMagic{'E', 'N', 'C', 'M', 'E', 'S', 'H', '3'};
constexpr std::array<char, 8> previousCacheMagic{'E', 'N', 'C', 'M', 'E', 'S', 'H', '2'};
constexpr std::size_t maxCacheBytes = 512ULL * 1024 * 1024;
constexpr std::size_t maxNameBytes = 1024;
constexpr std::size_t maxTiles = 250'000;
constexpr auto sessionMagic = "NOAA-INTERACTIVE-VIEW-2";
constexpr auto previousSessionMagic = "NOAA-INTERACTIVE-VIEW-1";

static_assert(std::endian::native == std::endian::little);
static_assert(std::numeric_limits<double>::is_iec559 && std::numeric_limits<float>::is_iec559);
static_assert(sizeof(Bounds) == 32 && sizeof(Point) == 16);
static_assert(std::is_trivially_copyable_v<Vertex>);

struct ChartHeader {
    Bounds bounds;
    std::uint32_t compilationScale;
    std::uint32_t usageBand;
    std::uint32_t nameBytes;
    std::uint32_t tileCount;
};
static_assert(sizeof(ChartHeader) == 48);

struct TileHeader {
    Point origin;
    Bounds bounds;
    std::uint64_t vertexCount;
    std::uint32_t order;
    float maxMetersPerPixel;
};
static_assert(sizeof(TileHeader) == 64);

struct ReliefRangeHeader {
    std::uint32_t kind;
    std::uint32_t firstVertex;
    std::uint32_t vertexCount;
};
static_assert(sizeof(ReliefRangeHeader) == 12);

class Reader {
public:
    explicit Reader(const fs::path& path) : descriptor_(::open(path.c_str(), O_RDONLY | O_CLOEXEC)) {
        struct stat info {};
        if (descriptor_ < 0 || ::fstat(descriptor_, &info) != 0 || !S_ISREG(info.st_mode) ||
            info.st_size < static_cast<off_t>(cacheMagic.size() + sizeof(ChartHeader) + sizeof(std::uint32_t)) ||
            info.st_size > static_cast<off_t>(maxCacheBytes)) {
            if (descriptor_ >= 0) ::close(descriptor_);
            throw std::runtime_error("Cannot open ENC render cache or invalid cache size: " + path.string());
        }
        // The whole file is read once, front to back.
        ::posix_fadvise(descriptor_, 0, 0, POSIX_FADV_SEQUENTIAL);
        ::posix_fadvise(descriptor_, 0, 0, POSIX_FADV_WILLNEED);
        remaining_ = static_cast<std::size_t>(info.st_size);
    }
    ~Reader() { ::close(descriptor_); }
    Reader(const Reader&) = delete;
    Reader& operator=(const Reader&) = delete;

    // The signature selects the checksum, which also covers the signature.
    std::array<char, 8> format() {
        std::array<char, 8> magic{};
        readRaw(magic.data(), magic.size());
        xxh64_ = magic == cacheMagic;
        trailer_ = xxh64_ ? sizeof(std::uint64_t) : sizeof(std::uint32_t);
        checksum(magic.data(), magic.size());
        return magic;
    }

    void read(void* data, std::size_t size) {
        readRaw(data, size);
        checksum(data, size);
    }

    template<typename T>
    T read() {
        static_assert(std::is_trivially_copyable_v<T>);
        T value{};
        read(&value, sizeof(value));
        return value;
    }

    [[nodiscard]] std::size_t payloadRemaining() const {
        return remaining_ >= trailer_ ? remaining_ - trailer_ : 0;
    }

    void finish() {
        bool matches{};
        if (xxh64_) {
            std::uint64_t expected{};
            readRaw(&expected, sizeof(expected));
            matches = expected == xxh64.value();
        } else {
            std::uint32_t expected{};
            readRaw(&expected, sizeof(expected));
            matches = expected == crc_;
        }
        if (remaining_ != 0 || !matches) {
            throw std::runtime_error("ENC render cache checksum or length mismatch");
        }
    }

    // Vertices are checked when written; version 4 files are trusted after their checksum.
    [[nodiscard]] bool validatedOnWrite() const { return xxh64_; }

private:
    void checksum(const void* data, std::size_t size) {
        if (xxh64_) {
            xxh64.add(data, size);
        } else {
            crc_ = crc32_z(crc_, static_cast<const Bytef*>(data), size);
        }
    }

    void readRaw(void* data, std::size_t size) {
        if (size > remaining_) throw std::runtime_error("Truncated ENC render cache");
        auto* target = static_cast<char*>(data);
        for (std::size_t done = 0; done < size;) {
            const auto count = ::read(descriptor_, target + done, size - done);
            if (count < 0 && errno == EINTR) continue;
            if (count <= 0) throw std::runtime_error("Truncated ENC render cache");
            done += static_cast<std::size_t>(count);
        }
        remaining_ -= size;
    }

    int descriptor_;
    std::size_t remaining_{};
    std::size_t trailer_{sizeof(std::uint64_t)};
    bool xxh64_{true};
    Xxh64 xxh64;
    uLong crc_{crc32(0, Z_NULL, 0)};
};

class Publication {
public:
    explicit Publication(const fs::path& destination) : destination_(destination) {
        auto parent = destination.parent_path();
        if (parent.empty()) {
            parent = ".";
        }
        fs::create_directories(parent);
        auto pattern = (parent / ".chart-cache-XXXXXX").string();
        if (mkdtemp(pattern.data()) == nullptr) {
            throw std::system_error(errno, std::generic_category(), "Create chart cache staging directory");
        }
        staging_ = pattern;
    }

    Publication(const Publication&) = delete;
    Publication& operator=(const Publication&) = delete;

    ~Publication() {
        std::error_code error;
        fs::remove_all(staging_, error);
    }

    [[nodiscard]] fs::path file() const { return staging_ / "data"; }

    void publish() const { fs::rename(file(), destination_); }

private:
    fs::path destination_;
    fs::path staging_;
};

class Writer {
public:
    explicit Writer(const fs::path& path) : output_(path, std::ios::binary) {
        output_.exceptions(std::ios::badbit | std::ios::failbit);
    }

    void write(const void* data, std::size_t size) {
        if (size > maxCacheBytes - sizeof(std::uint64_t) - bytesWritten_) {
            throw std::runtime_error("ENC render cache exceeds 512 MiB per cell");
        }
        output_.write(static_cast<const char*>(data), static_cast<std::streamsize>(size));
        bytesWritten_ += size;
        checksum_.add(data, size);
    }

    template<typename T>
    void write(const T& value) {
        static_assert(std::is_trivially_copyable_v<T>);
        write(&value, sizeof(value));
    }

    void finish() {
        const auto checksum = checksum_.value();
        output_.write(reinterpret_cast<const char*>(&checksum), sizeof(checksum));
        output_.close();
    }

private:
    std::ofstream output_;
    std::size_t bytesWritten_{};
    Xxh64 checksum_;
};

bool validHeader(const ChartHeader& header) {
    return header.bounds.valid() && header.usageBand <= 6 && header.nameBytes > 0 &&
           header.nameBytes <= maxNameBytes && header.tileCount > 0 && header.tileCount <= maxTiles;
}

bool validTile(const TileHeader& tile) {
    return tile.bounds.valid() && std::isfinite(tile.origin.x) && std::isfinite(tile.origin.y) &&
           std::isfinite(tile.maxMetersPerPixel) && tile.maxMetersPerPixel >= 0 &&
           tile.vertexCount > 0 && tile.vertexCount % 3 == 0;
}

bool validVertices(std::span<const Vertex> vertices) {
    const auto validVertex = [](const Vertex& vertex) {
        if (!std::isfinite(vertex.x) || !std::isfinite(vertex.y) || !std::isfinite(vertex.offsetX) ||
            !std::isfinite(vertex.offsetY) || !std::isfinite(vertex.offsetScale)) {
            return false;
        }
        return (vertex.u == -1 && vertex.v == 0) ||
               (vertex.u >= 0 && vertex.u <= 1 && vertex.v >= 0 && vertex.v <= 1);
    };
    for (std::size_t index = 0; index < vertices.size(); index += 3) {
        const auto triangle = vertices.subspan(index, 3);
        const bool textured = triangle.front().u >= 0;
        if (!std::ranges::all_of(triangle, [&](const Vertex& vertex) {
                return (vertex.u >= 0) == textured && validVertex(vertex);
            })) {
            return false;
        }
    }
    return true;
}

bool validReliefKind(std::uint32_t kind) {
    return kind == static_cast<std::uint32_t>(ReliefKind::area) ||
           kind == static_cast<std::uint32_t>(ReliefKind::geographicLabel) ||
           kind == static_cast<std::uint32_t>(ReliefKind::buoy);
}

bool validReliefRanges(const Tile& tile) {
    std::size_t end = 0;
    for (const auto& range : tile.reliefRanges) {
        if (!validReliefKind(static_cast<std::uint32_t>(range.kind))) return false;
        if (range.firstVertex < end || range.firstVertex % 3 || range.firstVertex > tile.vertices.size() ||
            range.vertexCount == 0 || range.vertexCount % 3 ||
            range.vertexCount > tile.vertices.size() - range.firstVertex) return false;
        end = static_cast<std::size_t>(range.firstVertex) + range.vertexCount;
        if (range.kind != ReliefKind::area) {
            const auto vertices = std::span(tile.vertices).subspan(range.firstVertex, range.vertexCount);
            const auto& anchor = vertices.front();
            if (!std::ranges::all_of(vertices, [&](const Vertex& vertex) {
                    return vertex.x == anchor.x && vertex.y == anchor.y;
                })) return false;
        }
    }
    return true;
}

void readReliefRanges(Reader& reader, Tile& tile) {
    const auto count = reader.read<std::uint32_t>();
    if (count > tile.vertices.size() / 3 || count > reader.payloadRemaining() / sizeof(ReliefRangeHeader)) {
        throw std::runtime_error("Invalid ENC relief range count");
    }
    tile.reliefRanges.reserve(count);
    for (std::uint32_t i = 0; i < count; ++i) {
        const auto range = reader.read<ReliefRangeHeader>();
        if (!validReliefKind(range.kind)) {
            throw std::runtime_error("Invalid ENC relief feature kind");
        }
        tile.reliefRanges.push_back({static_cast<ReliefKind>(range.kind), range.firstVertex, range.vertexCount});
    }
    if (!validReliefRanges(tile)) throw std::runtime_error("Invalid ENC relief vertex ranges");
}

void recoverLegacyAreas(Tile& tile) {
    // Source-less legacy caches have no feature identity. Their solid map
    // triangles can still supply the background of the relief view.
    for (std::uint32_t i = 0; i < tile.vertices.size(); i += 3) {
        const auto triangle = std::span(tile.vertices).subspan(i, 3);
        if (!std::ranges::all_of(triangle, [](const Vertex& vertex) {
                return vertex.u < 0 && vertex.offsetX == 0 && vertex.offsetY == 0;
            })) continue;
        auto& ranges = tile.reliefRanges;
        if (!ranges.empty() && ranges.back().firstVertex + ranges.back().vertexCount == i) {
            ranges.back().vertexCount += 3;
        } else {
            ranges.push_back({ReliefKind::area, i, 3});
        }
    }
}

bool validView(const View& view) {
    return std::isfinite(view.metersPerPixel) && view.metersPerPixel > 0.0 && view.metersPerPixel <= worldWidth &&
           std::abs(view.center.x) <= worldWidth * 0.5 && std::abs(view.center.y) <= worldWidth * 0.5 &&
           std::abs(view.rotation) <= 180.0 && view.tilt >= 0.0 && view.tilt <= maximumViewTilt;
}

} // namespace

Chart readCache(const fs::path& path) {
    Reader reader(path);
    const auto format = reader.format();
    if (format != cacheMagic && format != crcCacheMagic && format != previousCacheMagic) {
        throw std::runtime_error("Unsupported ENC render cache version");
    }
    const auto header = reader.read<ChartHeader>();
    if (!validHeader(header) || header.nameBytes > reader.payloadRemaining() ||
        header.tileCount > (reader.payloadRemaining() - header.nameBytes) / (sizeof(TileHeader) + 3 * sizeof(Vertex))) {
        throw std::runtime_error("Invalid ENC render cache header");
    }
    Chart result;
    result.bounds = header.bounds;
    result.compilationScale = header.compilationScale;
    result.usageBand = header.usageBand;
    result.name.resize(header.nameBytes);
    reader.read(result.name.data(), result.name.size());
    result.tiles.reserve(header.tileCount);
    for (std::uint32_t index = 0; index < header.tileCount; ++index) {
        const auto tile = reader.read<TileHeader>();
        if (!validTile(tile) || tile.vertexCount > reader.payloadRemaining() / sizeof(Vertex)) {
            throw std::runtime_error("Invalid ENC render cache tile");
        }
        auto& geometry = result.tiles.emplace_back();
        geometry.origin = tile.origin;
        geometry.bounds = tile.bounds;
        geometry.order = tile.order;
        geometry.maxMetersPerPixel = tile.maxMetersPerPixel;
        geometry.vertices.resize(static_cast<std::size_t>(tile.vertexCount));
        reader.read(geometry.vertices.data(), geometry.vertices.size() * sizeof(Vertex));
        if (!reader.validatedOnWrite() && !validVertices(geometry.vertices)) {
            throw std::runtime_error("Invalid ENC render cache vertices");
        }
        if (format != previousCacheMagic) {
            readReliefRanges(reader, geometry);
        } else {
            recoverLegacyAreas(geometry);
        }
    }
    reader.finish();
    return result;
}

void writeCache(const fs::path& path, const Chart& chart) {
    if (chart.name.size() > maxNameBytes || chart.tiles.size() > maxTiles) {
        throw std::runtime_error("ENC render cache metadata exceeds size limits");
    }
    const ChartHeader header{chart.bounds, chart.compilationScale, chart.usageBand,
                             static_cast<std::uint32_t>(chart.name.size()),
                             static_cast<std::uint32_t>(chart.tiles.size())};
    if (!validHeader(header)) {
        throw std::runtime_error("Cannot cache invalid or empty ENC geometry");
    }
    Publication publication(path);
    Writer writer(publication.file());
    writer.write(cacheMagic);
    writer.write(header);
    writer.write(chart.name.data(), chart.name.size());
    for (const auto& geometry : chart.tiles) {
        const TileHeader tile{geometry.origin, geometry.bounds, geometry.vertices.size(),
                              geometry.order, geometry.maxMetersPerPixel};
        if (!validTile(tile) || tile.vertexCount > maxCacheBytes / sizeof(Vertex) ||
            !validVertices(geometry.vertices) || !validReliefRanges(geometry)) {
            throw std::runtime_error("Cannot cache invalid ENC tile");
        }
        writer.write(tile);
        writer.write(geometry.vertices.data(), geometry.vertices.size() * sizeof(Vertex));
        writer.write(static_cast<std::uint32_t>(geometry.reliefRanges.size()));
        for (const auto& range : geometry.reliefRanges) {
            writer.write(ReliefRangeHeader{static_cast<std::uint32_t>(range.kind), range.firstVertex, range.vertexCount});
        }
    }
    writer.finish();
    publication.publish();
}

std::optional<NoaaSession> readNoaaSession(const fs::path& cacheDirectory) {
    const auto path = cacheDirectory / "last-noaa-view";
    std::error_code error;
    if (!fs::is_regular_file(fs::symlink_status(path, error)) ||
        fs::file_size(path, error) > 1024 || error) {
        return std::nullopt;
    }
    std::ifstream input(path);
    input.imbue(std::locale::classic());
    NoaaSession session;
    auto& view = session.view;
    std::string format;
    std::size_t count{};
    if (!(input >> format >> view.center.x >> view.center.y >> view.metersPerPixel)) {
        return std::nullopt;
    }
    if (format == sessionMagic) {
        if (!(input >> view.rotation >> view.tilt)) return std::nullopt;
    } else if (format != previousSessionMagic) {
        return std::nullopt;
    }
    if (!(input >> count) || !validView(view) || count == 0 || count > maxNoaaSessionCells) {
        return std::nullopt;
    }
    for (std::size_t i = 0; i < count; ++i) {
        std::string cell;
        if (!(input >> cell)) return std::nullopt;
        try {
            session.cells.push_back(normalizeNoaaCell(cell));
        } catch (const std::runtime_error&) {
            return std::nullopt;
        }
    }
    if (input >> format || input.bad()) return std::nullopt;
    return session;
}

void writeNoaaSession(const fs::path& cacheDirectory, const NoaaSession& session) {
    if (!validView(session.view) || session.cells.empty() || session.cells.size() > maxNoaaSessionCells) {
        throw std::runtime_error("Invalid NOAA session view or cell count");
    }
    Publication publication(cacheDirectory / "last-noaa-view");
    std::ofstream output(publication.file());
    output.imbue(std::locale::classic());
    output.exceptions(std::ios::badbit | std::ios::failbit);
    const auto& view = session.view;
    output << sessionMagic << '\n' << std::setprecision(std::numeric_limits<double>::max_digits10)
           << view.center.x << ' ' << view.center.y << ' ' << view.metersPerPixel << ' '
           << view.rotation << ' ' << view.tilt << ' ' << session.cells.size() << '\n';
    for (const auto& cell : session.cells) output << normalizeNoaaCell(cell) << '\n';
    output.close();
    publication.publish();
}

} // namespace chart
