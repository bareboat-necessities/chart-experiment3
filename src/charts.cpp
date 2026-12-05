#include "charts.hpp"

#include "cache.hpp"
#include "catalogue.hpp"
#include "enc.hpp"
#include "noaa.hpp"

#include <openssl/evp.h>

#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <limits>
#include <locale>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <system_error>
#include <thread>

namespace chart {
namespace {

namespace fs = std::filesystem;

void checkStop(const std::stop_token& stop) {
    if (stop.stop_requested()) {
        throw std::runtime_error("Chart preparation canceled");
    }
}

class TemporaryDirectory {
public:
    explicit TemporaryDirectory(const fs::path& parent) {
        auto pattern = (parent / ".staging-XXXXXX").string();
        if (::mkdtemp(pattern.data()) == nullptr) {
            throw std::system_error(errno, std::generic_category(), "Create staging directory");
        }
        path_ = std::move(pattern);
    }
    ~TemporaryDirectory() {
        std::error_code ignored;
        fs::remove_all(path_, ignored);
    }
    TemporaryDirectory(const TemporaryDirectory&) = delete;
    TemporaryDirectory& operator=(const TemporaryDirectory&) = delete;
    const fs::path& path() const { return path_; }

private:
    fs::path path_;
};

class CacheLock {
public:
    explicit CacheLock(const fs::path& file, std::stop_token stop) {
        checkStop(stop);
        descriptor_ = ::open(file.c_str(), O_RDONLY | O_CREAT | O_CLOEXEC, 0600);
        if (descriptor_ < 0) {
            throw std::system_error(errno, std::generic_category(), "Open chart cache lock");
        }
        try {
            const int mode = stop.stop_possible() ? LOCK_EX | LOCK_NB : LOCK_EX;
            while (::flock(descriptor_, mode) != 0) {
                const int error = errno;
                checkStop(stop);
                if (error == EWOULDBLOCK) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(20));
                } else if (error != EINTR) {
                    throw std::system_error(error, std::generic_category(), "Lock chart cache");
                }
            }
        } catch (...) {
            ::close(descriptor_);
            throw;
        }
    }
    ~CacheLock() { ::close(descriptor_); }
    CacheLock(const CacheLock&) = delete;
    CacheLock& operator=(const CacheLock&) = delete;

private:
    int descriptor_;
};

std::optional<Chart> cachedChart(const fs::path& file) {
    if (!fs::exists(file)) {
        return std::nullopt;
    }
    try {
        return readCache(file);
    } catch (const std::exception& error) {
        std::cerr << file << ": " << error.what() << "\nRebuilding chart cache\n";
        return std::nullopt;
    }
}

std::vector<fs::path> localCellUpdates(const fs::path& base) {
    std::vector<fs::path> inputs;
    for (const auto& item : fs::directory_iterator(base.parent_path())) {
        const auto extension = item.path().extension().string();
        if (item.path().stem() == base.stem() && extension.size() == 4 &&
            extension.find_first_not_of("0123456789", 1) == std::string::npos &&
            item.is_regular_file()) {
            inputs.push_back(item.path());
        }
    }
    std::ranges::sort(inputs);
    return inputs;
}

