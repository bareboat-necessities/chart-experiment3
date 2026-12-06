#include "noaa.hpp"

#include <archive.h>
#include <archive_entry.h>
#include <curl/curl.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <memory>
#include <stdexcept>
#include <system_error>

namespace chart {
namespace {

namespace fs = std::filesystem;

constexpr std::uint64_t maxArchiveBytes = 1ULL << 30;
constexpr std::uint64_t maxCatalogBytes = 128ULL << 20;
constexpr std::uint64_t maxExpandedBytes = 3 * maxArchiveBytes;
constexpr std::size_t maxArchiveEntries = 100'000;

class StagedDownload {
public:
    explicit StagedDownload(const fs::path& parent) {
        fs::create_directories(parent);
        auto pattern = (parent / ".enc-download-XXXXXX").string();
        if (mkdtemp(pattern.data()) == nullptr) {
            throw std::system_error(errno, std::generic_category(), "Create NOAA ENC download staging directory");
        }
        dir_ = pattern;
    }

    StagedDownload(const StagedDownload&) = delete;
    StagedDownload& operator=(const StagedDownload&) = delete;

    ~StagedDownload() {
        std::error_code error;
        fs::remove_all(dir_, error);
    }

    [[nodiscard]] fs::path file() const { return dir_ / "cell.zip"; }

private:
    fs::path dir_;
};

struct DownloadSink {
    std::FILE* file;
    std::uint64_t limit;
    std::uint64_t bytes{};
};

std::size_t writeDownload(char* buffer, std::size_t size, std::size_t count, void* user) {
    auto& sink = *static_cast<DownloadSink*>(user);
    if (size == 0 || count > (sink.limit - sink.bytes) / size) {
        return 0;
    }
    const auto written = std::fwrite(buffer, 1, size * count, sink.file);
    sink.bytes += written;
    return written;
}

void fetchNoaa(const std::string& url, const fs::path& destination, std::uint64_t limit, std::stop_token stop,
               long timeoutSeconds = 300, const char* accept = nullptr) {
    if (stop.stop_requested()) {
        throw std::runtime_error("NOAA download canceled");
    }
    static const auto curlStatus = curl_global_init(CURL_GLOBAL_DEFAULT);
    if (curlStatus != CURLE_OK) {
        throw std::runtime_error("Cannot initialize libcurl");
    }
    const std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> transfer(curl_easy_init(), curl_easy_cleanup);
    if (!transfer) {
        throw std::runtime_error("Cannot allocate NOAA download");
    }
    const auto closeFile = [](std::FILE* handle) { std::fclose(handle); };
    std::unique_ptr<std::FILE, decltype(closeFile)> file(std::fopen(destination.c_str(), "wb"), closeFile);
    if (!file) {
        throw std::system_error(errno, std::generic_category(), "Open NOAA download file");
    }
    std::array<char, CURL_ERROR_SIZE> error{};
    DownloadSink sink{file.get(), limit};
    curl_easy_setopt(transfer.get(), CURLOPT_URL, url.c_str());
    curl_easy_setopt(transfer.get(), CURLOPT_ERRORBUFFER, error.data());
    curl_easy_setopt(transfer.get(), CURLOPT_USERAGENT, "chart-experiment3/1.0");
    curl_easy_setopt(transfer.get(), CURLOPT_PROTOCOLS_STR, "https");
    curl_easy_setopt(transfer.get(), CURLOPT_REDIR_PROTOCOLS_STR, "https");
    curl_easy_setopt(transfer.get(), CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(transfer.get(), CURLOPT_MAXREDIRS, 5L);
    curl_easy_setopt(transfer.get(), CURLOPT_FAILONERROR, 1L);
    curl_easy_setopt(transfer.get(), CURLOPT_CONNECTTIMEOUT, 15L);
    curl_easy_setopt(transfer.get(), CURLOPT_TIMEOUT, timeoutSeconds);
    curl_easy_setopt(transfer.get(), CURLOPT_LOW_SPEED_TIME, 30L);
    curl_easy_setopt(transfer.get(), CURLOPT_LOW_SPEED_LIMIT, 512L);
    curl_easy_setopt(transfer.get(), CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(transfer.get(), CURLOPT_ACCEPT_ENCODING, "");
    curl_easy_setopt(transfer.get(), CURLOPT_MAXFILESIZE_LARGE, static_cast<curl_off_t>(limit));
    curl_easy_setopt(transfer.get(), CURLOPT_WRITEFUNCTION, writeDownload);
    curl_easy_setopt(transfer.get(), CURLOPT_WRITEDATA, &sink);
    const std::unique_ptr<curl_slist, decltype(&curl_slist_free_all)> headers(
        accept ? curl_slist_append(nullptr, accept) : nullptr, curl_slist_free_all);
    if (headers) curl_easy_setopt(transfer.get(), CURLOPT_HTTPHEADER, headers.get());
    // Reuse DNS and HTTPS connections on each download worker. Waking the
    // multi handle interrupts a stalled transfer when the viewport moves or closes.
    thread_local const std::unique_ptr<CURLM, decltype(&curl_multi_cleanup)> client(
        curl_multi_init(), curl_multi_cleanup);
    if (!client || curl_multi_add_handle(client.get(), transfer.get()) != CURLM_OK) {
        throw std::runtime_error("Cannot start NOAA download");
    }
    const auto detach = [&](CURL* handle) { curl_multi_remove_handle(client.get(), handle); };
    const std::unique_ptr<CURL, decltype(detach)> active(transfer.get(), detach);
    const std::stop_callback wake(stop, [handle = client.get()] { curl_multi_wakeup(handle); });
    int pending{};
    CURLMcode polled = CURLM_OK;
    while (!stop.stop_requested()) {
        polled = curl_multi_perform(client.get(), &pending);
        if (polled != CURLM_OK || pending == 0) break;
        polled = curl_multi_poll(client.get(), nullptr, 0, 1000, nullptr);
        if (polled != CURLM_OK) break;
    }
    if (stop.stop_requested()) throw std::runtime_error("NOAA download canceled");
    if (polled != CURLM_OK) {
        throw std::runtime_error(std::string("Cannot poll NOAA download: ") + curl_multi_strerror(polled));
    }
    int messages{};
    const auto* result = curl_multi_info_read(client.get(), &messages);
    const auto status = result && result->msg == CURLMSG_DONE ? result->data.result : CURLE_RECV_ERROR;
    if (status != CURLE_OK) {
        const char* detail = error[0] ? error.data() : curl_easy_strerror(status);
        throw std::runtime_error("Cannot download " + url + ": " + detail);
    }
    if (std::fclose(file.release()) != 0 || sink.bytes == 0) {
        throw std::runtime_error("NOAA download is empty or could not be saved: " + url);
    }
}

std::runtime_error archiveError(struct archive* archive, std::string message) {
    if (const char* reason = archive_error_string(archive)) {
        message.append(": ").append(reason);
    }
    return std::runtime_error(message);
}

using ZipReader = std::unique_ptr<struct archive, decltype(&archive_read_free)>;

ZipReader openZip(const fs::path& zip) {
    if (!fs::is_regular_file(zip) || fs::file_size(zip) > maxArchiveBytes) {
        throw std::runtime_error("ENC exchange set must be a regular ZIP file no larger than 1 GiB: " + zip.string());
    }
    ZipReader reader(archive_read_new(), archive_read_free);
    if (!reader || archive_read_support_format_zip(reader.get()) != ARCHIVE_OK) {
        throw std::runtime_error("Cannot initialize ENC ZIP reader");
    }
    if (archive_read_open_filename(reader.get(), zip.c_str(), 64 * 1024) != ARCHIVE_OK) {
        throw archiveError(reader.get(), "Cannot open ENC ZIP " + zip.string());
    }
    return reader;
}

fs::path memberPath(archive_entry* entry) {
    const char* raw = archive_entry_pathname(entry);
    const std::string_view name = raw ? raw : "";
    if (name.empty() || name.size() > 1024 || name.front() == '/' ||
        name.find_first_of("\\:\r\n") != std::string_view::npos) {
        throw std::runtime_error("Invalid ENC ZIP entry path");
    }
    fs::path result;
    for (const auto& component : fs::path(name)) {
        if (component == "..") {
            throw std::runtime_error("Parent paths are invalid in ENC ZIP entries");
        }
        if (component != "." && !component.empty()) {
            result /= component;
        }
    }
    return result;
}

// Scan all member headers before publication. Unexpected documents returned by
// HTTP servers and archives carrying another cell leave the previous ZIP intact.
void validateDownload(const fs::path& zip, const std::string& id, std::stop_token stop) {
    const auto reader = openZip(zip);
    const auto expectedFile = id + ".000";
    bool matched = false;
    std::size_t entryCount = 0;
    archive_entry* entry = nullptr;
    int status{};
    while ((status = archive_read_next_header(reader.get(), &entry)) == ARCHIVE_OK) {
        if (stop.stop_requested()) throw std::runtime_error("NOAA download canceled");
        if (++entryCount > maxArchiveEntries) {
            throw std::runtime_error("ENC ZIP contains too many entries");
        }
        const auto relative = memberPath(entry);
        if (relative.filename() == expectedFile && archive_entry_filetype(entry) == AE_IFREG) {
            if (matched) {
                throw std::runtime_error("NOAA ZIP contains duplicate base cells for " + id);
            }
            matched = true;
        }
    }
    if (status != ARCHIVE_EOF) {
        throw archiveError(reader.get(), "Cannot read NOAA ENC ZIP entries for " + id);
    }
    if (!matched) {
        throw std::runtime_error("NOAA ZIP has no base cell for " + id);
    }
}

} // namespace

std::string normalizeNoaaCell(std::string_view cell) {
    if (cell.size() != 8) {
        throw std::runtime_error("Expected an eight-character NOAA ENC identifier such as US5BOSCD");
    }
    std::string id(cell);
    for (auto& ch : id) {
        if (ch >= 'a' && ch <= 'z') {
            ch = static_cast<char>(ch - 'a' + 'A');
        }
    }
    if (!id.starts_with("US") || id[2] < '1' || id[2] > '6' ||
        id.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789") != std::string::npos) {
        throw std::runtime_error("Invalid NOAA ENC identifier: " + id);
    }
    return id;
}

fs::path downloadNoaaCell(std::string_view cell, const fs::path& dir, bool refresh, std::stop_token stop) {
    const auto id = normalizeNoaaCell(cell);
    const auto zip = dir / (id + ".zip");
    if (!refresh && fs::is_regular_file(fs::symlink_status(zip))) {
        return zip;
    }
    const StagedDownload staging(dir.empty() ? fs::path(".") : dir);
    const auto file = staging.file();
    fetchNoaa("https://www.charts.noaa.gov/ENCs/" + id + ".zip", file, maxArchiveBytes, stop);
    validateDownload(file, id, stop);
    fs::rename(file, zip);
    return zip;
}

void downloadNoaaCatalogXml(const fs::path& destination, std::stop_token stop) {
    fetchNoaa("https://www.charts.noaa.gov/ENCs/ENCProdCat_19115.xml", destination, maxCatalogBytes, stop);
}

void downloadPortrayalBundle(std::string_view url, const fs::path& destination, std::stop_token stop) {
    fetchNoaa(std::string(url), destination, maxCatalogBytes, stop);
}

void downloadReliefRaster(std::string_view url, const fs::path& destination, std::stop_token stop) {
    const auto* header = destination.extension() == ".tif" ? "Accept: image/tiff" : "Accept: application/x-netcdf";
    fetchNoaa(std::string(url), destination, 8ULL << 20, stop, 15L, header);
}

void downloadNoaaDisplayImage(std::string_view query, const fs::path& destination, std::stop_token stop) {
    constexpr std::string_view endpoint = "https://gis.charttools.noaa.gov/arcgis/rest/services/MCS/ENCOnline/"
                                          "MapServer/exts/MaritimeChartService/WMSServer?";
    fetchNoaa(std::string(endpoint).append(query), destination, maxNoaaDisplayImageBytes, stop, 30L);
}

std::vector<fs::path> extractEncArchive(const fs::path& zip, const fs::path& dir, std::stop_token stop,
                                       std::uint64_t expandedLimit) {
    const auto reader = openZip(zip);
    const auto limit = std::min(expandedLimit, maxExpandedBytes);
    fs::create_directories(dir);
    if (!fs::is_directory(fs::symlink_status(dir)) || !fs::is_empty(dir)) {
        throw std::runtime_error("ENC ZIP extraction directory must be a private empty directory");
    }
    std::vector<fs::path> cells;
    std::uint64_t expandedBytes = 0;
    std::size_t entryCount = 0;
    std::array<char, 64 * 1024> buffer{};
    archive_entry* entry = nullptr;
    int status{};
    while ((status = archive_read_next_header(reader.get(), &entry)) == ARCHIVE_OK) {
        if (stop.stop_requested()) {
            throw std::runtime_error("ENC ZIP extraction canceled");
        }
        if (++entryCount > maxArchiveEntries) {
            throw std::runtime_error("ENC ZIP contains too many entries");
        }
        const auto relative = memberPath(entry);
        const auto target = dir / relative;
        const auto type = archive_entry_filetype(entry);
        if (archive_entry_hardlink(entry) || archive_entry_symlink(entry)) {
            throw std::runtime_error("Links are invalid in ENC ZIP entries");
        }
        if (type == AE_IFDIR) {
            fs::create_directories(target);
            continue;
        }
        if (relative.empty() || type != AE_IFREG || fs::exists(target)) {
            throw std::runtime_error("Invalid or duplicate ENC ZIP entry: " + relative.string());
        }
        const auto declaredSize = archive_entry_size(entry);
        if (declaredSize < 0 || static_cast<std::uint64_t>(declaredSize) > limit - expandedBytes) {
            throw std::runtime_error("ENC ZIP exceeds the extraction limit of " + std::to_string(limit) + " bytes");
        }
        fs::create_directories(target.parent_path());
        std::ofstream output(target, std::ios::binary);
        output.exceptions(std::ios::badbit | std::ios::failbit);
        for (;;) {
            if (stop.stop_requested()) {
                throw std::runtime_error("ENC ZIP extraction canceled");
            }
            const auto bytes = archive_read_data(reader.get(), buffer.data(), buffer.size());
            if (bytes < 0) {
                throw archiveError(reader.get(), "Cannot extract ENC ZIP entry " + relative.string());
            }
            if (bytes == 0) {
                break;
            }
            if (static_cast<std::uint64_t>(bytes) > limit - expandedBytes) {
                throw std::runtime_error("ENC ZIP exceeds the extraction limit of " + std::to_string(limit) + " bytes");
            }
            expandedBytes += static_cast<std::uint64_t>(bytes);
            output.write(buffer.data(), bytes);
        }
        output.close();
        if (relative.extension() == ".000") {
            cells.push_back(target);
        }
    }
    if (status != ARCHIVE_EOF) {
        throw archiveError(reader.get(), "Cannot read ENC ZIP entries");
    }
    if (cells.empty()) {
        throw std::runtime_error("ENC ZIP contains no .000 base cells");
    }
    std::ranges::sort(cells);
    return cells;
}

} // namespace chart
