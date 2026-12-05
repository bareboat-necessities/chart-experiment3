#pragma once

#include "chart.hpp"

#include <palette.hpp>
#include <portrayal_settings.hpp>

#include <filesystem>
#include <memory>
#include <stop_token>
#include <string_view>

namespace chart {

// One verified atlas is shared by the prepared cells in an application session.
class CatalogueCompiler {
public:
    CatalogueCompiler(const std::filesystem::path& cacheDirectory,
                      const std::filesystem::path& catalogue, bool offline, ChartPalette palette);
    ~CatalogueCompiler();

    Chart compile(const std::filesystem::path& base, const PortrayalSettings& settings,
                  std::stop_token stop = {});
    [[nodiscard]] std::shared_ptr<const SymbolAtlas> atlas() const;
    [[nodiscard]] std::string_view atlasDigest() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace chart
