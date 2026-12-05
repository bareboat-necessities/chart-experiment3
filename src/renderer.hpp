#pragma once

#include "chart.hpp"

#include <memory>

struct SDL_Window;

namespace chart {

struct Raster;

class Renderer {
public:
    explicit Renderer(SDL_Window* window);
    ~Renderer();

    Renderer(const Renderer&) = delete;
    Renderer& operator=(const Renderer&) = delete;

    // The window and registered charts outlive the renderer. Register immutable
    // charts on the render thread so resident GPU geometry can be reused.
    void addChart(const Chart& chart);
    // Copy the north-up RGBA image and present it over the native charts.
    void setRaster(const Raster& raster);
    void clearRaster();
    bool draw(View view);
    void resize();
    [[nodiscard]] std::string deviceName() const;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace chart