std::string fingerprint(const std::vector<fs::path>& paths, std::stop_token stop,
                        std::string_view context = {}) {
    using Digest = std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)>;
    Digest digest(EVP_MD_CTX_new(), EVP_MD_CTX_free);
    if (!digest || EVP_DigestInit_ex(digest.get(), EVP_sha256(), nullptr) != 1) {
        throw std::runtime_error("Could not initialize the chart source hash");
    }
    auto update = [&](const void* data, std::size_t size) {
        if (EVP_DigestUpdate(digest.get(), data, size) != 1) {
            throw std::runtime_error("Could not hash chart source");
        }
    };
    if (!context.empty()) {
        update(context.data(), context.size());
    }
    std::array<char, 64 * 1024> buffer{};
    for (const auto& path : paths) {
        checkStop(stop);
        const std::string name = path.filename().string();
        const std::string length = std::to_string(fs::file_size(path));
        update(name.c_str(), name.size() + 1);
        update(length.c_str(), length.size() + 1);

        std::ifstream input(path, std::ios::binary);
        if (!input) {
            throw std::runtime_error("Cannot read chart source " + path.string());
        }
        while (input.read(buffer.data(), buffer.size()) || input.gcount() != 0) {
            checkStop(stop);
            update(buffer.data(), static_cast<std::size_t>(input.gcount()));
        }
        if (!input.eof() || input.bad()) {
            throw std::runtime_error("Cannot hash chart source " + path.string());
        }
    }
    std::array<unsigned char, EVP_MAX_MD_SIZE> bytes{};
    unsigned length{};
    if (EVP_DigestFinal_ex(digest.get(), bytes.data(), &length) != 1) {
        throw std::runtime_error("Could not finish the chart source hash");
    }
    constexpr char hex[] = "0123456789abcdef";
    std::string key;
    key.reserve(static_cast<std::size_t>(length) * 2);
    for (unsigned i = 0; i < length; ++i) {
        key += hex[bytes[i] >> 4U];
        key += hex[bytes[i] & 15U];
    }
    return key;
}

bool simplifiedSymbols(const NativePortrayalOptions& portrayal) {
    return portrayal.simplified_symbols.value_or(false);
}

std::string portrayalKey(const NativePortrayalOptions& portrayal, std::string_view atlasDigest,
                         std::stop_token stop) {
    std::ostringstream key;
    key.imbue(std::locale::classic());
    key.precision(std::numeric_limits<double>::max_digits10);
    key << atlasDigest << ':' << static_cast<int>(portrayal.palette);
    const auto append = [&](const auto& value) {
        key << ':';
        if (value) {
            key << *value;
        }
    };
    append(portrayal.safety_depth);
    append(portrayal.safety_contour);
    append(portrayal.shallow_contour);
    append(portrayal.deep_contour);
    append(portrayal.two_shades);
    append(portrayal.shallow_pattern);
    append(portrayal.show_contour_labels);
    // Key the effective style so default renders share explicit traditional meshes.
    key << ':' << simplifiedSymbols(portrayal);
    append(portrayal.plain_boundaries);
    append(portrayal.data_quality);
    append(portrayal.shallow_water_dangers);
    if (portrayal.date_range) {
        key << ':' << portrayal.date_range->first.time_since_epoch().count()
            << ',' << portrayal.date_range->last.time_since_epoch().count();
    }
    if (portrayal.labelScale != 100) key << ":labels=" << portrayal.labelScale;
    if (!portrayal.showSoundings) key << ":soundings=off";
    return fingerprint({}, stop, key.str());
}

bool chartOneCell(const fs::path& path) {
    auto stem = path.stem().string();
    for (auto& character : stem) {
        if (character >= 'a' && character <= 'z') {
            character = static_cast<char>(character - 'a' + 'A');
        }
    }
    return stem == "AA4C1XMS" || (stem.size() == 8 && stem.starts_with("AA5C1"));
}

PortrayalSettings settingsFor(const NativePortrayalOptions& options, const fs::path& path) {
    PortrayalSettings settings;
    settings.chart_one = chartOneCell(path);
    settings.safety_depth = options.safety_depth.value_or(settings.chart_one ? 8.0 : settings.safety_depth);
    settings.safety_contour = options.safety_contour.value_or(settings.chart_one ? 10.0 : settings.safety_contour);
    settings.shallow_contour = options.shallow_contour.value_or(
        std::min(settings.shallow_contour, settings.safety_contour));
    settings.deep_contour = options.deep_contour.value_or(
        std::max(settings.deep_contour, settings.safety_contour));
    settings.two_shades = options.two_shades.value_or(!settings.chart_one);
    settings.shallow_pattern = options.shallow_pattern.value_or(false);
    settings.show_contour_labels = options.show_contour_labels.value_or(settings.chart_one);
    settings.simplified_symbols = simplifiedSymbols(options);
    settings.plain_boundaries = options.plain_boundaries.value_or(!settings.chart_one);
    settings.data_quality = options.data_quality;
    settings.shallow_water_dangers = options.shallow_water_dangers.value_or(false);
    settings.date_range = options.date_range;
    if (!settings.two_shades &&
        (settings.shallow_contour > settings.safety_contour || settings.safety_contour > settings.deep_contour)) {
        throw std::invalid_argument("Four depth shades require shallow contour <= safety contour <= deep contour");
    }
    return settings;
}

