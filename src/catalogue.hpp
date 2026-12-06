#pragma once

#include "chart.hpp"
#include "native_portrayal_options.hpp"

#include <palette.hpp>
#include <portrayal_settings.hpp>

#include <filesystem>
#include <memory>
#include <stop_token>
#include <string_view>

namespace chart {

// Download the pinned IHO catalogue if it is missing, then build its compiled
// rules and every palette's atlas in the cache. Later runs then need no
// network access for portrayal. Returns the number of atlases built.
int prepareCatalogue(const std::filesystem::path& cacheDirectory, const std::filesystem::path& catalogue,
                     bool offline, std::stop_token stop = {});

// One verified atlas is shared by the prepared cells in an application session.
class CatalogueCompiler {
public:
    CatalogueCompiler(const std::filesystem::path& cacheDirectory,
                      const std::filesystem::path& catalogue, bool offline, ChartPalette palette,
                      std::stop_token stop);
    ~CatalogueCompiler();

    Chart compile(const std::filesystem::path& base, const PortrayalSettings& settings,
                  std::stop_token stop, const NativePortrayalOptions& portrayal) const;
    [[nodiscard]] std::shared_ptr<const SymbolAtlas> atlas() const;
    [[nodiscard]] std::string_view atlasDigest() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace chart
