#pragma once

#include "relief_mesh.hpp"

#include <compare>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

namespace chart {

class PreparationPool;

// A square in the standard Web Mercator grid. X wraps, Y increases southward.
struct ReliefTile {
    int zoom{};
    int x{};
    int y{};
    auto operator<=>(const ReliefTile&) const = default;
};

struct ReliefSelection {
    std::vector<ReliefTile> visible;
    std::vector<ReliefTile> nearby;
};

[[nodiscard]] Bounds reliefTileBounds(ReliefTile tile);
[[nodiscard]] ReliefSelection selectReliefTiles(View view, Point logicalSize, unsigned prefetchNm);

struct ReliefUpdate {
    std::vector<ReliefTile> visible;
    std::vector<std::pair<ReliefTile, std::shared_ptr<const ReliefMesh>>> meshes;
    bool ready{};
};

struct EncReliefCell {
    std::string name;
    Bounds bounds;
    EncSource source;
    std::uint32_t compilationScale{};
    std::uint32_t usageBand{};
};

class ReliefLoader {
public:
    ReliefLoader(PreparationPool& preparation, std::filesystem::path cacheDirectory,
                 bool offline, bool viewportOnly,
                 unsigned prefetchNm, std::function<void()> wake = {});
    ~ReliefLoader();

    // Returns true when the set of visible tiles changes.
    bool requestViewport(View view, Point logicalSize, bool encBusy, bool enabled,
                         std::span<const EncReliefCell> encCells = {});
    [[nodiscard]] std::optional<ReliefUpdate> take();
    void wait();
    void cancel();

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace chart
