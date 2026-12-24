#include "world/water_volumes.h"

#include <algorithm>
#include <cmath>
#include <fstream>
#include <limits>
#include <stdexcept>
#include <string_view>

#include <nlohmann/json.hpp>

namespace aoc::world {

namespace {

// The grid's cell (100 m); a box more than kWideCells cells across either way is asked always (the sea's 16 km
// boxes) instead of being put in a few thousand cells.
constexpr double kCellCm = 10000.0;
constexpr int kWideCells = 64;
constexpr double kInside = 1.0 + 1e-9;

uint64_t cell_key(int64_t cx, int64_t cy) {
    return (static_cast<uint64_t>(static_cast<uint32_t>(static_cast<int32_t>(cx))) << 32) |
           static_cast<uint32_t>(static_cast<int32_t>(cy));
}

int64_t cell_of(double v) { return static_cast<int64_t>(std::floor(v / kCellCm)); }

double dot3(const std::array<double, 3>& a, double x, double y, double z) { return a[0] * x + a[1] * y + a[2] * z; }

std::array<double, 3> vector3(const nlohmann::json& value, const char* what, size_t row) {
    if (!value.is_array() || value.size() != 3)
        throw std::runtime_error("volume " + std::to_string(row) + ": " + what + " is not three numbers");
    std::array<double, 3> out{};
    for (size_t i = 0; i < 3; ++i) {
        if (!value[i].is_number())
            throw std::runtime_error("volume " + std::to_string(row) + ": " + what + " is not three numbers");
        out[i] = value[i].get<double>();
        if (!std::isfinite(out[i]))
            throw std::runtime_error("volume " + std::to_string(row) + ": " + what + " is not finite");
    }
    return out;
}

bool is_inland_water_owner(std::string_view owner) {
    return owner.starts_with("BP_WaterLake") || owner.starts_with("BP_WaterSpline")
        || owner.starts_with("BP_ProcLake") || owner.starts_with("BP_ProcSpline");
}

}  // namespace

std::array<double, 3> WaterBox::local(double x, double y, double z) const {
    const double d[3] = {x - center[0], y - center[1], z - center[2]};
    std::array<double, 3> t{};
    for (int i = 0; i < 3; ++i) {
        const auto& a = axes[i];
        const double len2 = dot3(a, a[0], a[1], a[2]);
        t[i] = len2 > 0 && extent[i] > 0 ? dot3(a, d[0], d[1], d[2]) / len2 / extent[i]
                                         : std::numeric_limits<double>::infinity();
    }
    return t;
}

bool WaterBox::contains(double x, double y, double z) const {
    const auto t = local(x, y, z);
    return std::abs(t[0]) <= kInside && std::abs(t[1]) <= kInside && std::abs(t[2]) <= kInside;
}

std::optional<double> WaterBox::top_at(double x, double y) const {
    const auto& a = axes[2];
    if (std::abs(a[2]) < 1e-9) return std::nullopt;
    // The face the box's z axis points up through: w = +1 for an upright box, -1 for one turned over.
    const double side = a[2] > 0 ? 1.0 : -1.0;
    const double len2 = dot3(a, a[0], a[1], a[2]);
    return center[2] + (side * extent[2] * len2 - (x - center[0]) * a[0] - (y - center[1]) * a[1]) / a[2];
}

bool WaterBox::covers(double x, double y) const {
    if (x < min_x || x > max_x || y < min_y || y > max_y) return false;
    const auto top = top_at(x, y);
    if (!top) return false;
    const auto t = local(x, y, *top);
    return std::abs(t[0]) <= kInside && std::abs(t[1]) <= kInside;
}

WaterVolumes WaterVolumes::parse(const nlohmann::json& document) {
    if (!document.is_object() || document.value("format", std::string()) != "aoc-water/1")
        throw std::runtime_error("not a tools/pak --water file (no \"format\": \"aoc-water/1\")");
    const auto volumes = document.find("volumes");
    if (volumes == document.end() || !volumes->is_array() || volumes->empty())
        throw std::runtime_error("no volumes");
    WaterVolumes out;
    if (const auto sea = document.find("sea_surface_z"); sea != document.end() && sea->is_number())
        out.sea_surface_z_ = sea->get<double>();
    out.boxes_.reserve(volumes->size());
    for (size_t row = 0; row < volumes->size(); ++row) {
        const auto& v = (*volumes)[row];
        if (!v.is_object()) throw std::runtime_error("volume " + std::to_string(row) + " is not an object");
        WaterBox box;
        const auto kind = v.value("kind", std::string());
        if (kind == "swim") box.kind = WaterBox::Kind::Swim;
        else if (kind == "sea") box.kind = WaterBox::Kind::Sea;
        else if (kind == "anti") box.kind = WaterBox::Kind::Anti;
        else throw std::runtime_error("volume " + std::to_string(row) + ": kind \"" + kind + "\" is none of swim, sea, anti");
        if (!v.contains("center") || !v.contains("axes") || !v.contains("extent"))
            throw std::runtime_error("volume " + std::to_string(row) + " lacks center, axes or extent");
        box.center = vector3(v.at("center"), "center", row);
        box.extent = vector3(v.at("extent"), "extent", row);
        const auto& axes = v.at("axes");
        if (!axes.is_array() || axes.size() != 3)
            throw std::runtime_error("volume " + std::to_string(row) + ": axes is not three vectors");
        for (size_t i = 0; i < 3; ++i) box.axes[i] = vector3(axes[i], "an axis", row);
        for (size_t i = 0; i < 3; ++i) {
            if (!(box.extent[i] > 0) || !(dot3(box.axes[i], box.axes[i][0], box.axes[i][1], box.axes[i][2]) > 0))
                throw std::runtime_error("volume " + std::to_string(row) + " has an empty axis or extent");
        }
        if (const auto id = v.find("fishing"); id != v.end() && id->is_string()) {
            const auto text = id->get<std::string>();
            try {
                box.fishing_id = std::stoull(text, nullptr, 0);
            } catch (const std::exception&) {
                throw std::runtime_error("volume " + std::to_string(row) + ": fishing \"" + text + "\" is not a number");
            }
        }
        if (const auto owner = v.find("owner"); owner != v.end() && owner->is_string()) {
            box.inland_body = is_inland_water_owner(owner->get_ref<const std::string&>());
        }
        // The bounds seen from above: the eight corners.
        box.min_x = box.min_y = std::numeric_limits<double>::infinity();
        box.max_x = box.max_y = -std::numeric_limits<double>::infinity();
        for (int k = 0; k < 8; ++k) {
            double x = box.center[0], y = box.center[1];
            for (int i = 0; i < 3; ++i) {
                const double s = (k >> i) & 1 ? 1.0 : -1.0;
                x += s * box.axes[i][0] * box.extent[i];
                y += s * box.axes[i][1] * box.extent[i];
            }
            box.min_x = std::min(box.min_x, x), box.max_x = std::max(box.max_x, x);
            box.min_y = std::min(box.min_y, y), box.max_y = std::max(box.max_y, y);
        }
        out.boxes_.push_back(box);
    }
    out.index();
    return out;
}

WaterVolumes WaterVolumes::load(const std::filesystem::path& path) {
    std::ifstream input(path);
    if (!input) throw std::runtime_error(path.string() + " is missing");
    const auto document = nlohmann::json::parse(input, nullptr, false);
    if (document.is_discarded()) throw std::runtime_error(path.string() + " is not JSON");
    try {
        return parse(document);
    } catch (const std::exception& error) {
        throw std::runtime_error(path.string() + ": " + error.what());
    }
}

size_t WaterVolumes::count(WaterBox::Kind kind) const {
    return static_cast<size_t>(std::count_if(boxes_.begin(), boxes_.end(), [&](const WaterBox& b) { return b.kind == kind; }));
}

std::optional<WaterBounds2D> WaterVolumes::open_ocean_bounds() const {
    double min_x = std::numeric_limits<double>::infinity();
    double max_x = -std::numeric_limits<double>::infinity();
    double min_y = std::numeric_limits<double>::infinity();
    double max_y = -std::numeric_limits<double>::infinity();
    bool found = false;
    for (const auto& b : boxes_) {
        if (b.kind != WaterBox::Kind::Sea || b.inland_body) continue;
        if (!std::isfinite(b.min_x) || !std::isfinite(b.max_x) || !std::isfinite(b.min_y) || !std::isfinite(b.max_y))
            continue;
        min_x = std::min(min_x, b.min_x);
        max_x = std::max(max_x, b.max_x);
        min_y = std::min(min_y, b.min_y);
        max_y = std::max(max_y, b.max_y);
        found = true;
    }
    if (!found) return std::nullopt;
    return WaterBounds2D{min_x, max_x, min_y, max_y};
}

void WaterVolumes::index() {
    for (uint32_t i = 0; i < boxes_.size(); ++i) {
        const auto& b = boxes_[i];
        if (b.kind == WaterBox::Kind::Anti) {
            anti_.push_back(i);
            continue;
        }
        const int64_t x0 = cell_of(b.min_x), x1 = cell_of(b.max_x), y0 = cell_of(b.min_y), y1 = cell_of(b.max_y);
        if (x1 - x0 >= kWideCells || y1 - y0 >= kWideCells) {
            wide_.push_back(i);
            continue;
        }
        for (int64_t cx = x0; cx <= x1; ++cx)
            for (int64_t cy = y0; cy <= y1; ++cy) cells_[cell_key(cx, cy)].push_back(i);
    }
}

void WaterVolumes::candidates(double x0, double y0, double x1, double y1, std::vector<uint32_t>& out) const {
    out.clear();
    for (const auto i : wide_) {
        const auto& b = boxes_[i];
        if (b.max_x >= x0 && b.min_x <= x1 && b.max_y >= y0 && b.min_y <= y1) out.push_back(i);
    }
    for (int64_t cx = cell_of(x0); cx <= cell_of(x1); ++cx)
        for (int64_t cy = cell_of(y0); cy <= cell_of(y1); ++cy) {
            const auto it = cells_.find(cell_key(cx, cy));
            if (it == cells_.end()) continue;
            for (const auto i : it->second) {
                const auto& b = boxes_[i];
                if (b.max_x >= x0 && b.min_x <= x1 && b.max_y >= y0 && b.min_y <= y1) out.push_back(i);
            }
        }
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
}

std::optional<WaterHit> WaterVolumes::surface_among(const std::vector<uint32_t>& nearby, double x, double y,
                                                    double feet_z, const WaterWindow& window,
                                                    const WaterGroundAt* ground) const {
    std::optional<WaterHit> best;
    std::optional<std::optional<double>> ground_here;   // asked once, the first time it matters
    for (const auto i : nearby) {
        const auto& b = boxes_[i];
        if (!b.covers(x, y)) continue;
        const auto top = b.top_at(x, y);
        if (!top || *top < feet_z - window.below_cm || *top > feet_z + window.above_cm) continue;
        if (best && std::abs(*top - feet_z) >= std::abs(best->surface_z - feet_z)) continue;
        bool anti = false;
        for (const auto a : anti_) anti = anti || boxes_[a].contains(x, y, *top);
        if (anti) continue;
        if (ground && *ground) {
            if (!ground_here) ground_here = (*ground)(x, y);
            if (*ground_here && **ground_here >= *top) continue;   // the ground stands at or over the surface
        }
        best = WaterHit{0.0, x, y, *top, &b};
    }
    return best;
}

std::optional<WaterHit> WaterVolumes::surface_at(double x, double y, double feet_z, const WaterWindow& window,
                                                 const WaterGroundAt* ground) const {
    if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(feet_z)) return std::nullopt;
    std::vector<uint32_t> nearby;
    candidates(x, y, x, y, nearby);
    return surface_among(nearby, x, y, feet_z, window, ground);
}