class ChartCompiler {
public:
    ChartCompiler(const ChartSources& sources, std::stop_token stop) : portrayal_(sources.portrayal) {
        checkStop(stop);
        const auto cache = sources.cacheDirectory / "meshes" / CHART_CACHE_VERSION;
        try {
            catalogue_.emplace(sources.cacheDirectory, sources.catalogue, sources.offline, sources.portrayal.palette,
                               stop);
        } catch (const std::exception& error) {
            if (stop.stop_requested() || !sources.allowBasicPortrayal || !sources.catalogue.empty()) {
                throw;
            }
            std::cerr << "IHO portrayal unavailable: " << error.what()
                      << "\nUsing basic native portrayal\n";
        }
        meshes_ = cache / (catalogue_ ? portrayalKey(sources.portrayal, catalogue_->atlasDigest(), stop)
                                      : "basic");
        fs::create_directories(meshes_);
    }

    const fs::path& meshes() const { return meshes_; }
    bool basicPortrayal() const { return !catalogue_; }

    std::optional<Chart> read(const fs::path& mesh) const {
        auto result = cachedChart(mesh);
        if (result && catalogue_) {
            result->atlas = catalogue_->atlas();
        }
        return result;
    }

    Chart compile(const fs::path& path, std::stop_token stop) {
        checkStop(stop);
        std::cerr << "Preprocessing " << path.filename().string() << '\n';
        if (catalogue_) {
            auto result = catalogue_->compile(path, settingsFor(portrayal_, path), stop, portrayal_);
            result.atlas = catalogue_->atlas();
            return result;
        }
        return compileEnc(path, stop);
    }

private:
    NativePortrayalOptions portrayal_;
    std::optional<CatalogueCompiler> catalogue_;
    fs::path meshes_;
};

std::optional<Chart> loadNoaa(const ChartSources& sources, ChartCompiler& compiler, const std::string& cell,
                              std::stop_token stop, bool warmOnly = false) {
    const auto& meshes = compiler.meshes();
    const auto downloads = sources.cacheDirectory / "noaa";
    fs::create_directories(downloads);
    const auto saved = downloads / (cell + ".zip");
    // Refresh and profile-specific preparation share the same downloaded ZIP.
    const CacheLock lock(saved.string() + ".lock", stop);
    if (warmOnly && !fs::is_regular_file(saved)) {
        throw std::runtime_error("No cached NOAA cell to prepare for " + cell);
    }
    if (sources.offline && !fs::is_regular_file(saved)) {
        if (compiler.basicPortrayal()) {
            const auto previous = sources.cacheDirectory / "meshes" / "s57-portrayal-3" /
                                  ("noaa-" + cell + ".mesh");
            if (auto cached = compiler.read(previous)) {
                return std::move(*cached);
            }
        }
        throw std::runtime_error("No downloaded NOAA cell available offline for " + cell);
    }

    auto prepare = [&](const fs::path& zip) -> std::optional<Chart> {
        const auto key = fingerprint({zip}, stop);
        const auto mesh = meshes / ("noaa-" + cell + '-' + key + ".mesh");
        if (!sources.refresh) {
            if (warmOnly && fs::is_regular_file(mesh)) return std::nullopt;
            if (auto cached = compiler.read(mesh)) {
                return std::move(*cached);
            }
        }
        const TemporaryDirectory temporary(meshes);
        const auto paths = extractEncArchive(zip, temporary.path(), stop);
        const auto base = std::ranges::find_if(paths, [&](const fs::path& path) {
            return path.stem() == cell;
        });
        if (base == paths.end()) {
            throw std::runtime_error("NOAA archive did not contain " + cell + ".000");
        }
        auto result = compiler.compile(*base, stop);
        writeCache(mesh, result);
        return result;
    };
    auto downloadAndPrepare = [&] {
        if (!fs::is_regular_file(saved)) {
            // Keep a validated first download even if a new view cancels meshing.
            return prepare(downloadNoaaCell(cell, downloads, false, stop));
        }
        const TemporaryDirectory temporary(downloads);
        const auto zip = downloadNoaaCell(cell, temporary.path(), true, stop);
        auto result = prepare(zip);
        fs::rename(zip, saved);
        return result;
    };

    if (!sources.refresh && fs::is_regular_file(saved)) {
        try {
            return prepare(saved);
        } catch (const std::exception&) {
            if (warmOnly || sources.offline || stop.stop_requested()) {
                throw;
            }
        }
    }
    return downloadAndPrepare();
}

