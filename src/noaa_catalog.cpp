#include "noaa_catalog.hpp"
#include "navigation.hpp"

#include "chart.hpp"
#include "noaa.hpp"

#include <libxml/xmlreader.h>

#include <array>
#include <cerrno>
#include <charconv>
#include <cstdlib>
#include <fstream>
#include <iomanip>
#include <limits>
#include <locale>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <system_error>
#include <tuple>

namespace chart {
namespace {

namespace fs = std::filesystem;

constexpr auto catalogFormat = "NOAA-ENC-COVERAGE-1";
constexpr std::size_t maxRecords = 100'000;
constexpr std::uintmax_t maxIndexBytes = 16U << 20;
constexpr std::size_t maxViewportCells = 32;
constexpr double radians = 0.017453292519943295;
constexpr double meanEarthRadius = 6'371'008.8;
constexpr double metresPerNauticalMile = 1'852.0;

struct Record {
    std::string cell;
    Bounds coverage;
};

class TemporaryCatalog {
public:
    explicit TemporaryCatalog(const fs::path& parent) {
        fs::create_directories(parent);
        auto pattern = (parent / ".catalog-XXXXXX").string();
        if (::mkdtemp(pattern.data()) == nullptr) {
            throw std::system_error(errno, std::generic_category(), "Create NOAA catalog staging directory");
        }
        directory = std::move(pattern);
    }

    ~TemporaryCatalog() {
        std::error_code ignored;
        fs::remove_all(directory, ignored);
    }

    TemporaryCatalog(const TemporaryCatalog&) = delete;
    TemporaryCatalog& operator=(const TemporaryCatalog&) = delete;