std::optional<WaterHit> WaterVolumes::topmost_surface_at(double x, double y, WaterBox::Kind kind,
                                                         const WaterGroundAt* ground) const {
    if (!std::isfinite(x) || !std::isfinite(y) || kind == WaterBox::Kind::Anti) return std::nullopt;
    std::vector<uint32_t> nearby;
    candidates(x, y, x, y, nearby);
    std::optional<WaterHit> best;
    std::optional<std::optional<double>> ground_here;   // asked once, the first time it matters
    for (const auto i : nearby) {
        const auto& b = boxes_[i];
        if (b.kind != kind || !b.covers(x, y)) continue;
        const auto top = b.top_at(x, y);
        if (!top) continue;
        if (best && *top <= best->surface_z) continue;
        bool anti = false;
        for (const auto a : anti_) anti = anti || boxes_[a].contains(x, y, *top);
        if (anti) continue;
        if (ground && *ground) {
            if (!ground_here) ground_here = (*ground)(x, y);
            if (*ground_here && **ground_here >= *top) continue;   // the ground stands at or over the surface
        }
        best = WaterHit{0.0, x, y, *top, &b};
    }
    return best;
}

bool WaterVolumes::open_ocean_at(double x, double y, double z, const WaterWindow& window,
                                 const WaterGroundAt* ground) const {
    if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(z) ||
        !std::isfinite(window.below_cm) || !std::isfinite(window.above_cm) ||
        window.below_cm < 0.0 || window.above_cm < 0.0) {
        return false;
    }
    std::vector<uint32_t> nearby;
    candidates(x, y, x, y, nearby);
    std::optional<std::optional<double>> ground_here;   // asked once, the first time it matters
    bool found_sea = false;
    for (const auto i : nearby) {
        const auto& b = boxes_[i];
        if (!b.inland_body && b.kind != WaterBox::Kind::Sea) continue;
        if (!b.covers(x, y)) continue;
        const auto top = b.top_at(x, y);
        if (!top || *top < z - window.below_cm || *top > z + window.above_cm) continue;
        bool anti = false;
        for (const auto a : anti_) anti = anti || boxes_[a].contains(x, y, *top);
        if (anti) continue;
        // Sea-level inland lakes/rivers (e.g. Bonfire, #1578) can sit over an underlying 16 km sea tile; an
        // explicit inland body at this point takes precedence and is never open ocean.
        if (b.inland_body) return false;
        if (found_sea) continue;
        if (ground && *ground) {
            if (!ground_here) ground_here = (*ground)(x, y);
            if (*ground_here && **ground_here >= *top) continue;
        }
        found_sea = true;
    }
    return found_sea;
}

