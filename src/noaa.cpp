#include "noaa.hpp"

#include <archive.h>
#include <archive_entry.h>
#include <curl/curl.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdint>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>

namespace chart {
namespace {

namespace fs = std::filesystem;

constexpr std::uint64_t maxArchiveBytes = 1ULL << 30;
constexpr std::uint64_t maxCatalogBytes = 128ULL << 20;
constexpr std::uint64_t maxExpandedBytes = 3 * maxArchiveBytes;
constexpr std::size_t maxArchiveEntries = 100'000;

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

// HTTP validators of one server version of a file.
struct Validator {
    std::string etag;
    std::string lastModified;

    [[nodiscard]] bool empty() const { return etag.empty() && lastModified.empty(); }
};

struct FetchOptions {
    long timeoutSeconds{300};
    const char* accept{};
    // Append to the destination from this offset, if the server still has the version ifRange names.
    std::uint64_t resumeFrom{};
    std::string ifRange;
    // Ask for the body only if it changed since this version.
    Validator unless;
};

struct FetchResult {
    long status{};
    Validator validator;
    std::uint64_t bytes{};
};

std::string_view trimHeader(std::string_view value) {
    while (!value.empty() && (value.front() == ' ' || value.front() == '\t')) value.remove_prefix(1);
    while (!value.empty() && (value.back() == '\r' || value.back() == '\n' || value.back() == ' ')) {
        value.remove_suffix(1);
    }
    return value;
}

bool headerNamed(std::string_view line, std::string_view name) {
    return line.size() > name.size() && line[name.size()] == ':' &&
           std::ranges::equal(line.substr(0, name.size()), name, [](char left, char right) {
               return std::tolower(static_cast<unsigned char>(left)) == right;
           });
}

std::size_t readHeader(char* buffer, std::size_t size, std::size_t count, void* user) {
    auto& result = *static_cast<FetchResult*>(user);
    const std::string_view line(buffer, size * count);
    if (line.starts_with("HTTP/")) {
        // Redirects and interim responses each start a new header block.
        result.validator = {};
    } else if (headerNamed(line, "etag")) {
        result.validator.etag = trimHeader(line.substr(5));
    } else if (headerNamed(line, "last-modified")) {
        result.validator.lastModified = trimHeader(line.substr(14));
    }
    return size * count;
}

void fetchNoaa(const std::string& url, const fs::path& destination, std::uint64_t limit, std::stop_token stop,
               const FetchOptions& options, FetchResult& outcome) {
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
    if (options.resumeFrom >= limit) {
        throw std::runtime_error("Partial NOAA download exceeds the size limit");
    }
    const auto closeFile = [](std::FILE* handle) { std::fclose(handle); };
    std::unique_ptr<std::FILE, decltype(closeFile)> file(
        std::fopen(destination.c_str(), options.resumeFrom > 0 ? "ab" : "wb"), closeFile);
    if (!file) {
        throw std::system_error(errno, std::generic_category(), "Open NOAA download file");
    }
    std::array<char, CURL_ERROR_SIZE> error{};
    DownloadSink sink{file.get(), limit - options.resumeFrom};
    outcome = {};
    curl_easy_setopt(transfer.get(), CURLOPT_URL, url.c_str());
    curl_easy_setopt(transfer.get(), CURLOPT_ERRORBUFFER, error.data());
    curl_easy_setopt(transfer.get(), CURLOPT_USERAGENT, "chart-experiment3/1.0");
    curl_easy_setopt(transfer.get(), CURLOPT_PROTOCOLS_STR, "https");
    curl_easy_setopt(transfer.get(), CURLOPT_REDIR_PROTOCOLS_STR, "https");
    curl_easy_setopt(transfer.get(), CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(transfer.get(), CURLOPT_MAXREDIRS, 5L);
    curl_easy_setopt(transfer.get(), CURLOPT_FAILONERROR, 1L);
    curl_easy_setopt(transfer.get(), CURLOPT_CONNECTTIMEOUT, 15L);
    curl_easy_setopt(transfer.get(), CURLOPT_TIMEOUT, options.timeoutSeconds);
    curl_easy_setopt(transfer.get(), CURLOPT_LOW_SPEED_TIME, 30L);
    curl_easy_setopt(transfer.get(), CURLOPT_LOW_SPEED_LIMIT, 512L);
    curl_easy_setopt(transfer.get(), CURLOPT_NOSIGNAL, 1L);
    // A resumed range must continue the stored bytes exactly, so ask for no content coding.
    if (options.resumeFrom == 0) curl_easy_setopt(transfer.get(), CURLOPT_ACCEPT_ENCODING, "");
    curl_easy_setopt(transfer.get(), CURLOPT_MAXFILESIZE_LARGE, static_cast<curl_off_t>(sink.limit));
    curl_easy_setopt(transfer.get(), CURLOPT_WRITEFUNCTION, writeDownload);
    curl_easy_setopt(transfer.get(), CURLOPT_WRITEDATA, &sink);
    curl_easy_setopt(transfer.get(), CURLOPT_HEADERFUNCTION, readHeader);
    curl_easy_setopt(transfer.get(), CURLOPT_HEADERDATA, &outcome);
    curl_slist* list = nullptr;
    const auto append = [&](const std::string& header) {
        if (auto* next = curl_slist_append(list, header.c_str())) list = next;
        else throw std::runtime_error("Cannot prepare NOAA download headers");
    };
    const std::unique_ptr<curl_slist, decltype(&curl_slist_free_all)> headers(nullptr, curl_slist_free_all);
    try {
        if (options.accept) append(options.accept);
        if (options.resumeFrom > 0) {
            curl_easy_setopt(transfer.get(), CURLOPT_RESUME_FROM_LARGE, static_cast<curl_off_t>(options.resumeFrom));
            if (!options.ifRange.empty()) append("If-Range: " + options.ifRange);
        }
        if (!options.unless.etag.empty()) append("If-None-Match: " + options.unless.etag);
        if (!options.unless.lastModified.empty()) append("If-Modified-Since: " + options.unless.lastModified);
    } catch (...) {
        curl_slist_free_all(list);
        throw;
    }
    const std::unique_ptr<curl_slist, decltype(&curl_slist_free_all)> requestHeaders(list, curl_slist_free_all);
    if (list) curl_easy_setopt(transfer.get(), CURLOPT_HTTPHEADER, list);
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
    const auto record = [&] {
        curl_easy_getinfo(transfer.get(), CURLINFO_RESPONSE_CODE, &outcome.status);
        outcome.bytes = sink.bytes;
        std::fflush(file.get());
    };
    while (!stop.stop_requested()) {
        polled = curl_multi_perform(client.get(), &pending);
        if (polled != CURLM_OK || pending == 0) break;
        polled = curl_multi_poll(client.get(), nullptr, 0, 1000, nullptr);
        if (polled != CURLM_OK) break;
    }
    record();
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
    if (options.resumeFrom > 0 && outcome.status != 206 && outcome.status != 304) {
        throw std::runtime_error("NOAA server did not continue the partial download: " + url);
    }
    if (std::fclose(file.release()) != 0 || (sink.bytes == 0 && outcome.status != 304)) {
        throw std::runtime_error("NOAA download is empty or could not be saved: " + url);
    }
}

void fetchNoaa(const std::string& url, const fs::path& destination, std::uint64_t limit, std::stop_token stop,
               long timeoutSeconds = 300, const char* accept = nullptr) {
    FetchOptions options;
    options.timeoutSeconds = timeoutSeconds;
    options.accept = accept;
    FetchResult result;
    fetchNoaa(url, destination, limit, stop, options, result);
}

fs::path validatorFile(const fs::path& file) {
    auto result = file;
    result += ".validator";
    return result;
}

Validator readValidator(const fs::path& file) {
    std::ifstream input(file);
    Validator validator;
    std::getline(input, validator.etag);
    std::getline(input, validator.lastModified);
    // Header values never span lines; anything else is a damaged file.
    const auto safe = [](const std::string& value) {
        return value.size() < 256 && std::ranges::none_of(value, [](char c) { return c == '\r' || c == '\0'; });
    };
    return safe(validator.etag) && safe(validator.lastModified) ? validator : Validator{};
}

void writeValidator(const fs::path& file, const Validator& validator) {
    std::error_code error;
    if (validator.empty()) {
        fs::remove(file, error);
        return;
    }
    auto partial = file;
    partial += ".new";
    {
        std::ofstream output(partial, std::ios::trunc);
        output << validator.etag << '\n' << validator.lastModified << '\n';
        if (!output) return;
    }
    fs::rename(partial, file, error);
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

fs::path downloadNoaaCell(std::string_view cell, const fs::path& dir, bool refresh, std::stop_token stop,
                          const fs::path& current) {
    const auto id = normalizeNoaaCell(cell);
    const auto directory = dir.empty() ? fs::path(".") : dir;
    const auto zip = directory / (id + ".zip");
    if (!refresh && fs::is_regular_file(fs::symlink_status(zip))) {
        return zip;
    }
    fs::create_directories(directory);
    const auto url = "https://www.charts.noaa.gov/ENCs/" + id + ".zip";
    // A cancelled transfer leaves its bytes and their server version here, so
    // the next attempt asks only for the rest. Callers hold the cell's lock.
    const auto part = directory / (id + ".zip.part");
    const auto partVersion = validatorFile(part);
    const auto discardPart = [&] {
        std::error_code ignored;
        fs::remove(part, ignored);
        fs::remove(partVersion, ignored);
    };
    FetchOptions options;
    // A refresh downloads the archive only if NOAA has changed it.
    const bool conditional = refresh && !current.empty() && fs::is_regular_file(current);
    if (conditional) options.unless = readValidator(validatorFile(current));
    std::error_code error;
    const auto stored = fs::file_size(part, error);
    const auto version = readValidator(partVersion);
    if (!error && stored > 0 && !version.empty()) {
        options.resumeFrom = stored;
        options.ifRange = version.etag.empty() ? version.lastModified : version.etag;
    } else {
        discardPart();
    }

    FetchResult result;
    const auto fetch = [&] {
        try {
            fetchNoaa(url, part, maxArchiveBytes, stop, options, result);
        } catch (...) {
            // Keep what arrived of a full or continued body for a later attempt.
            if ((result.status == 200 || result.status == 206) && !result.validator.empty()) {
                writeValidator(partVersion, result.validator);
            } else if (options.resumeFrom == 0) {
                discardPart();
            }
            throw;
        }
    };
    try {
        fetch();
    } catch (...) {
        // A transport failure keeps the bytes received so far for the next
        // attempt. Start again only when the server answered without
        // continuing the stored version.
        if (options.resumeFrom == 0 || stop.stop_requested() || result.status == 0 || result.status == 206) throw;
        discardPart();
        options.resumeFrom = 0;
        options.ifRange.clear();
        fetch();
    }
    if (result.status == 304) {
        if (options.resumeFrom == 0) discardPart();
        if (conditional) return current;
        throw std::runtime_error("NOAA answered an unconditional download as unchanged: " + url);
    }
    try {
        validateDownload(part, id, stop);
    } catch (...) {
        if (stop.stop_requested()) throw;
        discardPart();
        if (options.resumeFrom == 0) throw;
        // The stored bytes did not belong to this version after all; fetch it whole.
        options.resumeFrom = 0;
        options.ifRange.clear();
        fetch();
        validateDownload(part, id, stop);
    }
    fs::rename(part, zip);
    writeValidator(validatorFile(zip), result.validator);
    fs::remove(partVersion, error);
    return zip;
}

void commitNoaaCell(const fs::path& staged, const fs::path& saved) {
    if (staged == saved) return;
    fs::rename(staged, saved);
    std::error_code error;
    if (fs::exists(validatorFile(staged), error)) {
        fs::rename(validatorFile(staged), validatorFile(saved), error);
    } else {
        fs::remove(validatorFile(saved), error);
    }
}

void discardNoaaCell(const fs::path& staged) noexcept {
    std::error_code ignored;
    fs::remove(staged, ignored);
    try {
        fs::remove(validatorFile(staged), ignored);
    } catch (...) {
        // Path construction failed; the leftover validator only costs space.
    }
}

bool downloadNoaaCatalogXml(const fs::path& destination, std::stop_token stop, const fs::path& current) {
    FetchOptions options;
    if (!current.empty() && fs::is_regular_file(current)) options.unless = readValidator(validatorFile(current));
    // Receive into a separate file, so an unchanged catalog leaves destination as it was.
    auto incoming = destination;
    incoming += ".download";
    std::error_code error;
    FetchResult result;
    try {
        fetchNoaa("https://www.charts.noaa.gov/ENCs/ENCProdCat_19115.xml", incoming, maxCatalogBytes, stop, options,
                  result);
    } catch (...) {
        fs::remove(incoming, error);
        throw;
    }
    if (result.status == 304) {
        fs::remove(incoming, error);
        return false;
    }
    fs::rename(incoming, destination);
    writeValidator(validatorFile(destination), result.validator);
    return true;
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