    fs::path directory;
};

void checkStop(std::stop_token stop) {
    if (stop.stop_requested()) {
        throw std::runtime_error("NOAA catalog selection canceled");
    }
}

std::string_view trim(std::string_view text) {
    constexpr std::string_view whiteSpace = " \t\r\n";
    const auto first = text.find_first_not_of(whiteSpace);
    if (first == std::string_view::npos) {
        return {};
    }
    return text.substr(first, text.find_last_not_of(whiteSpace) - first + 1);
}

std::optional<double> readNumber(std::string_view& source) {
    source = trim(source);
    if (source.starts_with('+')) {
        source.remove_prefix(1);
    }
    if (source.empty()) {
        return std::nullopt;
    }
    double value{};
    const auto parsed = std::from_chars(source.data(), source.data() + source.size(), value);
    if (parsed.ec != std::errc{} || !std::isfinite(value)) {
        return std::nullopt;
    }
    source.remove_prefix(static_cast<std::size_t>(parsed.ptr - source.data()));
    return value;
}

bool validArea(const NoaaArea& area) {
    return std::isfinite(area.west) && std::isfinite(area.east) &&
           area.west >= -180.0 && area.west <= 180.0 && area.east >= -180.0 && area.east <= 180.0 &&
           area.south >= -90.0 && area.north <= 90.0 && area.south < area.north &&
           area.west != area.east && !(area.west == 180.0 && area.east == -180.0);
}

bool validCoverage(Bounds bounds) {
    return bounds.valid() && bounds.west < bounds.east && bounds.east - bounds.west <= 360.0 &&
           bounds.west >= -360.0 && bounds.east <= 360.0 &&
           bounds.south >= -90.0 && bounds.north <= 90.0 && bounds.south < bounds.north;
}

Bounds normalizeCoverage(Bounds bounds) {
    const double center = bounds.center().x;
    const double shift = std::remainder(center, 360.0) - center;
    bounds.west += shift;
    bounds.east += shift;
    return bounds;
}

std::vector<Record> readIndex(const fs::path& path, std::stop_token stop) {
    if (fs::file_size(path) > maxIndexBytes) {
        throw std::runtime_error("Cached NOAA ENC catalog exceeds the size limit");
    }
    std::ifstream input(path);
    input.imbue(std::locale::classic());
    std::string format;
    std::size_t count{};
    if (!(input >> format >> count) || format != catalogFormat || count == 0 || count > maxRecords) {
        throw std::runtime_error("Cannot read the cached NOAA ENC catalog");
    }
    std::vector<Record> records;
    records.reserve(count);
    for (std::size_t index = 0; index < count; ++index) {
        checkStop(stop);
        Record record;
        auto& bounds = record.coverage;
        if (!(input >> record.cell >> bounds.west >> bounds.south >> bounds.east >> bounds.north) ||
            !validCoverage(bounds) || normalizeNoaaCell(record.cell) != record.cell) {
            throw std::runtime_error("Invalid coverage in the cached NOAA ENC catalog");
        }
        records.push_back(std::move(record));
    }
    if (input >> format || input.bad()) {
        throw std::runtime_error("Invalid data after coverage in the cached NOAA ENC catalog");
    }
    return records;
}

void writeIndex(const fs::path& path, const std::vector<Record>& records, std::stop_token stop) {
    std::ofstream output(path);
    output.imbue(std::locale::classic());
    output.exceptions(std::ios::badbit | std::ios::failbit);
    output << catalogFormat << ' ' << records.size() << '\n' << std::setprecision(
        std::numeric_limits<double>::max_digits10);
    for (const auto& record : records) {
        checkStop(stop);
        const auto& bounds = record.coverage;
        output << record.cell << ' ' << bounds.west << ' ' << bounds.south << ' '
               << bounds.east << ' ' << bounds.north << '\n';
    }
    output.close();
}

struct XmlTextDeleter {
    void operator()(xmlChar* value) const { xmlFree(value); }
};

using XmlText = std::unique_ptr<xmlChar, XmlTextDeleter>;

std::string_view xmlName(xmlTextReaderPtr reader) {
    const auto* name = xmlTextReaderConstLocalName(reader);
    return name ? std::string_view(reinterpret_cast<const char*>(name)) : std::string_view{};
}

std::string_view xmlValue(const XmlText& text) {
    return text ? trim(reinterpret_cast<const char*>(text.get())) : std::string_view{};
}

class CatalogReader {
public:
    std::vector<Record> read(const fs::path& input, std::stop_token stop) {
        const std::unique_ptr<xmlTextReader, decltype(&xmlFreeTextReader)> reader(
            xmlReaderForFile(input.c_str(), nullptr,
                             XML_PARSE_NONET | XML_PARSE_COMPACT | XML_PARSE_NOERROR | XML_PARSE_NOWARNING),
            xmlFreeTextReader);
        if (!reader) {
            throw std::runtime_error("Cannot open the downloaded NOAA ENC product catalog");
        }
        int status{};
        while ((status = xmlTextReaderRead(reader.get())) == 1) {
            checkStop(stop);
            const int type = xmlTextReaderNodeType(reader.get());
            if (type == XML_READER_TYPE_ELEMENT) {
                start(reader.get());
            } else if (type == XML_READER_TYPE_END_ELEMENT) {
                end(xmlTextReaderDepth(reader.get()));
            } else if (type == XML_READER_TYPE_DOCUMENT_TYPE) {
                throw std::runtime_error("Unexpected document type in the NOAA ENC product catalog");
            }
        }
        if (status < 0 || records_.empty()) {
            throw std::runtime_error("No valid chart coverage in the downloaded NOAA ENC product catalog");
        }
        return std::move(records_);
    }

private:
    void start(xmlTextReaderPtr reader) {
        const int depth = xmlTextReaderDepth(reader);
        const auto name = xmlName(reader);
        if (name == "MD_DataIdentification" && !xmlTextReaderIsEmptyElement(reader)) {
            identification_ = depth;
        } else if (identification_ >= 0 && depth == identification_ + 3 && name == "title" &&
                   cell_.empty()) {
            const XmlText value(xmlTextReaderReadString(reader));
            const auto id = xmlValue(value);
            if (id.starts_with("US") && id.size() == 8 && id[2] >= '1' && id[2] <= '6' &&
                id.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789") == std::string_view::npos) {
                cell_ = id;
            }
        } else if (!cell_.empty()) {
            readCoverage(reader, name, depth);
        }
    }

    void readCoverage(xmlTextReaderPtr reader, std::string_view name, int depth) {
        if (name == "exterior" && !xmlTextReaderIsEmptyElement(reader)) {
            exterior_ = depth;
            bounds_ = {};
            previousLongitude_.reset();
        } else if (exterior_ >= 0 && (name == "pos" || name == "posList")) {
            const XmlText value(xmlTextReaderReadString(reader));
            auto coordinates = xmlValue(value);
            addCoordinates(coordinates);
        }
    }

