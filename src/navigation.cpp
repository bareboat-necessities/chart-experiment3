#include "navigation.hpp"

#include <numbers>

namespace chart {
namespace {

Point inverseOffset(ViewBasis basis, Point camera) {
    const auto [hx, hy] = basis.horizontal;
    const auto [vx, vy] = basis.vertical;
    const double determinant = hx * vy - hy * vx;
    return {(vy * camera.x - hy * camera.y) / determinant,
            (hx * camera.y - vx * camera.x) / determinant};
}

Point screenOffset(View view, Point pixels) {
    return inverseOffset(viewBasis(view), {pixels.x * view.metersPerPixel, -pixels.y * view.metersPerPixel});
}

Point worldExtents(ViewBasis basis, Point cameraSize) {
    const auto horizontal = inverseOffset(basis, {cameraSize.x, 0.0});
    const auto vertical = inverseOffset(basis, {0.0, cameraSize.y});
    return {std::abs(horizontal.x) + std::abs(vertical.x),
            std::abs(horizontal.y) + std::abs(vertical.y)};
}

} // namespace

ViewBasis viewBasis(View view) {
    constexpr double radians = std::numbers::pi / 180.0;
    const double cosine = std::cos(view.rotation * radians);
    const double sine = std::sin(view.rotation * radians);
    const double foreshortening = std::cos(view.tilt * radians);
    return {{cosine, sine}, {-sine * foreshortening, cosine * foreshortening}};
}

Bounds viewportBounds(View view, Point viewport, double pixelMargin) {
    const double halfWidth = (viewport.x * 0.5 + pixelMargin) * view.metersPerPixel;
    const double halfHeight = (viewport.y * 0.5 + pixelMargin) * view.metersPerPixel;
    const auto half = worldExtents(viewBasis(view), {halfWidth, halfHeight});
    return {view.center.x - half.x, view.center.y - half.y,
            view.center.x + half.x, view.center.y + half.y};
}

void Navigation::setViewport(Point viewport) {
    viewport_ = {std::max(1.0, viewport.x), std::max(1.0, viewport.y)};
    constrain();
}

void Navigation::fit(Bounds bounds, Point viewport, double viewportFraction, double rotation, double tilt) {
    view_.rotation = rotation;
    view_.tilt = tilt;
    view_.center = bounds.center();
    setViewport(viewport);
    const double usableWidth = std::max(1.0, viewport_.x * viewportFraction);
    const double usableHeight = std::max(1.0, viewport_.y * viewportFraction);
    const auto basis = viewBasis(view_);
    const double width = bounds.east - bounds.west;
    const double height = bounds.north - bounds.south;
    const auto projectedSize = [&](Point row) { return std::abs(row.x) * width + std::abs(row.y) * height; };
    view_.metersPerPixel = std::max({
        projectedSize(basis.horizontal) / usableWidth,
        projectedSize(basis.vertical) / usableHeight,
        viewportFraction == 1.0 ? 0.025 : 0.25
    });
    constrain();
}

void Navigation::restore(View view, Point viewport) {
    view_ = view;
    setViewport(viewport);
}

Point Navigation::worldAt(Point screen) const {
    const auto offset = screenOffset(view_, {screen.x - viewport_.x * 0.5, screen.y - viewport_.y * 0.5});
    return {view_.center.x + offset.x, view_.center.y + offset.y};
}

void Navigation::pan(Point pixels) {
    const auto offset = screenOffset(view_, pixels);
    view_.center.x -= offset.x;
    view_.center.y -= offset.y;
    constrain();
}

void Navigation::zoom(double factor, Point anchor) {
    transform(factor, anchor, anchor);
}

void Navigation::orient(double rotationDelta, double tiltDelta, Point anchor) {
    transform(1.0, anchor, anchor, rotationDelta, tiltDelta);
}

void Navigation::transform(double factor, Point from, Point to, double rotationDelta, double tiltDelta) {
    if (!(factor > 0.0) || !std::isfinite(factor) || !std::isfinite(rotationDelta) || !std::isfinite(tiltDelta)) {
        return;
    }
    const Point anchor = worldAt(from);
    view_.metersPerPixel *= factor;
    view_.rotation += std::remainder(rotationDelta, 360.0);
    view_.tilt += tiltDelta;
    constrain();
    const auto offset = screenOffset(view_, {to.x - viewport_.x * 0.5, to.y - viewport_.y * 0.5});
    view_.center = {anchor.x - offset.x, anchor.y - offset.y};
    constrain();
}

void Navigation::constrain() {
    constexpr double minMetersPerPixel = 0.025;
    view_.rotation = std::isfinite(view_.rotation) ? std::remainder(view_.rotation, 360.0) : 0.0;
    view_.tilt = std::isfinite(view_.tilt) ? std::clamp(view_.tilt, 0.0, maximumViewTilt) : 0.0;
    const auto footprint = worldExtents(viewBasis(view_), viewport_);
    const double maxMetersPerPixel = worldWidth / std::max(footprint.x, footprint.y);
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
