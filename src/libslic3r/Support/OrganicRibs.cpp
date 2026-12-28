#include "OrganicRibs.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <limits>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#include <tbb/blocked_range.h>
#include <tbb/parallel_for.h>
#include <tbb/partitioner.h>

#include "../AABBTreeLines.hpp"
#include "../BoundingBox.hpp"
#include "../ClipperUtils.hpp"
#include "../ExPolygon.hpp"
#include "../Line.hpp"
#include "../Point.hpp"
#include "../Polygon.hpp"
#include "../Polyline.hpp"
#include "../libslic3r.h"
#include "OrganicToolpaths.hpp"
#include "SupportLayer.hpp"

namespace Slic3r {

namespace {

using LinesDistancer = AABBTreeLines::LinesDistancer<Line>;

// A point of a line of the layer above that needs a rib under it. A rib under one of the alternatives, points near it on
// the same line, holds it as well.
struct Load
{
    Point                at;
    std::array<Point, 5> alternatives;
    double               wall_distance = 0.;
};

struct RibLayer
{
    // Where ribs may run.
    Polygons          inside;
    LinesDistancer    outline;
    // The part of the outline a rib may start from, all of it but where the model cuts the inside.
    LinesDistancer    walls;
    // Sorted by the distance from the walls.
    std::vector<Load> loads;
    // Whether the layer above stands on this one.
    bool              stacked = false;
};

struct Rib
{
    // From what holds it to its tip.
    Points points;
    // The rib it stands on, or -1 for a wall.
    int    parent = -1;
};

// Finds the rib nearest to a point, from samples of the ribs in square cells.
class RibGrid
{
public:
    explicit RibGrid(const coord_t cell) : m_cell(cell) {}

    void clear() { m_cells.clear(); }

    void add(const Point &a, const Point &b, const int rib)
    {
        const Vec2d v = (b - a).cast<double>();
        const int   n = std::max(1, int(std::ceil(v.norm() / (0.12 * double(m_cell)))));
        for (int i = 0; i <= n; ++ i) {
            const Point p = a + Point(Vec2d(v * (double(i) / n)).cast<coord_t>());
            m_cells[key(cell_of(p.x()), cell_of(p.y()))].push_back({ p, rib });
        }
    }

    // The distance of the nearest rib closer than max_distance and its index, or -1. nearest_point is set if there is one.
    std::pair<double, int> nearest(const Point &p, const double max_distance, Point &nearest_point) const
    {
        double        best = max_distance;
        int           rib  = -1;
        const coord_t cx   = cell_of(p.x());
        const coord_t cy   = cell_of(p.y());
        // Square rings of cells around the point, as long as one may hold something nearer.
        for (coord_t r = 0; double(r - 1) * double(m_cell) < best; ++ r)
            for (coord_t y = cy - r; y <= cy + r; ++ y) {
                const bool whole_row = r == 0 || std::abs(y - cy) == r;
                for (coord_t x = cx - r; x <= cx + r; x += whole_row ? 1 : 2 * r)
                    if (const auto it = m_cells.find(key(x, y)); it != m_cells.end())
                        for (const auto &[q, idx] : it->second)
                            if (const double d = (q - p).cast<double>().norm(); d < best) {
                                best          = d;
                                rib           = idx;
                                nearest_point = q;
                            }
            }
        return { best, rib };
    }

private:
    coord_t         cell_of(const coord_t v) const { return v >= 0 ? v / m_cell : - ((- v + m_cell - 1) / m_cell); }
    static uint64_t key(const coord_t x, const coord_t y) { return (uint64_t(uint32_t(int32_t(x))) << 32) | uint32_t(int32_t(y)); }

