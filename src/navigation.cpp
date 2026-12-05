#include "navigation.hpp"

namespace chart {

void Navigation::setViewport(Point viewport) {
    viewport_ = {std::max(1.0, viewport.x), std::max(1.0, viewport.y)};
    constrain();
}

void Navigation::fit(Bounds bounds, Point viewport, double viewportFraction) {
    setViewport(viewport);
    view_.center = bounds.center();
    const double usableWidth = std::max(1.0, viewport_.x * viewportFraction);
    const double usableHeight = std::max(1.0, viewport_.y * viewportFraction);
    view_.metersPerPixel = std::max({
        (bounds.east - bounds.west) / usableWidth,
        (bounds.north - bounds.south) / usableHeight,
        viewportFraction == 1.0 ? 0.025 : 0.25
    });
    constrain();
}

void Navigation::restore(View view, Point viewport) {
    view_ = view;
    setViewport(viewport);
}

Point Navigation::worldAt(Point screen) const {
    return {view_.center.x + (screen.x - viewport_.x * 0.5) * view_.metersPerPixel,
            view_.center.y - (screen.y - viewport_.y * 0.5) * view_.metersPerPixel};
}

void Navigation::pan(Point pixels) {
    view_.center.x -= pixels.x * view_.metersPerPixel;
    view_.center.y += pixels.y * view_.metersPerPixel;
    constrain();
}

void Navigation::zoom(double factor, Point anchor) {
    transform(factor, anchor, anchor);
}

void Navigation::transform(double factor, Point from, Point to) {
    if (!(factor > 0.0) || !std::isfinite(factor)) {
        return;
    }
    const Point anchor = worldAt(from);
    view_.metersPerPixel *= factor;
    constrain();
    view_.center = {anchor.x - (to.x - viewport_.x * 0.5) * view_.metersPerPixel,
                    anchor.y + (to.y - viewport_.y * 0.5) * view_.metersPerPixel};
    constrain();
}

void Navigation::constrain() {
    constexpr double minMetersPerPixel = 0.025;
    const double maxMetersPerPixel = worldWidth / std::max(viewport_.x, viewport_.y);
    view_.metersPerPixel = std::clamp(view_.metersPerPixel, minMetersPerPixel, maxMetersPerPixel);
    view_.center.x = std::remainder(view_.center.x, worldWidth);
    view_.center.y = std::clamp(view_.center.y, -worldWidth * 0.5, worldWidth * 0.5);
}

Bounds combinedBounds(std::span<const Bounds> bounds) {
    if (bounds.empty()) {
        return {};
    }

    // Remove the largest gap between cell centers to choose the initial world
    // copy. This keeps cells spanning the antimeridian in one fitted view.
    std::vector<double> centers;
    centers.reserve(bounds.size());
    for (const auto& entry : bounds) {
        centers.push_back(std::remainder(entry.center().x, worldWidth));
    }
    std::ranges::sort(centers);
    double west = centers.front();
    double largestGap = west + worldWidth - centers.back();
    for (std::size_t index = 1; index < centers.size(); ++index) {
        const double gap = centers[index] - centers[index - 1];
        if (gap > largestGap) {
            west = centers[index];
            largestGap = gap;
        }
    }

    Bounds result;
    for (const auto& entry : bounds) {
        const double center = entry.center().x;
        double wrapped = std::remainder(center, worldWidth);
        if (wrapped < west) {
            wrapped += worldWidth;
        }
        const double shift = wrapped - center;
        result.merge({entry.west + shift, entry.south, entry.east + shift, entry.north});
    }
    return result;
}

} // namespace chart
