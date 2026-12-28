#pragma once

#include <functional>
#include <vector>

#include "../Point.hpp"
#include "../Polygon.hpp"
#include "../Polyline.hpp"
#include "SupportLayer.hpp"

namespace Slic3r {

// Ribs hold up what is printed over the inside of a hollow Organic body. A rib is a single line from the wall of the body,
// or from another rib, to the point it holds. Going down it gets half a line shorter a layer until it ends in the wall.
// bodies, roofs and model are indexed by layer, and so is the result, whose lines go from what holds a rib to its tip.
// reach: how far from a line of the base the roof over it is still held.
// roof_angles: the directions the lines of the roofs run in, empty for roofs printed in loops.
std::vector<Polylines> organic_grow_ribs(const SupportGeneratorLayersPtr &bodies, const std::vector<Polygons> &roofs,
    const std::vector<Polygons> &model, coord_t width, coord_t reach, const std::vector<double> &roof_angles,
    const std::function<void()> &throw_on_cancel);

} // namespace Slic3r
