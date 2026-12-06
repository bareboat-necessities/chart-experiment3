#pragma once

#include "raster.hpp"

#include <memory>
#include <optional>
#include <vector>

struct SDL_Window;

namespace chart {

struct ReliefMesh;

struct RendererOptions {
    // Zero uses the automatic sample count for the current view.
    unsigned samples{};
    unsigned cacheMiB{128};
    // Present the newest finished frame at each refresh when the surface
    // supports it, instead of queueing frames in order.
    bool mailbox{};
    bool profile{};
};

class Renderer {
public:
    explicit Renderer(SDL_Window* window, RendererOptions options = {});
    ~Renderer();

    Renderer(const Renderer&) = delete;
    Renderer& operator=(const Renderer&) = delete;

    // The window outlives the renderer. Register immutable charts on the render
    // thread and unregister them before modifying or destroying them.
    void addChart(const Chart& chart);
    void removeChart(const Chart& chart);
    void setRelief(std::vector<std::shared_ptr<const ReliefMesh>> meshes);
    // Copy the north-up RGBA image and present it over the native charts.
    void setRaster(const Raster& raster);
    void clearRaster();
    // Capture the next successfully presented frame on the render thread.
    void requestSnapshot();
    [[nodiscard]] std::optional<Raster> takeSnapshot();
    bool draw(View view);
    void resize();
    [[nodiscard]] std::string deviceName() const;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace chart
