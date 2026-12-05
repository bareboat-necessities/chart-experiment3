#pragma once

#include "chart.hpp"

#include <span>

namespace chart {

class Navigation {
public:
    void fit(Bounds bounds, Point viewport, double viewportFraction = 0.88);
    void restore(View view, Point viewport);
    void setViewport(Point viewport);
    void pan(Point pixels);
    void zoom(double factor, Point anchor);
    void transform(double factor, Point from, Point to);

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