namespace {

struct ReachPoint { double d, x, y; };

// The points within the reach that some box's bounds hold, nearest first.
std::vector<ReachPoint> points_in_reach(const std::vector<WaterBox>& boxes, const std::vector<uint32_t>& nearby, double x,
                                        double y, double reach_cm, double step_cm) {
    const double side = std::floor(2.0 * reach_cm / step_cm) + 1.0;
    if (side * side > static_cast<double>(kWaterSearchMostPoints))
        step_cm = 2.0 * reach_cm / (std::floor(std::sqrt(static_cast<double>(kWaterSearchMostPoints))) - 1.0);
    const int n = static_cast<int>(std::floor(reach_cm / step_cm));
    std::vector<ReachPoint> points;
    for (int i = -n; i <= n; ++i)
        for (int j = -n; j <= n; ++j) {
            const double px = x + i * step_cm, py = y + j * step_cm;
            const double d = std::hypot(i * step_cm, j * step_cm);
            if (d > reach_cm + 1e-9) continue;
            bool held = false;
            for (const auto k : nearby) {
                const auto& b = boxes[k];
                if (px >= b.min_x && px <= b.max_x && py >= b.min_y && py <= b.max_y) { held = true; break; }
            }
            if (held) points.push_back({d, px, py});
        }
    std::stable_sort(points.begin(), points.end(), [](const ReachPoint& a, const ReachPoint& b) { return a.d < b.d; });
    return points;
}

}  // namespace