Chart loadLocalCell(const fs::path& source, ChartCompiler& compiler, std::stop_token stop) {
    const std::string key = fingerprint(localCellUpdates(source), stop);
    const auto mesh = compiler.meshes() / ("cell-" + key + ".mesh");
    const CacheLock lock(mesh.string() + ".lock", stop);
    if (auto cached = compiler.read(mesh)) {
        return std::move(*cached);
    }
    auto result = compiler.compile(source, stop);
    if (fingerprint(localCellUpdates(source), stop) != key) {
        throw std::runtime_error("ENC cell changed during preprocessing: " + source.string());
    }
    writeCache(mesh, result);
    return result;
}

std::vector<Chart> loadLocalArchive(const fs::path& source, ChartCompiler& compiler, std::stop_token stop) {
    const auto& meshes = compiler.meshes();
    const std::string key = fingerprint({source}, stop);
    const auto group = meshes / ("archive-" + key);
    const CacheLock lock(group.string() + ".lock", stop);
    std::ifstream manifest(group / "count");
    std::size_t count{};
    if (manifest >> count && count > 0 && count <= 100'000) {
        std::vector<Chart> result;
        for (std::size_t index = 1; index <= count; ++index) {
            checkStop(stop);
            auto cached = compiler.read(group / (std::to_string(index) + ".mesh"));
            if (!cached) {
                break;
            }
            result.push_back(std::move(*cached));
        }
        if (result.size() == count) {
            return result;
        }
    }

    const TemporaryDirectory temporary(meshes);
    const auto assembled = temporary.path() / "ready";
    fs::create_directory(assembled);
    auto paths = extractEncArchive(source, temporary.path() / "source", stop);
    std::ranges::sort(paths);
    std::vector<Chart> result;
    for (const auto& base : paths) {
        result.push_back(compiler.compile(base, stop));
        writeCache(assembled / (std::to_string(result.size()) + ".mesh"), result.back());
    }
    if (result.empty()) {
        throw std::runtime_error("ENC archive contains no base cells: " + source.string());
    }
    if (fingerprint({source}, stop) != key) {
        throw std::runtime_error("ENC archive changed during preprocessing: " + source.string());
    }
    std::ofstream newManifest(assembled / "count");
    newManifest << result.size() << '\n';
    newManifest.close();
    if (!newManifest) {
        throw std::runtime_error("Cannot write ENC archive cache manifest");
    }
    if (fs::exists(group)) {
        fs::rename(group, temporary.path() / "retired");
    }
    fs::rename(assembled, group);
    return result;
}

std::string lowerExtension(const fs::path& path) {
    auto result = path.extension().string();
    for (char& character : result) {
        if (character >= 'A' && character <= 'Z') {
            character = static_cast<char>(character - 'A' + 'a');
        }
    }
    return result;
}

void discoverLocal(const fs::path& input, std::set<fs::path>& local, std::stop_token stop) {
    const auto path = fs::canonical(input);
    if (fs::is_directory(path)) {
        bool found = false;
        for (const auto& item : fs::recursive_directory_iterator(path)) {
            checkStop(stop);
            if (item.is_regular_file() && item.path().extension() == ".000") {
                local.insert(fs::canonical(item.path()));
                found = true;
            }
        }
        if (!found) {
            throw std::runtime_error("No .000 ENC cells in " + path.string());
        }
    } else if (fs::is_regular_file(path) && (path.extension() == ".000" || lowerExtension(path) == ".zip")) {
        local.insert(path);
    } else {
        throw std::runtime_error("Expected an ENC .000 file, ZIP, or directory: " + path.string());
    }
}

} // namespace

