#pragma once

#include "chart.hpp"

#include <memory>

struct SDL_Window;

namespace chart {

class Renderer {
public:
    // The window and charts outlive the renderer. Chart tiles remain immutable.
    Renderer(SDL_Window* window, const std::vector<Chart>& charts);
    ~Renderer();

    Renderer(const Renderer&) = delete;
    Renderer& operator=(const Renderer&) = delete;

    bool draw(View view);
    void resize();
    [[nodiscard]] std::string deviceName() const;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace chart