std::optional<WaterHit> WaterVolumes::nearest(double x, double y, double feet_z, double reach_cm,
                                              const WaterWindow& window, const WaterGroundAt* ground,
                                              double step_cm) const {
    if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(feet_z) || !std::isfinite(reach_cm) ||
        !std::isfinite(step_cm) || reach_cm < 0 || step_cm <= 0)
        return std::nullopt;
    std::vector<uint32_t> nearby;
    candidates(x - reach_cm, y - reach_cm, x + reach_cm, y + reach_cm, nearby);
    // Only the boxes whose top could lie within the window, and no anti box (they are asked at a surface).
    std::erase_if(nearby, [&](uint32_t i) {
        const auto& b = boxes_[i];
        if (b.kind == WaterBox::Kind::Anti) return true;
        if (std::abs(b.axes[2][0]) < 1e-9 && std::abs(b.axes[2][1]) < 1e-9) {   // upright: one height
            const auto top = b.top_at(b.center[0], b.center[1]);
            return !top || *top < feet_z - window.below_cm || *top > feet_z + window.above_cm;
        }
        return false;
    });
    if (nearby.empty()) return std::nullopt;
    for (const auto& p : points_in_reach(boxes_, nearby, x, y, reach_cm, step_cm)) {
        if (auto hit = surface_among(nearby, p.x, p.y, feet_z, window, ground)) {
            hit->distance_cm = p.d;
            return hit;
        }
    }
    return std::nullopt;
}