fs::path defaultCacheDirectory() {
    const char* xdg = std::getenv("XDG_CACHE_HOME");
    if (xdg && fs::path(xdg).is_absolute()) {
        return fs::path(xdg) / "chartplotter";
    }
    const char* home = std::getenv("HOME");
    if (home && *home) {
        return fs::path(home) / ".cache" / "chartplotter";
    }
    throw std::runtime_error("Set HOME or provide --cache-dir");
}

void streamCharts(const ChartSources& sources, const std::function<void(Chart)>& onChart,
                  const std::function<void(LoadProgress)>& onProgress, std::stop_token stop) {
    ChartLoader loader;
    loader.stream(sources, onChart, onProgress, stop);
}

struct ChartLoader::Impl {
    std::optional<ChartCompiler> compiler;
};

ChartLoader::ChartLoader() : impl_(std::make_unique<Impl>()) {}
ChartLoader::~ChartLoader() = default;

struct NoaaDownloads::Impl {
    struct Result {
        bool ready{};
        std::exception_ptr error;
    };

    Impl(const ChartSources& sources, const std::vector<std::string>& cells, std::stop_token stop)
        : parentStop(stop, [this] { cancellation.request_stop(); }) {
        // Explicit refresh retains the transactional replace-after-prepare path.
        if (sources.offline || sources.refresh || cells.empty()) return;
        const auto directory = sources.cacheDirectory / "noaa";
        fs::create_directories(directory);
        results.resize(cells.size());
        const auto count = std::min<std::size_t>(sources.downloadJobs, cells.size());
        workers.reserve(count);
        for (std::size_t i = 0; i < count; ++i) {
            workers.emplace_back([this, directory, &cells](std::stop_token workerStop) {
                const std::stop_callback cancel(workerStop, [this] { cancellation.request_stop(); });
                const auto token = cancellation.get_token();
                while (!token.stop_requested()) {
                    std::size_t index;
                    {
                        const std::lock_guard lock(mutex);
                        if (next == cells.size()) return;
                        index = next++;
                    }
                    std::exception_ptr error;
                    try {
                        const auto& cell = cells[index];
                        const CacheLock lock((directory / (cell + ".zip")).string() + ".lock", token);
                        downloadNoaaCell(cell, directory, false, token);
                    } catch (...) {
                        error = std::current_exception();
                    }
                    {
                        const std::lock_guard lock(mutex);
                        results[index] = {true, error};
                    }
                    changed.notify_all();
                }
            });
        }
    }

    ~Impl() { cancellation.request_stop(); }

    std::stop_source cancellation;
    std::stop_callback<std::function<void()>> parentStop;
    std::mutex mutex;
    std::condition_variable_any changed;
    std::size_t next{};
    std::vector<Result> results;
    std::vector<std::jthread> workers;
};

NoaaDownloads::NoaaDownloads(const ChartSources& sources, const std::vector<std::string>& cells, std::stop_token stop)
    : impl_(std::make_unique<Impl>(sources, cells, stop)) {}
NoaaDownloads::~NoaaDownloads() = default;

bool NoaaDownloads::wait(std::size_t index) {
    const auto token = impl_->cancellation.get_token();
    if (impl_->results.empty()) return !token.stop_requested();
    std::unique_lock lock(impl_->mutex);
    if (!impl_->changed.wait(lock, token, [&] { return impl_->results[index].ready; }) || token.stop_requested()) {
        return false;
    }
    if (impl_->results[index].error) std::rethrow_exception(impl_->results[index].error);
    return true;
}

