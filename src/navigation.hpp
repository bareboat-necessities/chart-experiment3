#pragma once

#include "chart.hpp"

#include <span>

namespace chart {

inline constexpr double reliefTiltThreshold = 60.0;
inline constexpr double maximumViewTilt = 80.0;

[[nodiscard]] constexpr bool usesRelief(View view) {
    return view.tilt > reliefTiltThreshold;
}

// World-to-camera rows. The camera axes point right and up.
struct ViewBasis {
    Point horizontal;
    Point vertical;
};

[[nodiscard]] ViewBasis viewBasis(View view);
// Bounding box of the visible footprint, in the world copy around view.center.
[[nodiscard]] Bounds viewportBounds(View view, Point viewport, double pixelMargin = 0.0);

class Navigation {
public:
    void fit(Bounds bounds, Point viewport, double viewportFraction = 0.88,
             double rotation = 0.0, double tilt = 0.0);
    void restore(View view, Point viewport);
    void setViewport(Point viewport);
    void pan(Point pixels);
    void zoom(double factor, Point anchor);
    void orient(double rotationDelta, double tiltDelta, Point anchor);
    void transform(double factor, Point from, Point to, double rotationDelta = 0.0, double tiltDelta = 0.0);

    [[nodiscard]] View view() const { return view_; }
    [[nodiscard]] Point viewport() const { return viewport_; }
    [[nodiscard]] Point worldAt(Point screen) const;

private:
    void constrain();

    Point viewport_{1.0, 1.0};
    View view_;
};

[[nodiscard]] Bounds combinedBounds(std::span<const Bounds> bounds);

} // namespace chart
