#pragma once

#include "relief_mesh.hpp"

#include <array>

namespace chart {

struct CoastalFace {
    std::array<Point, 3> points;
    ReliefMaterial material;
};

// Tile-local vector geometry. Earlier ENC masks take precedence in overlaps.
class ReliefCoast {
public:
    ReliefCoast(Bounds tile, std::span<const ReliefSurfaceMask> masks, std::stop_token stop);
    ~ReliefCoast();

    bool empty() const;
    ReliefMaterial uniformMaterial() const;
    ReliefMaterial materialAt(Point local) const;
    // Marks grid squares touched by an explicit polygon ring, including holes.
    std::vector<bool> cutCells(int intervals) const;
    // nullopt means the triangle is wholly outside explicit ENC areas.
    std::optional<std::vector<CoastalFace>> split(std::array<Point, 3> local, int column, int row,
                                                  int intervals) const;
    // Distance to a shared land/water boundary, or limit if there is none within range.
    double shorelineDistance(Point local, double limit) const;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace chart
