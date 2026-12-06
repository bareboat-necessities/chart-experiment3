#include "charts.hpp"

#include "cache.hpp"
#include "catalogue.hpp"
#include "enc.hpp"
#include "noaa.hpp"
#include "preparation_pool.hpp"

#include <openssl/evp.h>

#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <deque>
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
#include <syncstream>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <utility>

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
            // Retry quickly at first: most holders finish a cache read within a few milliseconds.
            auto delay = std::chrono::microseconds(500);
            while (::flock(descriptor_, mode) != 0) {
                const int error = errno;
                checkStop(stop);
                if (error == EWOULDBLOCK) {
                    std::this_thread::sleep_for(delay);
                    delay = std::min<std::chrono::microseconds>(delay * 2, std::chrono::milliseconds(20));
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

struct PreparationResult {
    std::optional<Chart> chart{};
    std::exception_ptr error{};
    bool warmed{};
    bool downloadFailed{};
};

// Keep at most one window of results resident. Results are published as
// soon as they finish, so one slow cell no longer holds back charts that are
// ready; the renderer orders charts by scale itself. The window starts at the
// first unpublished cell. The coordinator owns all callbacks and waits for
// queued jobs before releasing their inputs.
class PreparationWindow {
public:
    explicit PreparationWindow(PreparationPool& pool)
        : pool_(pool), results_(pool.size()), submitted_(pool.size()) {}

    ~PreparationWindow() {
        std::unique_lock lock(mutex_);
        changed_.wait(lock, [&] { return running_ == 0; });
    }

    void wake() {
        const std::lock_guard lock(mutex_);
        ++generation_;
        changed_.notify_all();
    }

    template <class Prepare>
    void post(std::size_t index, PreparationPriority priority, Prepare prepare) {
        {
            const std::lock_guard lock(mutex_);
            ++running_;
        }
        try {
            pool_.post(priority, [this, index, prepare = std::move(prepare)]() mutable {
                PreparationResult result;
                try {
                    result = prepare();
                } catch (...) {
                    result.error = std::current_exception();
                }
                const std::lock_guard lock(mutex_);
                results_[index % results_.size()] = std::move(result);
                --running_;
                ++generation_;
                changed_.notify_all();
            });
        } catch (...) {
            const std::lock_guard lock(mutex_);
            --running_;
            throw;
        }
    }

    // submit returns false for inputs still being downloaded, and deliver
    // returns false if an error requires trying a fresh source archive.
    template <class Submit, class Deliver>
    void run(std::size_t count, std::stop_token stop, Submit submit, Deliver deliver) {
        const auto window = submitted_.size();
        std::vector<bool> delivered(count);
        for (std::size_t first = 0; first < count && !stop.stop_requested();) {
            const auto generation = currentGeneration();
            const auto end = std::min(count, first + window);
            for (std::size_t index = first; index < end && !stop.stop_requested(); ++index) {
                const auto slot = index % window;
                if (!delivered[index] && !submitted_[slot]) submitted_[slot] = submit(index);
            }
            std::optional<std::pair<std::size_t, PreparationResult>> ready;
            {
                std::unique_lock lock(mutex_);
                for (std::size_t index = first; index < end && !stop.stop_requested(); ++index) {
                    auto& result = results_[index % window];
                    if (!delivered[index] && result) {
                        ready.emplace(index, std::move(*result));
                        result.reset();
                        break;
                    }
                }
                if (!ready) {
                    changed_.wait(lock, stop, [&] { return generation_ != generation; });
                    continue;
                }
            }
            submitted_[ready->first % window] = false;
            if (deliver(ready->first, std::move(ready->second))) {
                delivered[ready->first] = true;
                while (first < count && delivered[first]) ++first;
            }
        }
    }

    void fail(std::size_t index, std::exception_ptr error) {
        const std::lock_guard lock(mutex_);
        results_[index % results_.size()] = PreparationResult{.error = std::move(error), .downloadFailed = true};
    }

private:
    std::size_t currentGeneration() {
        const std::lock_guard lock(mutex_);
        return generation_;
    }

    PreparationPool& pool_;
    std::mutex mutex_;
    std::condition_variable_any changed_;
    std::vector<std::optional<PreparationResult>> results_;
    std::vector<bool> submitted_;
    std::size_t running_{};
    std::size_t generation_{};
};

// A refresh downloads into <cell>.refresh beside the cached archive, under the
// cell's lock. An interrupted transfer leaves its partial file there for the
// next refresh to resume. An archive staged there is removed unless committed.
class RefreshStaging {
public:
    RefreshStaging(const fs::path& directory, const std::string& id)
        : path_(directory / (id + ".refresh")), archive_(path_ / (id + ".zip")) {
        fs::create_directories(path_);
    }
    ~RefreshStaging() {
        discardNoaaCell(archive_);
        // Succeeds only once no partial download remains.
        std::error_code ignored;
        fs::remove(path_, ignored);
    }
    RefreshStaging(const RefreshStaging&) = delete;
    RefreshStaging& operator=(const RefreshStaging&) = delete;
    const fs::path& path() const { return path_; }

private:
    fs::path path_;
    fs::path archive_;
};

struct StagedNoaaCell {
    // A conditional refresh returns the cached archive if NOAA has not
    // changed it. Replacing a damaged archive downloads it whole.
    StagedNoaaCell(const fs::path& directory, const std::string& id, std::shared_ptr<CacheLock> held,
                   std::stop_token stop, bool conditional)
        : lock(std::move(held)), staging(directory, id),
          archive(downloadNoaaCell(id, staging.path(), true, stop,
                                   conditional ? directory / (id + ".zip") : fs::path{})) {}

    // Declared first, so the lock is released after the staging directory is cleaned.
    std::shared_ptr<CacheLock> lock;
    RefreshStaging staging;
    fs::path archive;
};

struct DownloadResult {
    std::shared_ptr<const StagedNoaaCell> staged;
    std::exception_ptr error;
};

// Network operations run separately from the shared CPU workers. Refreshes
// retain their cell lock and a private ZIP until preparation commits it.
class NoaaDownloads {
public:
    NoaaDownloads(const ChartSources& sources, const std::vector<std::string>& cells, std::size_t window,
                  PreparationWindow& preparation, std::stop_token stop, const CellCancellation* skip = nullptr)
        : directory_(sources.cacheDirectory / "noaa"), cells_(cells), preparation_(preparation), skip_(skip),
          parentStop_(stop, [this] { cancellation_.request_stop(); }),
          refresh_(sources.refresh), offline_(sources.offline),
          ahead_(refresh_ ? window : window + sources.downloadJobs),
          limit_(std::min(ahead_, cells.size())), results_(offline_ ? 0 : cells.size()) {
        fs::create_directories(directory_);
        if (offline_) return;
        const auto count = std::min<std::size_t>(std::max(1u, sources.downloadJobs), cells.size());
        workers_.reserve(count);
        for (std::size_t i = 0; i < count; ++i) {
            workers_.emplace_back([this](std::stop_token stop) { download(stop); });
        }
    }
    ~NoaaDownloads() { cancellation_.request_stop(); }

    std::optional<DownloadResult> take(std::size_t index) {
        if (offline_) return DownloadResult{};
        const std::lock_guard lock(mutex_);
        return std::exchange(results_[index], std::nullopt);
    }

    void advance(std::size_t completed) {
        if (offline_) return;
        const std::lock_guard lock(mutex_);
        limit_ = std::min(ahead_ + completed, cells_.size());
        changed_.notify_all();
    }

    void replace(std::size_t index) {
        const std::lock_guard lock(mutex_);
        retries_.push_back(index);
        changed_.notify_one();
    }

private:
    void download(std::stop_token stop) {
        const std::stop_callback cancel(stop, [this] { cancellation_.request_stop(); });
        const auto token = cancellation_.get_token();
        for (;;) {
            std::size_t index;
            bool refresh = refresh_;
            bool replace = false;
            {
                std::unique_lock lock(mutex_);
                if (!changed_.wait(lock, token, [&] { return !retries_.empty() || next_ < limit_; })) return;
                if (token.stop_requested()) return;
                if (retries_.empty()) {
                    index = next_++;
                } else {
                    index = retries_.front();
                    retries_.pop_front();
                    refresh = true;
                    replace = true;
                }
            }
            DownloadResult result;
            if (skip_ && skip_->cancelled(cells_[index])) {
                // The view moved away before this download started.
                {
                    const std::lock_guard lock(mutex_);
                    results_[index] = std::move(result);
                }
                preparation_.wake();
                continue;
            }
            try {
                const auto& cell = cells_[index];
                const auto saved = directory_ / (cell + ".zip");
                // Leaving the view stops this cell's transfer as well as the
                // batch's. A stopped transfer resumes from its partial file.
                std::stop_source either;
                const std::stop_callback batchStop(token, [&either] { either.request_stop(); });
                std::optional<std::stop_callback<std::function<void()>>> cellStop;
                if (skip_) cellStop.emplace(skip_->token(cell), [&either] { either.request_stop(); });
                const auto cellToken = either.get_token();
                auto lock = std::make_shared<CacheLock>(saved.string() + ".lock", cellToken);
                if (refresh && fs::is_regular_file(saved)) {
                    result.staged = std::make_shared<StagedNoaaCell>(directory_, cell, std::move(lock), cellToken,
                                                                     !replace);
                } else {
                    // Keep the first validated download if movement cancels preparation.
                    downloadNoaaCell(cell, directory_, false, cellToken);
                }
            } catch (...) {
                result.error = std::current_exception();
            }
            {
                const std::lock_guard lock(mutex_);
                results_[index] = std::move(result);
            }
            preparation_.wake();
        }
    }

    const fs::path directory_;
    const std::vector<std::string>& cells_;
    PreparationWindow& preparation_;
    const CellCancellation* skip_;
    std::stop_source cancellation_;
    std::stop_callback<std::function<void()>> parentStop_;
    const bool refresh_;
    const bool offline_;
    const std::size_t ahead_;
    std::size_t limit_;
    std::size_t next_{};
    std::mutex mutex_;
    std::condition_variable_any changed_;
    std::deque<std::size_t> retries_;
    std::vector<std::optional<DownloadResult>> results_;
    std::vector<std::jthread> workers_;
};

std::optional<Chart> cachedChart(const fs::path& file) {
    if (!fs::exists(file)) {
        return std::nullopt;
    }
    try {
        return readCache(file);
    } catch (const std::exception& error) {
        std::osyncstream(std::cerr) << file << ": " << error.what() << "\nRebuilding chart cache\n";
        return std::nullopt;
    }
}

std::vector<fs::path> localCellUpdates(const fs::path& base) {
    std::vector<fs::path> inputs;
    const auto parent = base.has_parent_path() ? base.parent_path() : fs::path{"."};
    for (const auto& item : fs::directory_iterator(parent)) {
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

std::string hashSources(const std::vector<fs::path>& paths, std::stop_token stop, std::string_view context) {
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

// Identity of the inputs as the file system reports it. Equal identities mean
// the files were not rewritten, so their stored digest still applies. The
// change time catches rewrites that restore the modification time; a rename
// also updates it, which costs one extra hash after a download is committed.
std::optional<std::string> sourceIdentity(const std::vector<fs::path>& paths, std::string_view context) {
    std::string identity = "sources-v2\n";
    identity += context;
    const auto nanoseconds = [](const timespec& time) {
        return static_cast<unsigned long long>(static_cast<long long>(time.tv_sec) * 1'000'000'000LL + time.tv_nsec);
    };
    for (const auto& path : paths) {
        struct stat info {};
        if (::stat(path.c_str(), &info) != 0 || !S_ISREG(info.st_mode)) return std::nullopt;
        identity += '\n';
        identity += path.filename().string();
        identity += '\0';
        for (const auto value : {static_cast<unsigned long long>(info.st_dev),
                                 static_cast<unsigned long long>(info.st_ino),
                                 static_cast<unsigned long long>(info.st_size),
                                 nanoseconds(info.st_mtim), nanoseconds(info.st_ctim)}) {
            identity += ' ';
            identity += std::to_string(value);
        }
    }
    return identity;
}

bool hexDigest(std::string_view text) {
    return text.size() == 64 && text.find_first_not_of("0123456789abcdef") == std::string_view::npos;
}

// A whole-file SHA-256 of a large ZIP is slow on a Raspberry Pi, and loads ran
// it on every start and again after preparation. Keep each digest in memory
// and in the cache, keyed by the files' identity, so unchanged sources are
// hashed once. The digest itself is unchanged, so existing mesh caches remain valid.
std::string fingerprint(const std::vector<fs::path>& paths, std::stop_token stop, std::string_view context = {},
                        const fs::path& cacheDirectory = {}) {
    if (paths.empty()) return hashSources(paths, stop, context);
    const auto identity = sourceIdentity(paths, context);
    if (!identity) return hashSources(paths, stop, context);

    static std::mutex mutex;
    static std::unordered_map<std::string, std::string> remembered;
    {
        const std::scoped_lock lock(mutex);
        if (const auto found = remembered.find(*identity); found != remembered.end()) return found->second;
    }
    fs::path stored;
    if (!cacheDirectory.empty()) {
        stored = cacheDirectory / "fingerprints" / hashSources({}, stop, *identity);
        std::ifstream input(stored);
        std::string digest;
        if (input >> digest && hexDigest(digest)) {
            const std::scoped_lock lock(mutex);
            remembered.insert_or_assign(*identity, digest);
            return digest;
        }
    }
    auto digest = hashSources(paths, stop, context);
    // Remember the digest only if the files did not change while being read.
    if (sourceIdentity(paths, context) != identity) return digest;
    {
        const std::scoped_lock lock(mutex);
        remembered.insert_or_assign(*identity, digest);
    }
    if (!stored.empty()) {
        std::error_code error;
        fs::create_directories(stored.parent_path(), error);
        auto partial = stored;
        partial += ".partial-" + std::to_string(::getpid()) + "-" +
                   std::to_string(std::hash<std::thread::id>{}(std::this_thread::get_id()));
        if (!error) {
            std::ofstream output(partial, std::ios::trunc);
            output << digest << '\n';
            output.close();
            if (output) fs::rename(partial, stored, error);
            if (!output || error) fs::remove(partial, error);
        }
    }
    return digest;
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
    return hashSources({}, stop, key.str());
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
    ChartCompiler(const ChartSources& sources, std::stop_token stop)
        : portrayal_(sources.portrayal), cacheDirectory_(sources.cacheDirectory) {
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
    const fs::path& cacheDirectory() const { return cacheDirectory_; }
    bool basicPortrayal() const { return !catalogue_; }

    std::optional<Chart> read(const fs::path& mesh) const {
        auto result = cachedChart(mesh);
        if (result && catalogue_) {
            result->atlas = catalogue_->atlas();
        }
        return result;
    }

    Chart compile(const fs::path& path, std::stop_token stop) const {
        checkStop(stop);
        std::osyncstream(std::cerr) << "Preprocessing " << path.filename().string() << '\n';
        if (catalogue_) {
            auto result = catalogue_->compile(path, settingsFor(portrayal_, path), stop, portrayal_);
            result.atlas = catalogue_->atlas();
            return result;
        }
        return compileEnc(path, stop);
    }

private:
    NativePortrayalOptions portrayal_;
    fs::path cacheDirectory_;
    std::optional<CatalogueCompiler> catalogue_;
    fs::path meshes_;
};

std::optional<Chart> loadNoaa(const ChartSources& sources, const ChartCompiler& compiler, const std::string& cell,
                              std::stop_token stop, const StagedNoaaCell* staged = nullptr, bool warmOnly = false) {
    const auto& meshes = compiler.meshes();
    const auto downloads = sources.cacheDirectory / "noaa";
    const auto saved = downloads / (cell + ".zip");
    std::optional<CacheLock> lock;
    if (!staged) lock.emplace(saved.string() + ".lock", stop);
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

    const auto& zip = staged ? staged->archive : saved;
    const auto key = fingerprint({zip}, stop, {}, sources.cacheDirectory);
    // A refresh that NOAA answered as unchanged keeps the cached archive, so its mesh still applies.
    const bool unchanged = staged && staged->archive == saved;
    auto prepare = [&]() -> std::optional<Chart> {
        const auto mesh = meshes / ("noaa-" + cell + '-' + key + ".mesh");
        if (!sources.refresh || unchanged) {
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
    auto result = prepare();
    checkStop(stop);
    // An unchanged refresh returns the cached archive itself.
    if (staged) commitNoaaCell(staged->archive, saved);
    if (result) result->encSource = {saved, std::nullopt, key};
    return result;
}

Chart loadLocalCell(const fs::path& source, const ChartCompiler& compiler, std::stop_token stop) {
    const std::string key = fingerprint(localCellUpdates(source), stop, {}, compiler.cacheDirectory());
    const auto mesh = compiler.meshes() / ("cell-" + key + ".mesh");
    const CacheLock lock(mesh.string() + ".lock", stop);
    if (auto cached = compiler.read(mesh)) {
        cached->encSource = {source, std::nullopt, key};
        return std::move(*cached);
    }
    auto result = compiler.compile(source, stop);
    if (fingerprint(localCellUpdates(source), stop, {}, compiler.cacheDirectory()) != key) {
        throw std::runtime_error("ENC cell changed during preprocessing: " + source.string());
    }
    writeCache(mesh, result);
    result.encSource = {source, std::nullopt, key};
    return result;
}

std::vector<Chart> loadLocalArchive(const fs::path& source, const ChartCompiler& compiler,
                                    PreparationPool& pool, std::stop_token stop) {
    const auto& meshes = compiler.meshes();
    const std::string key = fingerprint({source}, stop, {}, compiler.cacheDirectory());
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
            cached->encSource = {source, index - 1, key};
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
    // Cells finish in any order; keep the archive's order for the manifest.
    std::vector<std::optional<Chart>> prepared(paths.size());
    PreparationWindow batch(pool);
    batch.run(paths.size(), stop, [&](std::size_t index) {
        batch.post(index, PreparationPriority::visibleChart, [&, index] {
            auto entry = compiler.compile(paths[index], stop);
            writeCache(assembled / (std::to_string(index + 1) + ".mesh"), entry);
            entry.encSource = {source, index, key};
            return PreparationResult{.chart = std::move(entry)};
        });
        return true;
    }, [&](std::size_t index, PreparationResult entry) {
        if (entry.error) std::rethrow_exception(entry.error);
        prepared[index] = std::move(entry.chart);
        return true;
    });
    checkStop(stop);
    std::vector<Chart> result;
    result.reserve(prepared.size());
    for (auto& entry : prepared) {
        if (entry) result.push_back(std::move(*entry));
    }
    if (result.empty()) {
        throw std::runtime_error("ENC archive contains no base cells: " + source.string());
    }
    if (fingerprint({source}, stop, {}, compiler.cacheDirectory()) != key) {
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

std::vector<fs::path> encSourceFiles(const EncSource& source) {
    if (source.path.empty()) return {};
    if (source.path.extension() == ".000") return localCellUpdates(source.path);
    return {source.path};
}

std::string encSourcesFingerprint(const std::vector<fs::path>& paths, std::stop_token stop,
                                  std::string_view context, const fs::path& cacheDirectory) {
    return fingerprint(paths, stop, context, cacheDirectory);
}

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

CellCancellation::CellCancellation(const std::vector<std::string>& cells) {
    for (const auto& cell : cells) cells_.try_emplace(cell);
}

void CellCancellation::keepOnly(const std::vector<std::string>& keep) {
    const std::unordered_set<std::string_view> wanted(keep.begin(), keep.end());
    const std::lock_guard lock(mutex_);
    for (auto& [cell, source] : cells_) {
        if (!wanted.contains(cell) && cancelled_.insert(cell).second) source.request_stop();
    }
}

bool CellCancellation::cancelled(const std::string& cell) const {
    const std::lock_guard lock(mutex_);
    return cancelled_.contains(cell);
}

std::stop_token CellCancellation::token(const std::string& cell) const {
    const std::lock_guard lock(mutex_);
    const auto found = cells_.find(cell);
    return found == cells_.end() ? std::stop_token{} : found->second.get_token();
}

void streamCharts(const ChartSources& sources, const std::function<void(Chart)>& onChart,
                  const std::function<void(LoadProgress)>& onProgress, std::stop_token stop,
                  PreparationPool* pool) {
    std::optional<PreparationPool> owned;
    if (!pool) pool = &owned.emplace();
    ChartLoader loader(*pool);
    loader.stream(sources, onChart, onProgress, stop);
}

struct ChartLoader::Impl {
    explicit Impl(PreparationPool& workers) : pool(workers) {}

    PreparationPool& pool;
    std::optional<ChartCompiler> compiler;

    const ChartCompiler& prepareCompiler(const ChartSources& sources, std::stop_token stop,
                                         PreparationPriority priority) {
        if (!compiler) pool.submit(priority, [&] { compiler.emplace(sources, stop); }).get();
        return *compiler;
    }
};

ChartLoader::ChartLoader(PreparationPool& pool) : impl_(std::make_unique<Impl>(pool)) {}
ChartLoader::~ChartLoader() = default;

namespace {

template <class EnsureCompiler, class Deliver>
void prepareNoaa(PreparationPool& pool, const ChartSources& sources, const std::vector<std::string>& cells,
                 std::stop_token stop, bool warmOnly, EnsureCompiler ensureCompiler, Deliver deliver,
                 CellCancellation* cancellation = nullptr) {
    if (cells.empty() || stop.stop_requested()) return;
    std::vector<bool> retried(cells.size());
    PreparationWindow batch(pool);
    NoaaDownloads downloads(sources, cells, pool.size(), batch, stop, cancellation);
    const auto priority = warmOnly ? PreparationPriority::nearbyChart : PreparationPriority::visibleChart;
    const auto& compiler = ensureCompiler(priority);
    std::size_t delivered = 0;
    batch.run(cells.size(), stop, [&](std::size_t index) {
        auto source = downloads.take(index);
        if (!source) return false;
        if (source->error) {
            batch.fail(index, std::move(source->error));
            return true;
        }
        batch.post(index, priority, [&, index, staged = std::move(source->staged)] {
            checkStop(stop);
            const auto& cell = cells[index];
            if (warmOnly && !fs::is_regular_file(sources.cacheDirectory / "noaa" / (cell + ".zip"))) {
                return PreparationResult{};
            }
            if (!cancellation) {
                return PreparationResult{.chart = loadNoaa(sources, compiler, cell, stop, staged.get(), warmOnly),
                                         .warmed = warmOnly};
            }
            // Stop with the batch or when the view no longer shows this cell.
            std::stop_source either;
            const std::stop_callback batchStop(stop, [&] { either.request_stop(); });
            const std::stop_callback cellStop(cancellation->token(cell), [&] { either.request_stop(); });
            try {
                return PreparationResult{
                    .chart = loadNoaa(sources, compiler, cell, either.get_token(), staged.get(), warmOnly),
                    .warmed = warmOnly};
            } catch (...) {
                if (!stop.stop_requested() && cancellation->cancelled(cell)) return PreparationResult{};
                throw;
            }
        });
        return true;
    }, [&](std::size_t index, PreparationResult result) {
        if (cancellation && cancellation->cancelled(cells[index])) {
            // The view moved away; its chart is no longer wanted.
            result = {};
        } else if (result.error && !result.downloadFailed && !warmOnly && !sources.offline &&
            !sources.refresh && !retried[index]) {
            retried[index] = true;
            downloads.replace(index);
            return false;
        }
        deliver(index, std::move(result));
        downloads.advance(++delivered);
        return true;
    });
}

} // namespace

void ChartLoader::warmNoaa(const ChartSources& sources, const std::vector<std::string>& cells,
                           const std::function<void(const std::string&)>& onWarmed, std::stop_token stop) {
    if (cells.empty() || stop.stop_requested()) return;
    if (!impl_->compiler && sources.offline && std::ranges::none_of(cells, [&](const auto& cell) {
        return fs::is_regular_file(sources.cacheDirectory / "noaa" / (cell + ".zip"));
    })) return;
    bool reportedFailure = false;
    prepareNoaa(impl_->pool, sources, cells, stop, true,
        [&](PreparationPriority priority) -> const ChartCompiler& {
            return impl_->prepareCompiler(sources, stop, priority);
        },
        [&](std::size_t index, PreparationResult result) {
            if (result.error && !reportedFailure) {
                try {
                    std::rethrow_exception(result.error);
                } catch (const std::exception& failure) {
                    std::osyncstream(std::cerr) << "ENC preparation: " << failure.what() << '\n';
                    reportedFailure = true;
                }
            }
            if (result.warmed) onWarmed(cells[index]);
        });
}

void ChartLoader::stream(const ChartSources& sources, const std::function<void(Chart)>& onChart,
                         const std::function<void(LoadProgress)>& onProgress, std::stop_token stop,
                         CellCancellation* cancellation) {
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
    std::size_t completed = 0;
    const auto ensureCompiler = [&](PreparationPriority priority) -> const ChartCompiler& {
        if (!impl_->compiler) progress(completed, total, "Preparing portrayal catalogue");
        return impl_->prepareCompiler(sources, stop, priority);
    };
    const auto publish = [&](PreparationResult result) {
        if (result.error) {
            attempt([&] { std::rethrow_exception(result.error); });
        } else if (result.chart && !stop.stop_requested()) {
            onChart(std::move(*result.chart));
        }
        ++completed;
    };
    if (!cells.empty() && !stop.stop_requested()) {
        prepareNoaa(impl_->pool, sources, cells, stop, false,
            [&](PreparationPriority priority) -> const ChartCompiler& {
                const auto& compiler = ensureCompiler(priority);
                progress(completed, total, cells.front());
                return compiler;
            },
            [&](std::size_t index, PreparationResult result) {
                publish(std::move(result));
                if (index + 1 < cells.size()) progress(completed, total, cells[index + 1]);
            }, cancellation);
    }
    const std::vector<fs::path> paths(local.begin(), local.end());
    for (std::size_t index = 0; index < paths.size() && !stop.stop_requested();) {
        const auto& compiler = ensureCompiler(PreparationPriority::visibleChart);
        const auto& path = paths[index];
        progress(completed, total, path.filename().string());
        if (path.extension() != ".000") {
            std::vector<Chart> archive;
            attempt([&] { archive = loadLocalArchive(path, compiler, impl_->pool, stop); });
            for (auto& entry : archive) {
                if (stop.stop_requested()) return;
                onChart(std::move(entry));
            }
            ++completed;
            ++index;
            continue;
        }

        // A ZIP can contain many independent cells of its own. Orchestrate
        // each ZIP on the caller so it can use the same worker pool.
        const auto first = index;
        while (index < paths.size() && paths[index].extension() == ".000") ++index;
        const auto count = index - first;
        PreparationWindow batch(impl_->pool);
        batch.run(count, stop, [&](std::size_t offset) {
            batch.post(offset, PreparationPriority::visibleChart, [&, offset] {
                return PreparationResult{.chart = loadLocalCell(paths[first + offset], compiler, stop)};
            });
            return true;
        }, [&](std::size_t offset, PreparationResult result) {
            publish(std::move(result));
            if (offset + 1 < count) progress(completed, total, paths[first + offset + 1].filename().string());
            return true;
        });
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