WaterMiss WaterVolumes::why_no_water(double x, double y, double feet_z, double reach_cm, const WaterWindow& window,
                                     const WaterGroundAt* ground, double step_cm) const {
    using Test = WaterMiss::Test;
    WaterMiss miss;
    if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(feet_z) || !std::isfinite(reach_cm) ||
        !std::isfinite(step_cm) || reach_cm < 0 || step_cm <= 0)
        return miss;
    std::vector<uint32_t> nearby;
    candidates(x - reach_cm, y - reach_cm, x + reach_cm, y + reach_cm, nearby);
    std::erase_if(nearby, [&](uint32_t i) { return boxes_[i].kind == WaterBox::Kind::Anti; });
    if (nearby.empty()) return miss;
    for (const auto& p : points_in_reach(boxes_, nearby, x, y, reach_cm, step_cm)) {
        std::optional<std::optional<double>> ground_here;   // asked once, as surface_among
        for (const auto i : nearby) {
            const auto& b = boxes_[i];
            if (!b.covers(p.x, p.y)) continue;
            const auto top = b.top_at(p.x, p.y);
            if (!top) continue;
            WaterMiss here{Test::Window, p.d, p.x, p.y, *top, 0.0, &b};
            if (*top >= feet_z - window.below_cm && *top <= feet_z + window.above_cm) {
                bool anti = false;
                for (const auto a : anti_) anti = anti || boxes_[a].contains(p.x, p.y, *top);
                if (anti) {
                    here.test = Test::Anti;
                } else {
                    if (ground && *ground && !ground_here) ground_here = (*ground)(p.x, p.y);
                    if (!ground_here || !*ground_here || **ground_here < *top) continue;   // water, which `nearest` says first
                    here.test = Test::Ground;
                    here.ground_z = **ground_here;
                }
            }
            // Furthest along the tests first; points come nearest first; at one point, the surface nearest the feet.
            if (here.test > miss.test || (here.test == miss.test && here.distance_cm == miss.distance_cm &&
                                          std::abs(*top - feet_z) < std::abs(miss.surface_z - feet_z)))
                miss = here;
        }
        if (miss.test == Test::Ground) break;   // the last test, at the nearest point it refused
    }
    return miss;
}

}  // namespace aoc::world
