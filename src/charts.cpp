#include "charts.hpp"

#include "cache.hpp"
#include "enc.hpp"
#include "noaa.hpp"

#include <openssl/evp.h>

#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <system_error>

namespace chart {
namespace {

namespace fs = std::filesystem;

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
    explicit CacheLock(const fs::path& file) {
        descriptor_ = ::open(file.c_str(), O_RDONLY | O_CREAT | O_CLOEXEC, 0600);
        if (descriptor_ < 0) {
            throw std::system_error(errno, std::generic_category(), "Open chart cache lock");
        }
        for (;;) {
            if (::flock(descriptor_, LOCK_EX) == 0) {
                break;
            }
            if (errno != EINTR) {
                const int error = errno;
                ::close(descriptor_);
                throw std::system_error(error, std::generic_category(), "Lock chart cache");
            }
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

std::string fingerprint(const std::vector<fs::path>& paths) {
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
    std::array<char, 64 * 1024> buffer{};
    for (const auto& path : paths) {
        const std::string name = path.filename().string();
        const std::string length = std::to_string(fs::file_size(path));
        update(name.c_str(), name.size() + 1);
        update(length.c_str(), length.size() + 1);

        std::ifstream input(path, std::ios::binary);
        if (!input) {
            throw std::runtime_error("Cannot read chart source " + path.string());
        }
        while (input.read(buffer.data(), buffer.size()) || input.gcount() != 0) {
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

Chart compileFile(const fs::path& path) {
    std::cerr << "Preprocessing " << path.filename().string() << '\n';
    return compileEnc(path);
}

Chart loadNoaa(const ChartSources& sources, const fs::path& meshes, const std::string& cell) {
    const auto mesh = meshes / ("noaa-" + cell + ".mesh");
    const CacheLock lock(mesh.string() + ".lock");
    if (!sources.refresh) {
        if (auto cached = cachedChart(mesh)) {
            return std::move(*cached);
        }
    }

    const auto downloads = sources.cacheDirectory / "noaa";
    const auto saved = downloads / (cell + ".zip");
    if (sources.offline && !fs::is_regular_file(saved)) {
        throw std::runtime_error("No downloaded NOAA cell available offline for " + cell);
    }

    auto prepare = [&](const fs::path& zip) {
        const TemporaryDirectory temporary(meshes);
        const auto paths = extractEncArchive(zip, temporary.path());
        const auto base = std::ranges::find_if(paths, [&](const fs::path& path) {
            return path.stem() == cell;
        });
        if (base == paths.end()) {
            throw std::runtime_error("NOAA archive did not contain " + cell + ".000");
        }
        return compileFile(*base);
    };
    auto downloadAndPrepare = [&] {
        fs::create_directories(downloads);
        const TemporaryDirectory temporary(downloads);
        const auto zip = downloadNoaaCell(cell, temporary.path(), true);
        auto result = prepare(zip);
        fs::rename(zip, saved);
        return result;
    };

    Chart result;
    if (!sources.refresh && fs::is_regular_file(saved)) {
        try {
            result = prepare(saved);
        } catch (const std::exception&) {
            if (sources.offline) {
                throw;
            }
            result = downloadAndPrepare();
        }
    } else {
        result = downloadAndPrepare();
    }
    writeCache(mesh, result);
    return result;
}

Chart loadLocalCell(const fs::path& source, const fs::path& meshes) {
    const std::string key = fingerprint(localCellUpdates(source));
    const auto mesh = meshes / ("cell-" + key + ".mesh");
    if (auto cached = cachedChart(mesh)) {
        return std::move(*cached);
    }
    auto result = compileFile(source);
    if (fingerprint(localCellUpdates(source)) != key) {
        throw std::runtime_error("ENC cell changed during preprocessing: " + source.string());
    }
    writeCache(mesh, result);
    return result;
}

std::vector<Chart> loadLocalArchive(const fs::path& source, const fs::path& meshes) {
    const std::string key = fingerprint({source});
    const auto group = meshes / ("archive-" + key);
    const CacheLock lock(group.string() + ".lock");
    std::ifstream manifest(group / "count");
    std::size_t count{};
    if (manifest >> count && count > 0 && count <= 100'000) {
        std::vector<Chart> result;
        for (std::size_t index = 1; index <= count; ++index) {
            auto cached = cachedChart(group / (std::to_string(index) + ".mesh"));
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
    auto paths = extractEncArchive(source, temporary.path() / "source");
    std::ranges::sort(paths);
    std::vector<Chart> result;
    for (const auto& base : paths) {
        result.push_back(compileFile(base));
        writeCache(assembled / (std::to_string(result.size()) + ".mesh"), result.back());
    }
    if (result.empty()) {
        throw std::runtime_error("ENC archive contains no base cells: " + source.string());
    }
    if (fingerprint({source}) != key) {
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

std::vector<Chart> loadCharts(const ChartSources& sources) {
    const auto meshes = sources.cacheDirectory / "meshes" / CHART_CACHE_VERSION;
    fs::create_directories(meshes);
    std::vector<Chart> result;
    std::set<std::string> cells;
    for (const auto& cell : sources.noaaCells) {
        const auto name = normalizeNoaaCell(cell);
        if (cells.insert(name).second) {
            result.push_back(loadNoaa(sources, meshes, name));
        }
    }

    std::set<fs::path> local;
    for (const auto& input : sources.localInputs) {
        const auto path = fs::canonical(input);
        if (fs::is_directory(path)) {
            bool found = false;
            for (const auto& item : fs::recursive_directory_iterator(path)) {
                if (item.is_regular_file() && item.path().extension() == ".000") {
                    local.insert(fs::canonical(item.path()));
                    found = true;
                }
            }
            if (!found) {
                throw std::runtime_error("No .000 ENC cells in " + path.string());
            }
        } else if (fs::is_regular_file(path) &&
                   (path.extension() == ".000" || lowerExtension(path) == ".zip")) {
            local.insert(path);
        } else {
            throw std::runtime_error("Expected an ENC .000 file, ZIP, or directory: " + path.string());
        }
    }
    for (const auto& path : local) {
        if (path.extension() == ".000") {
            result.push_back(loadLocalCell(path, meshes));
        } else {
            for (auto& entry : loadLocalArchive(path, meshes)) {
                result.push_back(std::move(entry));
            }
        }
    }
    return result;
}

} // namespace chart