bool ChartLoader::warmNoaa(const ChartSources& sources, const std::string& cell, std::stop_token stop) {
    if (stop.stop_requested() || !fs::is_regular_file(sources.cacheDirectory / "noaa" / (cell + ".zip"))) {
        return false;
    }
    if (!impl_->compiler) impl_->compiler.emplace(sources, stop);
    loadNoaa(sources, *impl_->compiler, cell, stop, true);
    return !stop.stop_requested();
}

void ChartLoader::stream(const ChartSources& sources, const std::function<void(Chart)>& onChart,
                         const std::function<void(LoadProgress)>& onProgress, std::stop_token stop) {
    if (stop.stop_requested()) {
        return;
    }

    std::size_t failures = 0;
    std::vector<std::string> errors;
    auto attempt = [&](const auto& work) {
        if (!stop.stop_requested()) {
            try {
                work();
            } catch (const std::exception& error) {
                if (!stop.stop_requested()) {
                    ++failures;
                    constexpr std::size_t displayedErrors = 3;
                    if (errors.size() < displayedErrors) {
                        errors.emplace_back(error.what());
                    }
                }
            }
        }
    };
    auto progress = [&](std::size_t completed, std::size_t total, std::string label = {}) {
        if (onProgress && !stop.stop_requested()) {
            onProgress({completed, total, std::move(label)});
        }
    };

    std::vector<std::string> cells;
    std::set<std::string> seen;
    auto addCell = [&](std::string name) {
        if (seen.insert(name).second) {
            cells.push_back(std::move(name));
        }
    };
    for (const auto& name : sources.noaaCells) {
        attempt([&] { addCell(normalizeNoaaCell(name)); });
    }
    if (sources.area) {
        progress(0, 0, "Finding NOAA cells for this area");
        attempt([&] {
            auto matches = sources.areaUsageBand
                ? noaaCellsForViewport({*sources.area, *sources.areaUsageBand}, sources.cacheDirectory,
                                       sources.refresh, sources.offline, stop)
                : noaaCellsForArea(*sources.area, sources.cacheDirectory, sources.refresh, sources.offline, stop);
            if (matches.empty() && !stop.stop_requested()) {
                throw std::runtime_error("No NOAA ENC cells overlap the requested area");
            }
            for (auto& cell : matches) {
                addCell(std::move(cell));
            }
        });
    }

    std::set<fs::path> local;
    for (const auto& input : sources.localInputs) {
        attempt([&] { discoverLocal(input, local, stop); });
    }
    const std::size_t total = cells.size() + local.size();
    NoaaDownloads downloads(sources, cells, stop);
    auto& compiler = impl_->compiler;
    if (total != 0 && !compiler && !stop.stop_requested()) {
        progress(0, total, "Preparing portrayal catalogue");
        compiler.emplace(sources, stop);
    }
    std::size_t completed = 0;
    for (const auto& name : cells) {
        if (stop.stop_requested()) {
            return;
        }
        progress(completed, total, name);
        std::optional<Chart> result;
        attempt([&] {
            if (downloads.wait(completed)) result = loadNoaa(sources, *compiler, name, stop);
        });
        if (result && !stop.stop_requested()) {
            onChart(std::move(*result));
        }
        ++completed;
    }
    for (const auto& path : local) {
        if (stop.stop_requested()) {
            return;
        }
        progress(completed, total, path.filename().string());
        if (path.extension() == ".000") {
            std::optional<Chart> result;
            attempt([&] { result = loadLocalCell(path, *compiler, stop); });
            if (result && !stop.stop_requested()) {
                onChart(std::move(*result));
            }
        } else {
            std::vector<Chart> archive;
            attempt([&] { archive = loadLocalArchive(path, *compiler, stop); });
            for (auto& entry : archive) {
                if (stop.stop_requested()) {
                    return;
                }
                onChart(std::move(entry));
            }
        }
        ++completed;
    }
    if (stop.stop_requested()) {
        return;
    }
    progress(completed, total);
    if (failures != 0) {
        std::string message = std::to_string(failures) + " chart source(s) could not be prepared";
        for (const auto& error : errors) {
            message += "\n" + error;
        }
        throw std::runtime_error(message);
    }
}

} // namespace chart