    coord_t                                                          m_cell;
    std::unordered_map<uint64_t, std::vector<std::pair<Point, int>>> m_cells;
};

double length_of(const Points &points)
{
    double length = 0.;
    for (size_t i = 1; i < points.size(); ++ i)
        length += (points[i] - points[i - 1]).cast<double>().norm();
    return length;
}

// The point of a line at a distance along it from its start.
Point point_along(const Points &points, double distance)
{
    for (size_t i = 1; i < points.size(); ++ i) {
        const Vec2d  v      = (points[i] - points[i - 1]).cast<double>();
        const double length = v.norm();
        if (distance <= length || i + 1 == points.size())
            return points[i - 1] + Point(Vec2d(v * (std::min(distance, length) / std::max(length, 1.))).cast<coord_t>());
        distance -= length;
    }
    return points.back();
}

// What the paths of a body print solid, and its islands printed without a wall.
Polygons printed_solid(const SupportGeneratorLayer &body, const coord_t width)
{
    Polygons solid;
    if (! body.solid_polygons.empty())
        for (const ExPolygon &island : union_ex(body.polygons)) {
            bool walled = true;
            append(solid, organic_solid_material(island, body.solid_polygons, width, walled));
            if (! walled)
                append(solid, to_polygons(island));
        }
    return solid;
}

// The inside of a body between its walls, its holes too, without its solid parts and the roofs of its layer.
Polygons inside_of(const SupportGeneratorLayer &body, const Polygons &roof, const coord_t width)
{
    Polygons inside = offset(body.polygons, - 0.75f * float(width));
    Polygons holes;
    for (const Polygon &polygon : union_(body.polygons))
        if (polygon.is_clockwise()) {
            holes.push_back(polygon);
            holes.back().reverse();
        }
    if (! holes.empty())
        inside = union_(inside, offset(holes, 0.25f * float(width)));
    if (inside.empty())
        return inside;
    Polygons solid = ClipperUtils::clip_clipper_polygons_with_subject_bbox(roof, get_extents(inside));
    append(solid, printed_solid(body, width));
    return solid.empty() ? inside : diff(inside, offset(union_(solid), - 0.25f * float(width)));
}

// The lines the layer above prints over the inside: its walls, its solid parts in loops, and the roof in loops or lines.
Polylines lines_over(const Polygons &inside, const BoundingBox &box, const SupportGeneratorLayer *over, const Polygons &roof_over,
    const coord_t width, const std::vector<double> &roof_angles)
{
    const float half = 0.5f * float(width);
    Polylines   lines;
    const auto  add_loops = [&lines, &box, width, half](Polygons area) {
        area = ClipperUtils::clip_clipper_polygons_with_subject_bbox(area, box);
        for (area = offset(area, - half); ! area.empty(); area = offset(area, - float(width)))
            append(lines, to_polylines(area));
    };
    if (over != nullptr) {
        append(lines, to_polylines(offset(ClipperUtils::clip_clipper_polygons_with_subject_bbox(over->polygons, box), - half)));
        if (! over->solid_polygons.empty())
            add_loops(intersection(union_(printed_solid(*over, width)), offset(inside, float(width))));
    }
    if (roof_over.empty())
        return lines;
    const Polygons roof = intersection(roof_over, offset(inside, float(width)));
    if (roof_angles.empty())
        add_loops(roof);
    for (const double angle : roof_angles) {
        Polygons turned = roof;
        for (Polygon &polygon : turned)
            polygon.rotate(- angle);
        const BoundingBox turned_box = get_extents(turned);
        Polylines         parallel;
        for (coord_t y = (turned_box.min.y() / width) * width; y <= turned_box.max.y(); y += width)
            parallel.emplace_back(Point(turned_box.min.x() - 1, y), Point(turned_box.max.x() + 1, y));
        parallel = intersection_pl(parallel, turned);
        for (Polyline &line : parallel)
            line.rotate(angle);
        append(lines, std::move(parallel));
    }
    return lines;
}

// A line over the inside gets a load every bridge, and one at each end that hangs in the air.
void append_loads(std::vector<Load> &loads, const Polyline &line, const LinesDistancer &walls, const coord_t width, const double bridge)
{
    const double length  = line.length();
    const bool   closed  = line.is_closed();
    const double end_gap = 0.5 * double(width);
    const auto   hangs   = [&](const Point &end) { return ! closed && walls.distance_from_lines<false>(end) > end_gap; };
    const int    hanging = int(hangs(line.first_point())) + int(hangs(line.last_point()));
    if (length <= (hanging > 0 ? end_gap : bridge))
        return;
    const int    spans   = int(std::ceil(length / bridge));
    const int    count   = std::max(1, closed ? spans : spans - 1 + hanging);
    const double spacing = length / (closed ? count : count + 1);
    const auto   at      = [&](const double distance) { return point_along(line.points, std::clamp(distance, 0., length)); };
    for (int i = 0; i < count; ++ i) {
        const double distance = spacing * (closed ? i + 0.5 : i + 1);
        Load         load;
        load.at = at(distance);
        for (int k = 0; k < int(load.alternatives.size()); ++ k)
            load.alternatives[k] = at(distance + 0.12 * (k - 2) * bridge);
        load.wall_distance = walls.distance_from_lines<false>(load.at);
        loads.push_back(load);
    }
}

RibLayer make_layer(const SupportGeneratorLayer &body, const SupportGeneratorLayer *over, const Polygons &roof, const Polygons &roof_over,
    const Polygons &model, const coord_t width, const double bridge, const std::vector<double> &roof_angles)
{
    RibLayer out;
    out.stacked = over != nullptr && std::abs(over->bottom_z - body.print_z) < EPSILON;
    out.inside  = inside_of(body, roof, width);
    if (out.inside.empty())
        return out;
    BoundingBox    box       = get_extents(out.inside);
    const Polygons model_cut = ClipperUtils::clip_clipper_polygons_with_subject_bbox(model, box);
    const bool     cut       = ! model_cut.empty() && ! intersection(out.inside, model_cut).empty();
    if (cut)
        out.inside = diff(out.inside, model_cut);
    Lines outline = to_lines(out.inside);
    Lines walls   = outline;
    if (cut) {
        const LinesDistancer model_outline(to_lines(model_cut));
        walls.erase(std::remove_if(walls.begin(), walls.end(), [&model_outline](const Line &line) {
            return model_outline.distance_from_lines<false>(line.midpoint()) <= 2. * SCALED_EPSILON; }), walls.end());
    }
    out.outline = LinesDistancer(std::move(outline));
    out.walls   = LinesDistancer(std::move(walls));
    if (out.walls.get_lines().empty())
        return out;
    box.offset(2 * width);
    // Without what the walls hold.
    const Polygons unheld = offset(out.inside, - 0.25f * float(width));
    for (const Polyline &line : intersection_pl(lines_over(out.inside, box, out.stacked ? over : nullptr, roof_over, width, roof_angles), unheld))
        append_loads(out.loads, line, out.walls, width, bridge);
    std::sort(out.loads.begin(), out.loads.end(), [](const Load &a, const Load &b) {
        return a.wall_distance != b.wall_distance ? a.wall_distance < b.wall_distance : a.at < b.at; });
    return out;
}

// Shortens each rib by step at its tip, but not past a rib standing on it. One shorter than min_length is left without
// points.
void draw_back(std::vector<Rib> &ribs, const double step, const double min_length)
{
    // How long a rib has to stay for those standing on it, which come after it.
    std::vector<double> needed(ribs.size(), 0.);
    for (size_t i = ribs.size(); i -- > 0;) {
        Rib         &rib    = ribs[i];
        const double length = length_of(rib.points);
        const double left   = std::max(length - step, std::min(needed[i], length));
        if (left < min_length) {
            rib.points.clear();
            continue;
        }
        double start = 0.;
        for (size_t k = 1; k < rib.points.size(); ++ k) {
            const Vec2d  v              = (rib.points[k] - rib.points[k - 1]).cast<double>();
            const double segment_length = v.norm();
            if (start + segment_length >= left) {
                rib.points[k] = rib.points[k - 1] + Point(Vec2d(v * ((left - start) / std::max(segment_length, 1.))).cast<coord_t>());
                rib.points.resize(k + 1);
                break;
            }
            start += segment_length;
        }
        if (rib.parent < 0)
            continue;
        const Points &parent       = ribs[rib.parent].points;
        double        best         = std::numeric_limits<double>::max();
        double        stands_at    = 0.;
        double        parent_start = 0.;
        for (size_t k = 1; k < parent.size(); ++ k) {
            Point        foot;
            const double d2 = line_alg::distance_to_squared(Line(parent[k - 1], parent[k]), rib.points.front(), &foot);
            if (d2 < best) {
                best      = d2;
                stands_at = parent_start + (foot - parent[k - 1]).cast<double>().norm();
            }
            parent_start += (parent[k] - parent[k - 1]).cast<double>().norm();
        }
        needed[rib.parent] = std::max(needed[rib.parent], stands_at);
    }
}

// The pieces of a rib that lie inside.
std::vector<Points> clip_to_inside(const Points &points, const LinesDistancer &outline)
{
    std::vector<Points> pieces;
    if (points.empty())
        return pieces;
    Points     piece;
    bool       inside = outline.outside(points.front()) < 0;
    const auto finish = [&] {
        if (piece.size() > 1)
            pieces.emplace_back(std::move(piece));
        piece.clear();
    };
    if (inside)
        piece.push_back(points.front());
    for (size_t i = 1; i < points.size(); ++ i) {
        for (const auto &[crossing, line] : outline.intersections_with_line<true>(Line(points[i - 1], points[i]))) {
            if (! piece.empty() && piece.back() == crossing)
                continue;
            piece.push_back(crossing);
            if (inside)
                finish();
            inside = ! inside;
        }
        if (inside)
            piece.push_back(points[i]);
    }
    finish();
    return pieces;
}

void add_to_grid(RibGrid &grid, const Points &points, const int rib)
{
    for (size_t i = 1; i < points.size(); ++ i)
        grid.add(points[i - 1], points[i], rib);
}

// The ribs of the layer above drawn back by a step and cut to the inside of this one. A piece cut off from what held it is
// joined to the nearest wall or rib.
std::vector<Rib> carry_down(std::vector<Rib> ribs, const RibLayer &layer, RibGrid &grid, const coord_t width, const coord_t reach)
{
    const double step       = 0.5 * double(width);
    const double min_length = 0.5 * double(width);
    const double touching   = 0.3 * double(width);
    draw_back(ribs, step, min_length);

    std::vector<std::vector<Points>> pieces(ribs.size());
    tbb::parallel_for(tbb::blocked_range<size_t>(0, ribs.size(), 16), [&](const tbb::blocked_range<size_t> &range) {
        for (size_t i = range.begin(); i < range.end(); ++ i)
            pieces[i] = clip_to_inside(ribs[i].points, layer.outline);
    });

    std::vector<Rib> out;
    const auto       on_wall = [&](const Point &p) { return layer.walls.distance_from_lines<false>(p) < touching; };
    for (std::vector<Points> &pieces_of_rib : pieces)
        for (Points &piece : pieces_of_rib) {
            if (length_of(piece) < min_length)
                continue;
            Rib rib;
            if (! on_wall(piece.front())) {
                Point rib_point;
                if (const auto [distance, idx] = grid.nearest(piece.front(), touching + 0.3 * double(reach), rib_point); idx >= 0) {
                    rib.parent = idx;
                    if (distance > touching)
                        piece.insert(piece.begin(), rib_point);
                } else if (on_wall(piece.back())) {
                    std::reverse(piece.begin(), piece.end());
                } else {
                    const auto [wall_distance, line_idx, wall_point] = layer.walls.distance_from_lines_extra<false>(piece.front());
                    const auto [rib_distance, nearest_rib]           = grid.nearest(piece.front(), wall_distance, rib_point);
                    const Point start = nearest_rib >= 0 ? rib_point : Point(wall_point.cast<coord_t>());
                    rib.parent = nearest_rib;
                    if (std::min(double(wall_distance), rib_distance) <= step)
                        piece.front() = start;
                    else
                        piece.insert(piece.begin(), start);
                }
            }
            rib.points = std::move(piece);
            add_to_grid(grid, rib.points, int(out.size()));
            out.emplace_back(std::move(rib));
        }
    return out;
}

// A rib to each load no rib passes under yet, from the nearest wall or rib, or on from the tip of a rib that ends near it.
void hold_loads(std::vector<Rib> &ribs, const RibLayer &layer, RibGrid &grid, const coord_t width, const coord_t reach)
{
    Point rib_point;
    for (const Load &load : layer.loads) {
        if (std::any_of(load.alternatives.begin(), load.alternatives.end(), [&](const Point &p) {
                return grid.nearest(p, 0.65 * double(width), rib_point).second >= 0; }))
            continue;
        const int idx = grid.nearest(load.at, std::max(load.wall_distance, double(reach)), rib_point).second;
        if (idx >= 0 && rib_point == ribs[idx].points.back()) {
            grid.add(rib_point, load.at, idx);
            ribs[idx].points.push_back(load.at);
            continue;
        }
        const Point start = idx >= 0 ? rib_point :
            Point(std::get<2>(layer.walls.distance_from_lines_extra<false>(load.at)).cast<coord_t>());
        grid.add(start, load.at, int(ribs.size()));
        ribs.push_back({ { start, load.at }, idx });
    }
}

} // namespace

std::vector<Polylines> organic_grow_ribs(const SupportGeneratorLayersPtr &bodies, const std::vector<Polygons> &roofs,
    const std::vector<Polygons> &model, const coord_t width, const coord_t reach, const std::vector<double> &roof_angles,
    const std::function<void()> &throw_on_cancel)
{
    // As far as organic_widen_bodies_under_roofs() lets a line of a roof bridge.
    const double          bridge = 2. * (double(reach) - 0.375 * double(width));
    std::vector<RibLayer> layers(bodies.size());
    tbb::parallel_for(size_t(0), bodies.size(), [&](const size_t i) {
        // The first layer is printed solid or as a flange.
        if (bodies[i] == nullptr || bodies[i]->bottom_z < EPSILON)
            return;
        const bool has_above = i + 1 < bodies.size();
        layers[i] = make_layer(*bodies[i], has_above ? bodies[i + 1] : nullptr, roofs[i], has_above ? roofs[i + 1] : Polygons(), model[i],
            width, bridge, roof_angles);
    }, tbb::simple_partitioner());

    std::vector<Polylines> out(bodies.size());
    std::vector<Rib>       ribs;
    RibGrid                grid(reach);
    for (size_t i = bodies.size(); i -- > 0;) {
        if (throw_on_cancel)
            throw_on_cancel();
        const RibLayer &layer = layers[i];
        if (! layer.stacked || layer.walls.get_lines().empty())
            ribs.clear();
        if (layer.walls.get_lines().empty())
            continue;
        grid.clear();
        ribs = carry_down(std::move(ribs), layer, grid, width, reach);
        hold_loads(ribs, layer, grid, width, reach);
        for (const Rib &rib : ribs) {
            out[i].emplace_back(rib.points);
            out[i].back().simplify(scaled<double>(0.02));
        }
    }
    return out;
}

} // namespace Slic3r