    void addCoordinates(std::string_view coordinates) {
        // NOAA emits ISO 19115 geographic GML positions in latitude, longitude order.
        while (!coordinates.empty()) {
            const auto latitude = readNumber(coordinates);
            const auto longitude = readNumber(coordinates);
            if (!latitude || !longitude || std::abs(*latitude) > 90.0 || std::abs(*longitude) > 360.0) {
                throw std::runtime_error("Invalid geographic coordinates in the NOAA ENC product catalog");
            }
            const double continuous = previousLongitude_
                ? *previousLongitude_ + std::remainder(*longitude - *previousLongitude_, 360.0)
                : *longitude;
            previousLongitude_ = continuous;
            bounds_.include({continuous, *latitude});
            coordinates = trim(coordinates);
        }
    }

    void end(int depth) {
        if (depth == exterior_) {
            if (bounds_.valid()) {
                const auto coverage = normalizeCoverage(bounds_);
                if (validCoverage(coverage)) {
                    if (records_.size() == maxRecords) {
                        throw std::runtime_error("NOAA ENC product catalog exceeds the coverage record limit");
                    }
                    records_.push_back({cell_, coverage});
                }
            }
            exterior_ = -1;
        } else if (depth == identification_) {
            identification_ = -1;
            cell_.clear();
        }
    }

