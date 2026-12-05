#include "noaa_catalog.hpp"

#include "chart.hpp"
#include "noaa.hpp"

#include <libxml/xmlreader.h>

#include <cerrno>
#include <charconv>
#include <cstdlib>
#include <fstream>
#include <iomanip>
#include <limits>
#include <locale>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <system_error>

namespace chart {
namespace {

namespace fs = std::filesystem;

constexpr auto catalogFormat = "NOAA-ENC-COVERAGE-1";
constexpr std::size_t maxRecords = 100'000;
constexpr std::uintmax_t maxIndexBytes = 16U << 20;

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

std::vector<Record> openCatalog(const fs::path& directory, bool refresh, bool offline, std::stop_token stop) {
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
    downloadNoaaCatalogXml(xml, stop);
    auto records = CatalogReader{}.read(xml, stop);
    const auto prepared = staged.directory / "catalog.txt";
    writeIndex(prepared, records, stop);
    fs::rename(prepared, index);
    return records;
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
    if (!validArea(area)) {
        throw std::invalid_argument("Invalid NOAA chart area");
    }
    const Bounds request{area.west, area.south, area.east + (area.east < area.west ? 360.0 : 0.0), area.north};
    const Point center = request.center();
    const double longitudeScale = std::cos(center.y * 0.017453292519943295);
    const auto records = openCatalog(cacheDir / "noaa", refresh, offline, stop);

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

} // namespace chart