    int identification_{-1};
    int exterior_{-1};
    Bounds bounds_;
    std::optional<double> previousLongitude_;
    std::string cell_;
    std::vector<Record> records_;
};

std::vector<Record> loadCatalog(const fs::path& directory, bool refresh, bool offline, std::stop_token stop) {
    const auto index = directory / "catalog-v1.txt";
    if ((!refresh || offline) && fs::is_regular_file(index)) {
        try {
            return readIndex(index, stop);
        } catch (const std::exception&) {
            if (offline || stop.stop_requested()) {
                throw;
            }
        }
    }

    if (offline) {
        throw std::runtime_error("NOAA area selection needs a cached catalog in offline mode");
    }

    const TemporaryCatalog staged(directory);
    const auto xml = staged.directory / "catalog.xml";
    // Refresh the index only if NOAA changed the catalog since it was built.
    if (fs::is_regular_file(index) && !downloadNoaaCatalogXml(xml, stop, index)) {
        try {
            return readIndex(index, stop);
        } catch (const std::exception&) {
            if (stop.stop_requested()) throw;
        }
    }
    if (!fs::is_regular_file(xml)) downloadNoaaCatalogXml(xml, stop);
    auto records = CatalogReader{}.read(xml, stop);
    const auto prepared = staged.directory / "catalog.txt";
    writeIndex(prepared, records, stop);
    fs::rename(prepared, index);
    std::error_code error;
    fs::rename(fs::path(xml.string() + ".validator"), fs::path(index.string() + ".validator"), error);
    if (error) fs::remove(fs::path(index.string() + ".validator"), error);
    return records;
}

// Every viewport change selects cells, so keep the parsed index in memory
// until its file changes. With --refresh, download the catalog once per
// process rather than on every viewport change.
std::shared_ptr<const std::vector<Record>> openCatalog(const fs::path& directory, bool refresh, bool offline,
                                                       std::stop_token stop) {
    struct Loaded {
        std::uintmax_t size{};
        fs::file_time_type modified{};
        bool refreshed{};
        std::shared_ptr<const std::vector<Record>> records;
    };
    static std::mutex mutex;
    static std::map<fs::path, Loaded> loaded;
    const auto index = directory / "catalog-v1.txt";
    const auto identity = [&]() -> std::optional<std::pair<std::uintmax_t, fs::file_time_type>> {
        std::error_code error;
        const auto size = fs::file_size(index, error);
        if (error) return std::nullopt;
        const auto modified = fs::last_write_time(index, error);
        if (error) return std::nullopt;
        return std::pair{size, modified};
    };
    const bool download = refresh && !offline;
    const std::scoped_lock lock(mutex);
    auto& entry = loaded[index];
    if (const auto current = identity(); entry.records && current &&
        *current == std::pair{entry.size, entry.modified} && (!download || entry.refreshed)) {
        return entry.records;
    }
    auto records = std::make_shared<const std::vector<Record>>(
        loadCatalog(directory, download && !entry.refreshed, offline, stop));
    if (const auto current = identity()) {
        entry = {current->first, current->second, entry.refreshed || download, records};
    }
    return records;
}

Bounds areaBounds(const NoaaArea& area) {
    if (!validArea(area)) {
        throw std::invalid_argument("Invalid NOAA chart area");
    }
    return {area.west, area.south, area.east + (area.east < area.west ? 360.0 : 0.0), area.north};
}

std::vector<std::string> cellsForArea(Bounds request, const std::vector<Record>& records, std::stop_token stop) {
    const Point center = request.center();
    const double longitudeScale = std::cos(center.y * radians);

    std::map<std::string, double> distances;
    for (const auto& record : records) {
        checkStop(stop);
        const auto& bounds = record.coverage;
        const auto chartCenter = bounds.center();
        const double delta = std::remainder(chartCenter.x - center.x, 360.0);
        const double shift = center.x + delta - chartCenter.x;
        if (bounds.west + shift >= request.east || bounds.east + shift <= request.west ||
            bounds.south >= request.north || bounds.north <= request.south) {
            continue;
        }
        const double distance = std::hypot(delta * longitudeScale, chartCenter.y - center.y);
        const auto [entry, inserted] = distances.try_emplace(record.cell, distance);
        if (!inserted) {
            entry->second = std::min(entry->second, distance);
        }
    }

    std::vector<std::string> cells;
    cells.reserve(distances.size());
    for (const auto& entry : distances) {
        cells.push_back(entry.first);
    }
    std::ranges::sort(cells, [&](const std::string& first, const std::string& second) {
        if (first[2] != second[2]) {
            return first[2] < second[2];
        }
        return std::pair{distances.at(first), std::string_view(first)} <
               std::pair{distances.at(second), std::string_view(second)};
    });
    return cells;
}

Bounds intersection(Bounds first, Bounds second) {
    return {std::max(first.west, second.west), std::max(first.south, second.south),
            std::min(first.east, second.east), std::min(first.north, second.north)};
}

bool hasArea(Bounds bounds) {
    constexpr double edgeTolerance = 1e-9;
    return bounds.east - bounds.west > edgeTolerance && bounds.north - bounds.south > edgeTolerance;
}

void subtractCoverage(std::vector<Bounds>& gaps, Bounds coverage) {
    std::vector<Bounds> pieces;
    std::erase_if(gaps, [&](Bounds gap) {
        const auto overlap = intersection(gap, coverage);
        if (!hasArea(overlap)) return false;
        for (const auto piece : {Bounds{gap.west, gap.south, overlap.west, gap.north},
                                 Bounds{overlap.east, gap.south, gap.east, gap.north},
                                 Bounds{overlap.west, gap.south, overlap.east, overlap.south},
                                 Bounds{overlap.west, overlap.north, overlap.east, gap.north}}) {
            if (hasArea(piece)) pieces.push_back(piece);
        }
        return true;
    });
    gaps.insert(gaps.end(), pieces.begin(), pieces.end());
}

std::vector<std::string> fillOfflineCoverage(const std::vector<std::string>& cells, unsigned band,
                                              Bounds view, const std::vector<Record>& records,
                                              std::stop_token stop) {
    const auto finer = std::ranges::find_if(cells, [&](const auto& cell) {
        return static_cast<unsigned>(cell[2] - '0') > band;
    });
    std::vector<std::string> selected(cells.begin(), finer);
    if (finer == cells.end() || selected.size() >= maxViewportCells) return selected;

    const std::set<std::string_view> cached(cells.begin(), cells.end());
    std::map<std::string_view, std::vector<Bounds>> footprints;
    const double center = view.center().x;
    for (const auto& record : records) {
        checkStop(stop);
        if (!cached.contains(record.cell)) continue;
        const double recordCenter = record.coverage.center().x;
        const double nearest = center + std::remainder(recordCenter - center, 360.0) - recordCenter;
        for (const auto shift : {nearest, nearest - 360.0, nearest + 360.0}) {
            auto coverage = record.coverage;
            coverage.west += shift;
            coverage.east += shift;
            const auto clipped = intersection(view, coverage);
            if (hasArea(clipped)) footprints[record.cell].push_back(clipped);
        }
    }

    // Use indexed coverage rectangles to avoid loading finer copies over areas
    // already covered by selectably scaled charts. The renderer uses real cell coverage.
    constexpr std::size_t maxGapPieces = 4096;
    std::vector<Bounds> gaps{view};
    const auto visit = [&](std::string_view cell, bool addIfUncovered) {
        const auto found = footprints.find(cell);
        if (found == footprints.end()) return true;
        if (addIfUncovered) {
            const bool uncovered = std::ranges::any_of(found->second, [&](Bounds footprint) {
                return std::ranges::any_of(gaps, [&](Bounds gap) { return hasArea(intersection(gap, footprint)); });
            });
            if (!uncovered) return true;
            selected.emplace_back(cell);
        }
        for (const auto footprint : found->second) {
            checkStop(stop);
            subtractCoverage(gaps, footprint);
            if (gaps.empty() || gaps.size() > maxGapPieces) return false;
        }
        return true;
    };
    for (const auto& cell : selected) {
        if (!visit(cell, false)) return selected;
    }
    for (auto it = finer; it != cells.end() && selected.size() < maxViewportCells; ++it) {
        checkStop(stop);
        if (!visit(*it, true)) break;
    }
    return selected;
}

std::vector<std::string> visibleCells(const NoaaViewport& viewport, Bounds bounds,
                                      const std::vector<Record>& records, const fs::path& downloadDir,
                                      bool offline, std::stop_token stop) {
    auto cells = cellsForArea(bounds, records, stop);
    if (offline) {
        std::erase_if(cells, [&](const std::string& cell) {
            checkStop(stop);
            return !fs::is_regular_file(downloadDir / (cell + ".zip"));
        });
    }
    if (!cells.empty()) {
        // If NOAA has only detailed coverage in this area, allow its coarsest band.
        const auto band = std::max(viewport.maxUsageBand, static_cast<unsigned>(cells.front()[2] - '0'));
        if (offline) return fillOfflineCoverage(cells, band, bounds, records, stop);
        std::erase_if(cells, [&](const std::string& cell) { return static_cast<unsigned>(cell[2] - '0') > band; });
    }
    return cells;
}

NoaaViewSelection nearestCells(Point center, const std::vector<Record>& records,
                               const std::vector<std::string>& visible, const fs::path& downloadDir,
                               bool offline, std::stop_token stop, unsigned prefetchNm,
                               unsigned band = 0, NoaaMotion motion = {}) {
    const double heading = std::hypot(motion.east, motion.north);
    const std::set<std::string_view> visibleIds(visible.begin(), visible.end());
    const double sine = std::sin(center.y * radians);
    const double cosine = std::cos(center.y * radians);
    const double angularRadius = prefetchNm * metresPerNauticalMile / meanEarthRadius;
    const double limit = std::cos(angularRadius);
    struct Candidate {
        double negativeCosineDistance;
        double rank;
    };
    std::map<std::string_view, Candidate> distances;
    for (const auto& record : records) {
        checkStop(stop);
        const auto& bounds = record.coverage;
        const bool onScreen = visibleIds.contains(record.cell);
        if (!onScreen && (prefetchNm == 0 ||
            std::max(bounds.south - center.y, center.y - bounds.north) * radians > angularRadius)) {
            continue;
        }
        // The nearest longitude is on the nearest world copy of the rectangle.
        // For that longitude, maximize the spherical dot product over latitude.
        const double delta = std::abs(std::remainder(bounds.center().x - center.x, 360.0));
        const double longitudeGap = std::max(0.0, delta - (bounds.east - bounds.west) * 0.5);
        const double longitudeFactor = cosine * std::cos(longitudeGap * radians);
        const double south = bounds.south * radians;
        const double north = bounds.north * radians;
        const auto proximity = [&](double latitude) {
            return sine * std::sin(latitude) + longitudeFactor * std::cos(latitude);
        };
        const double closest = std::clamp(std::atan2(sine, longitudeFactor), south, north);
        const double cosineDistance = std::min(1.0, std::max({proximity(closest), proximity(south), proximity(north)}));
        if (onScreen || cosineDistance >= limit) {
            // Rank by distance, scaled down for cells ahead of the motion and
            // in the band being zoomed toward, and up for cells behind.
            double rank = std::acos(cosineDistance);
            if (heading > 0) {
                const double east = std::remainder(bounds.center().x - center.x, 360.0) * cosine;
                const double north = bounds.center().y - center.y;
                if (const double length = std::hypot(east, north); length > 0) {
                    rank *= 1.0 - 0.5 * (east * motion.east + north * motion.north) / (length * heading);
                }
            }
            const auto cellBand = static_cast<unsigned>(record.cell[2] - '0');
            if ((motion.zoom > 0 && cellBand > band) || (motion.zoom < 0 && cellBand < band)) rank *= 0.6;
            const auto [entry, inserted] = distances.try_emplace(record.cell, Candidate{-cosineDistance, rank});
            if (!inserted && -cosineDistance < entry->second.negativeCosineDistance) {
                entry->second = {-cosineDistance, rank};
            }
        }
    }

    std::vector<std::tuple<double, double, std::string_view>> ordered;
    ordered.reserve(distances.size());
    for (const auto& [cell, candidate] : distances) {
        ordered.emplace_back(candidate.rank, candidate.negativeCosineDistance, cell);
    }
    std::ranges::sort(ordered);
    NoaaViewSelection selection;
    for (const auto& [rank, negativeCosineDistance, cell] : ordered) {
        checkStop(stop);
        if (selection.visible.size() < maxViewportCells && visibleIds.contains(cell)) {
            selection.visible.emplace_back(cell);
        } else if (prefetchNm != 0 && -negativeCosineDistance >= limit &&
                   (!offline || fs::is_regular_file(downloadDir / (std::string(cell) + ".zip")))) {
            selection.nearby.emplace_back(cell);
        }
    }
    return selection;
}

} // namespace

NoaaArea parseNoaaArea(std::string_view coordinates) {
    NoaaArea area{};
    for (auto* field : {&area.west, &area.south, &area.east, &area.north}) {
        const auto comma = coordinates.find(',');
        auto part = coordinates.substr(0, comma);
        const auto value = readNumber(part);
        if (!value || !trim(part).empty() || (field == &area.north) != (comma == std::string_view::npos)) {
            throw std::invalid_argument("--area requires four decimal coordinates in west,south,east,north order");
        }
        *field = *value;
        if (comma != std::string_view::npos) {
            coordinates.remove_prefix(comma + 1);
        }
    }
    if (!validArea(area)) {
        throw std::invalid_argument("--area requires longitude in [-180,180], latitude in [-90,90], and a nonempty area");
    }
    return area;
}

std::vector<std::string> noaaCellsForArea(const NoaaArea& area, const fs::path& cacheDir, bool refresh,
                                         bool offline, std::stop_token stop) {
    const auto bounds = areaBounds(area);
    return cellsForArea(bounds, *openCatalog(cacheDir / "noaa", refresh, offline, stop), stop);
}

NoaaViewport noaaViewport(View view, Point logicalSize) {
    const auto bounds = viewportBounds(view, logicalSize);
    constexpr double radius = metersPerDegree / radians;
    const auto latitude = [&](double y) {
        return std::atan(std::sinh(std::clamp(y, -worldWidth * 0.5, worldWidth * 0.5) / radius)) / radians;
    };
    const auto longitude = [](double x) {
        return std::clamp(std::remainder(x, worldWidth) / metersPerDegree, -180.0, 180.0);
    };
    const bool wholeWorld = bounds.east - bounds.west >= worldWidth * (1.0 - 1e-12);
    const NoaaArea area{wholeWorld ? -180.0 : longitude(bounds.west), latitude(bounds.south),
                        wholeWorld ? 180.0 : longitude(bounds.east), latitude(bounds.north)};

    // Promote progressively from overview to berthing as display scale approaches
    // each NOAA usage band, using ground distance and the ENC display pixel size.
    constexpr std::array bandScales{2'000'000.0, 700'000.0, 200'000.0, 65'000.0, 15'000.0};
    const double scale = view.metersPerPixel / (std::cosh(view.center.y / radius) * 0.00028);
    const auto band = 1U + static_cast<unsigned>(std::ranges::count_if(bandScales,
        [&](double limit) { return scale <= limit; }));
    return {area, band, std::pair{longitude(view.center.x), latitude(view.center.y)}};
}

std::vector<std::string> noaaCellsForViewport(const NoaaViewport& viewport, const fs::path& cacheDir,
                                             bool refresh, bool offline, std::stop_token stop) {
    const auto bounds = areaBounds(viewport.area);
    const auto downloads = cacheDir / "noaa";
    auto cells = visibleCells(viewport, bounds, *openCatalog(downloads, refresh, offline, stop), downloads,
                              offline, stop);
    cells.resize(std::min(cells.size(), maxViewportCells));
    return cells;
}

NoaaViewSelection noaaCellsForViewportAndNearby(const NoaaViewport& viewport, const fs::path& cacheDir,
                                                bool refresh, bool offline, std::stop_token stop,
                                                unsigned prefetchNm, NoaaMotion motion) {
    const auto bounds = areaBounds(viewport.area);
    const auto downloads = cacheDir / "noaa";
    const auto catalog = openCatalog(downloads, refresh, offline, stop);
    const auto& records = *catalog;
    const auto visible = visibleCells(viewport, bounds, records, downloads, offline, stop);
    const auto center = viewport.center ? Point{viewport.center->first, viewport.center->second} : bounds.center();
    return nearestCells(center, records, visible, downloads, offline, stop, prefetchNm, viewport.maxUsageBand,
                        motion);
}

} // namespace chart
