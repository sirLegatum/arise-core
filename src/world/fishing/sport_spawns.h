#pragma once
// Sport fishing population-area spawning, partition spreading and refill relocation
// (CacheDB t361/t234/t228/t230, CL439850). Where a hooked fish may swim: world/fishing/sport_water.h.
//
// Pure & header-only: no GameServer, no I/O. Tested directly by
// test_sport_fishing_spawns without a live server or database.
#include "world/fishing/sport_catalog.h"
#include "world/fishing/sport_rules.h"
#include "world/fishing/sport_settings.h"
#include "world/fishing/sport_state.h"
#include "world/water_volumes.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <optional>
#include <random>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace aoc::world::fishing {

/// Retail saltwater grounds sit 100 cm above sea_surface_z (3900 vs 3800).
inline constexpr double kSaltGroundZOffsetCm = 100.0;

/// Bounding-box origin of a population area (bounds min, or min(center - extent) across circles).
/// Verified to 0.01 cm against all 9 retail TUR_West radar points:
/// (bbox_min + 0.5 * PartitionLength) mod PartitionLength == (3323.26, 1088.15).
inline std::array<double, 2> sport_area_bbox_min(const SportPopulationArea& area) {
    if (area.circles.empty() && area.bounds) return {area.bounds->min_x, area.bounds->min_y};
    double min_x = std::numeric_limits<double>::infinity();
    double min_y = std::numeric_limits<double>::infinity();
    for (const auto& c : area.circles) {
        min_x = std::min(min_x, c.center[0] - c.extent_cm);
        min_y = std::min(min_y, c.center[1] - c.extent_cm);
    }
    if (!std::isfinite(min_x)) min_x = 0.0;
    if (!std::isfinite(min_y)) min_y = 0.0;
    return {min_x, min_y};
}

/// Whether partition-grid cell snapping is valid and enabled for `area`.
/// For rectangular `bounds` areas narrower than half a cell on either axis (or with extreme span/cell ratios),
/// grid snapping disables itself cleanly so narrow bounds still spawn instead of rejecting every snapped center.
inline bool sport_bounds_use_grid(const SportPopulationArea& area) {
    if (!area.prevent_overlap || !std::isfinite(area.partition_length_cm) || !(area.partition_length_cm >= 1.0))
        return false;
    if (area.bounds && area.circles.empty()) {
        const auto& b = *area.bounds;
        const double span_x = b.max_x - b.min_x;
        const double span_y = b.max_y - b.min_y;
        if (!std::isfinite(span_x) || !std::isfinite(span_y) || !(span_x > 0.0) || !(span_y > 0.0)) return false;
        const double pl = area.partition_length_cm;
        if (span_x < 0.5 * pl || span_y < 0.5 * pl) return false;
        if ((span_x / pl) > 1e12 || (span_y / pl) > 1e12) return false;
    }
    return true;
}

/// Whether a 3D world point lies within `area`'s 2D spawn footprint (rectangular `bounds` or weighted `circles`).
inline bool sport_point_in_area(const SportPopulationArea& area, const std::array<double, 3>& point) {
    if (area.bounds && area.circles.empty()) {
        const auto& b = *area.bounds;
        return point[0] >= b.min_x && point[0] <= b.max_x && point[1] >= b.min_y && point[1] <= b.max_y;
    }
    if (!area.circles.empty()) {
        const bool use_grid = sport_bounds_use_grid(area);
        const double pad = use_grid ? area.partition_length_cm * 0.75 : 0.0;
        for (const auto& c : area.circles) {
            if (c.weight <= 0) continue;
            if (sport_distance_2d(c.center, point) <= c.extent_cm + pad) return true;
        }
    }
    return false;
}

/// Active population areas combining catalog areas (when `inferred_grounds` is on) and configured extra areas.
/// When `inferred_grounds` is on, extra areas whose `name` collides with a catalog area are skipped (and recorded in
/// `skipped_names` if provided) so catalog areas are never shadowed or corrupted.
inline std::vector<SportPopulationArea> sport_effective_areas(const SportFishingCatalog& catalog,
                                                              const SportFishingSettings& settings,
                                                              std::vector<std::string>* skipped_names = nullptr) {
    std::vector<SportPopulationArea> areas;
    std::set<std::string> catalog_names;
    if (settings.inferred_grounds) {
        areas.reserve(catalog.areas().size() + settings.extra_population_areas.size());
        for (const auto& area : catalog.areas()) {
            catalog_names.insert(area.name);
            areas.push_back(area);
        }
    } else {
        areas.reserve(settings.extra_population_areas.size());
    }
    for (const auto& extra : settings.extra_population_areas) {
        if (!catalog_names.empty() && catalog_names.count(extra.name)) {
            if (skipped_names) skipped_names->push_back(extra.name);
            continue;
        }
        areas.push_back(extra);
    }
    return areas;
}

inline std::pair<int64_t, int64_t> sport_partition_cell(double x, double y, const std::array<double, 2>& bbox_min,
                                                        double partition_length_cm) {
    if (!std::isfinite(partition_length_cm) || !(partition_length_cm >= 1.0)) return {0, 0};
    const auto to_cell = [](double delta, double pl) -> int64_t {
        constexpr double kMaxCell = 1e15;
        const double q = std::floor(delta / pl);
        if (!std::isfinite(q)) return 0;
        return static_cast<int64_t>(std::clamp(q, -kMaxCell, kMaxCell));
    };
    return {to_cell(x - bbox_min[0], partition_length_cm), to_cell(y - bbox_min[1], partition_length_cm)};
}

inline std::array<double, 2> sport_partition_center(int64_t ix, int64_t iy, const std::array<double, 2>& bbox_min,
                                                    double partition_length_cm) {
    return {bbox_min[0] + (static_cast<double>(ix) + 0.5) * partition_length_cm,
            bbox_min[1] + (static_cast<double>(iy) + 0.5) * partition_length_cm};
}

/// Validates that `(x, y)` lies on the expected water surface (`Sea` for Salt, `Swim` for Fresh), optionally
/// requiring open ocean (`WaterVolumes::open_ocean_at`) and minimum depth below the surface when terrain is loaded.
/// When `water_volumes` is null or empty (e.g. unit tests without water data), accepts and keeps `ref_z`.
inline bool sport_water_point_valid(const WaterVolumes* water_volumes, SportWater water, double x, double y,
                                    double ref_z, double& out_z, const WaterGroundAt* ground = nullptr,
                                    double min_depth_cm = 0.0, bool require_open_ocean = false,
                                    bool use_surface_z_offset = false) {
    out_z = ref_z;
    if (!water_volumes || water_volumes->empty()) return true;

    // Memoize terrain floor query once per candidate (x, y) across open_ocean_at, surface_at, and depth checks.
    std::optional<std::optional<double>> cached_floor;
    auto memoized_floor = [&](double px, double py) -> std::optional<double> {
        if (px == x && py == y) {
            if (!cached_floor) cached_floor = (*ground)(px, py);
            return *cached_floor;
        }
        return (*ground)(px, py);
    };
    std::optional<WaterGroundAt> ground_wrapper;
    const WaterGroundAt* ground_cb = nullptr;
    if (ground && *ground) {
        ground_wrapper.emplace(memoized_floor);
        ground_cb = &*ground_wrapper;
    }
    const auto depth_ok = [&](double surface_z) -> bool {
        if (!(min_depth_cm > 0.0) || !ground_cb) return true;
        const auto floor = memoized_floor(x, y);
        return !floor || (surface_z - *floor) >= min_depth_cm;
    };

    if (water == SportWater::Fresh && use_surface_z_offset) {
        const auto hit = water_volumes->topmost_surface_at(x, y, WaterBox::Kind::Swim, ground_cb);
        if (!hit || !hit->box || hit->box->kind != WaterBox::Kind::Swim) return false;
        if (!depth_ok(hit->surface_z)) return false;
        out_z = hit->surface_z;
        return true;
    }

    const WaterWindow window{500.0, 500.0};
    if (water == SportWater::Salt && require_open_ocean) {
        double query_z = ref_z;
        if (use_surface_z_offset) {
            if (const auto sea_z = water_volumes->sea_surface_z()) {
                query_z = *sea_z;
            } else {
                const auto sea_hit = water_volumes->topmost_surface_at(x, y, WaterBox::Kind::Sea, ground_cb);
                if (!sea_hit || !sea_hit->box) return false;
                query_z = sea_hit->surface_z;
            }
        }
        if (!water_volumes->open_ocean_at(x, y, query_z, window, ground_cb)) return false;
        const auto hit = water_volumes->surface_at(x, y, query_z, window, ground_cb);
        if (!hit || !hit->box || hit->box->kind != WaterBox::Kind::Sea || hit->box->inland_body) return false;
        if (!depth_ok(hit->surface_z)) return false;
        out_z = use_surface_z_offset ? (hit->surface_z + kSaltGroundZOffsetCm) : ref_z;
        return true;
    }

    if (water == SportWater::Salt && use_surface_z_offset && !water_volumes->sea_surface_z()) {
        const auto hit = water_volumes->topmost_surface_at(x, y, WaterBox::Kind::Sea, ground_cb);
        if (!hit || !hit->box || hit->box->kind != WaterBox::Kind::Sea) return false;
        if (!depth_ok(hit->surface_z)) return false;
        out_z = hit->surface_z + kSaltGroundZOffsetCm;
        return true;
    }

    const auto hit = water_volumes->surface_at(x, y, ref_z, window, ground_cb);
    if (!hit || !hit->box) return false;
    const auto expected = water == SportWater::Fresh ? WaterBox::Kind::Swim : WaterBox::Kind::Sea;
    if (hit->box->kind != expected) return false;
    if (!depth_ok(hit->surface_z)) return false;
    // Retail saltwater grounds sit at circle Z (3900, 100 cm above sea 3800); freshwater grounds sit at lake surface Z.
    if (water == SportWater::Fresh) {
        out_z = hit->surface_z;
    } else if (use_surface_z_offset) {
        out_z = hit->surface_z + kSaltGroundZOffsetCm;
    }
    return true;
}

/// Spawns one ground inside `area` (weighted circles or rectangular bounds) respecting per-circle MaxNumSpawns,
/// PartitionLength cell centering and non-overlap when `prevent_overlap` is true, minimum 2D separation,
/// WaterVolumes containment, open-ocean filtering, and minimum water depth.
inline std::optional<SportGround> sport_spawn_in_area(const SportPopulationArea& area, size_t area_index,
                                                      const std::vector<SportGround>& existing, double now,
                                                      const WaterVolumes* water_volumes, double min_separation_cm,
                                                      std::mt19937_64& rng, uint64_t& serial,
                                                      const WaterGroundAt* ground = nullptr) {
    if (!area.has_geometry()) return std::nullopt;

    const auto bbox_min = sport_area_bbox_min(area);
    const bool use_grid = sport_bounds_use_grid(area);
    const double pl = area.partition_length_cm;
    std::uniform_real_distribution<double> uni(0.0, 1.0);

    const auto conflicts = [&](double x, double y, bool has_cell, int64_t cx, int64_t cy, double sep_cm) {
        for (const auto& g : existing) {
            if (g.expired(now)) continue;
            if (use_grid && has_cell && g.area_index == area_index && g.has_cell && g.cell_x == cx && g.cell_y == cy)
                return true;
            if (sep_cm > 0.0 && g.definition.water == area.water &&
                sport_distance_2d(g.definition.center, {x, y, 0.0}) < sep_cm)
                return true;
        }
        return false;
    };

    const auto make_ground = [&](size_t ci, double x, double y, double z, bool has_cell, int64_t cx, int64_t cy) {
        SportGround g;
        g.definition.center = {x, y, z};
        g.definition.water = area.water;
        g.definition.set = area.name;
        g.definition.observed = false;
        g.area_index = area_index;
        g.circle_index = ci;
        g.cell_x = cx;
        g.cell_y = cy;
        g.has_cell = has_cell;
        g.area_respawn_s = area.respawn_s;
        const uint64_t salt = (++serial * 0x9E3779B97F4A7C15ULL) ^
                              (static_cast<uint64_t>(std::llround(x)) << 20) ^
                              static_cast<uint64_t>(std::llround(y));
        g.tracking_guid = sport_ground_guid("", salt);
        return g;
    };

    // Two passes: preferred separation first, then relaxed to partition cell / non-overlap if tight.
    const std::array<double, 2> separations{min_separation_cm, use_grid ? pl : 0.0};

    if (area.circles.empty() && area.bounds) {
        const auto& b = *area.bounds;
        if (!std::isfinite(b.min_x) || !std::isfinite(b.max_x) || !std::isfinite(b.min_y) || !std::isfinite(b.max_y) ||
            !(b.min_x < b.max_x) || !(b.min_y < b.max_y) ||
            !std::isfinite(b.max_x - b.min_x) || !std::isfinite(b.max_y - b.min_y))
            return std::nullopt;
        if (b.z && !std::isfinite(*b.z)) return std::nullopt;

        const bool use_surface_offset = !b.z.has_value();
        double ref_z = 0.0;
        if (b.z) {
            ref_z = *b.z;
        } else if (area.water == SportWater::Salt) {
            ref_z = (water_volumes && water_volumes->sea_surface_z())
                        ? (*water_volumes->sea_surface_z() + kSaltGroundZOffsetCm)
                        : (3800.0 + kSaltGroundZOffsetCm);
        }

        // Precompute bounded 64x64 fallback sweep grid for narrow water strips inside wide bounds.
        constexpr int64_t kMaxGridAxis = 64;
        int64_t total_nx = kMaxGridAxis;
        int64_t total_ny = kMaxGridAxis;
        bool sweep_possible = true;
        if (use_grid) {
            const double raw_nx = std::floor((b.max_x - b.min_x) / pl - 0.5 + 1e-9) + 1.0;
            const double raw_ny = std::floor((b.max_y - b.min_y) / pl - 0.5 + 1e-9) + 1.0;
            if (!(raw_nx >= 1.0) || !(raw_ny >= 1.0)) {
                sweep_possible = false;
            } else {
                total_nx = static_cast<int64_t>(std::min(raw_nx, 1e12));
                total_ny = static_cast<int64_t>(std::min(raw_ny, 1e12));
            }
        }
        const int64_t nx = std::min(total_nx, kMaxGridAxis);
        const int64_t ny = std::min(total_ny, kMaxGridAxis);
        const int64_t total = nx * ny;
        const auto axis_cell = [](int64_t g, int64_t n, int64_t count) -> int64_t {
            if (n >= count || n <= 1) return g;
            return (g * (count - 1)) / (n - 1);
        };

        // Run random sampling and bounded deterministic sweep per separation tier before relaxing separation.
        for (const double sep_cm : separations) {
            for (int attempt = 0; attempt < 128; ++attempt) {
                double x = b.min_x + (b.max_x - b.min_x) * uni(rng);
                double y = b.min_y + (b.max_y - b.min_y) * uni(rng);
                int64_t cx = 0, cy = 0;
                bool has_cell = false;
                if (use_grid) {
                    std::tie(cx, cy) = sport_partition_cell(x, y, bbox_min, pl);
                    const auto centered = sport_partition_center(cx, cy, bbox_min, pl);
                    x = centered[0];
                    y = centered[1];
                    has_cell = true;
                    if (x < b.min_x || x > b.max_x || y < b.min_y || y > b.max_y) continue;
                }
                if (conflicts(x, y, has_cell, cx, cy, sep_cm)) continue;
                double z = ref_z;
                if (!sport_water_point_valid(water_volumes, area.water, x, y, ref_z, z, ground, area.min_depth_cm,
                                             area.require_open_ocean, use_surface_offset))
                    continue;
                return make_ground(SIZE_MAX, x, y, z, has_cell, cx, cy);
            }

            if (!sweep_possible || total <= 0) continue;
            const int64_t start = std::uniform_int_distribution<int64_t>(0, total - 1)(rng);
            for (int64_t step = 0; step < total; ++step) {
                const int64_t idx = (start + step) % total;
                const int64_t gx = idx % nx;
                const int64_t gy = idx / nx;
                double x = 0.0, y = 0.0;
                int64_t cx = 0, cy = 0;
                bool has_cell = false;
                if (use_grid) {
                    cx = axis_cell(gx, nx, total_nx);
                    cy = axis_cell(gy, ny, total_ny);
                    const auto centered = sport_partition_center(cx, cy, bbox_min, pl);
                    x = centered[0];
                    y = centered[1];
                    has_cell = true;
                    if (x < b.min_x || x > b.max_x || y < b.min_y || y > b.max_y) continue;
                } else {
                    x = b.min_x + (static_cast<double>(gx) + 0.5) * ((b.max_x - b.min_x) / static_cast<double>(nx));
                    y = b.min_y + (static_cast<double>(gy) + 0.5) * ((b.max_y - b.min_y) / static_cast<double>(ny));
                }
                if (conflicts(x, y, has_cell, cx, cy, sep_cm)) continue;
                double z = ref_z;
                if (!sport_water_point_valid(water_volumes, area.water, x, y, ref_z, z, ground, area.min_depth_cm,
                                             area.require_open_ocean, use_surface_offset))
                    continue;
                return make_ground(SIZE_MAX, x, y, z, has_cell, cx, cy);
            }
        }
        return std::nullopt;
    }

    std::vector<int> circle_counts(area.circles.size(), 0);
    for (const auto& g : existing) {
        if (g.expired(now) || g.area_index != area_index) continue;
        if (g.circle_index < circle_counts.size()) ++circle_counts[g.circle_index];
    }

    // Collect eligible circles (weight > 0 and under per-circle MaxNumSpawns cap).
    std::vector<size_t> eligible;
    std::vector<double> weights;
    for (size_t i = 0; i < area.circles.size(); ++i) {
        const auto& c = area.circles[i];
        if (c.weight <= 0) continue;
        if (c.max_spawns > 0 && circle_counts[i] >= c.max_spawns) continue;
        eligible.push_back(i);
        // Favor less-populated circles proportionally when spreading multiple spawns across unlimited circles,
        // preserving circle weights while preventing clustering in a single circle.
        weights.push_back(static_cast<double>(c.weight) / static_cast<double>(1 + circle_counts[i]));
    }
    if (eligible.empty()) return std::nullopt;

    constexpr double kTwoPi = 6.28318530717958647692;
    for (const double sep_cm : separations) {
        for (int attempt = 0; attempt < 64; ++attempt) {
            const size_t pick = sport_pick_weighted(weights, uni(rng));
            const size_t ci = eligible[pick];
            const auto& circle = area.circles[ci];
            const double radius = circle.extent_cm * std::sqrt(uni(rng));
            const double angle = kTwoPi * uni(rng);
            double x = circle.center[0] + radius * std::cos(angle);
            double y = circle.center[1] + radius * std::sin(angle);
            int64_t cx = 0, cy = 0;
            bool has_cell = false;
            if (use_grid) {
                std::tie(cx, cy) = sport_partition_cell(x, y, bbox_min, pl);
                const auto centered = sport_partition_center(cx, cy, bbox_min, pl);
                x = centered[0];
                y = centered[1];
                has_cell = true;
                // Keep snapped cell center within the circle (or within one cell diagonal of edge).
                if (sport_distance_2d(circle.center, {x, y, 0.0}) > circle.extent_cm + pl * 0.75) continue;
            }
            if (conflicts(x, y, has_cell, cx, cy, sep_cm)) continue;
            double z = circle.center[2];
            if (!sport_water_point_valid(water_volumes, area.water, x, y, circle.center[2], z, ground,
                                         area.min_depth_cm, area.require_open_ocean, false))
                continue;
            return make_ground(ci, x, y, z, has_cell, cx, cy);
        }
    }

    // Fallback: try verified circle centers directly so tight lakes never fail to spawn.
    for (const size_t ci : eligible) {
        const auto& circle = area.circles[ci];
        double x = circle.center[0], y = circle.center[1];
        int64_t cx = 0, cy = 0;
        bool has_cell = false;
        if (use_grid) {
            std::tie(cx, cy) = sport_partition_cell(x, y, bbox_min, pl);
            const auto centered = sport_partition_center(cx, cy, bbox_min, pl);
            x = centered[0];
            y = centered[1];
            has_cell = true;
        }
        if (conflicts(x, y, has_cell, cx, cy, use_grid ? pl : 0.0)) continue;
        double z = circle.center[2];
        if (!sport_water_point_valid(water_volumes, area.water, x, y, circle.center[2], z, ground,
                                     area.min_depth_cm, area.require_open_ocean, false))
            continue;
        return make_ground(ci, x, y, z, has_cell, cx, cy);
    }
    return std::nullopt;
}

/// Preferred minimum separation between grounds of the same water type so capsules do not stack.
inline double sport_min_separation_cm(const SportPopulationArea& area, const SportFishingSettings& settings) {
    const double radius = settings.radius_for(area.water);
    if (area.prevent_overlap && area.partition_length_cm > 0.0)
        return std::max(area.partition_length_cm * 2.0, radius * 1.5);
    return area.partition_length_cm > 0.0 ? area.partition_length_cm : radius;
}

/// Builds the initial set of fishing grounds from effective population areas (catalog + configured extra areas)
/// or observed TUR_West radar grounds (plus any configured extra areas when `inferred_grounds` is off).
inline std::vector<SportGround> sport_build_initial_grounds(const SportFishingCatalog& catalog,
                                                            const SportFishingSettings& settings,
                                                            const WaterVolumes* water_volumes,
                                                            std::mt19937_64& rng, uint64_t& serial,
                                                            const WaterGroundAt* ground = nullptr) {
    std::vector<SportGround> built;
    const auto areas = sport_effective_areas(catalog, settings);
    const auto spawn_areas = [&]() {
        for (size_t ai = 0; ai < areas.size(); ++ai) {
            const auto& area = areas[ai];
            if (area.water == SportWater::Salt ? !settings.saltwater : !settings.freshwater) continue;
            const int low = std::max(0, area.min_spawns);
            const int high = std::max(low, area.max_spawns);
            const int target = high > low ? std::uniform_int_distribution<int>(low, high)(rng) : low;
            const double sep = sport_min_separation_cm(area, settings);
            for (int n = 0; n < target; ++n) {
                auto spawned = sport_spawn_in_area(area, ai, built, 0.0, water_volumes, sep, rng, serial, ground);
                if (!spawned) break;
                built.push_back(std::move(*spawned));
            }
        }
    };
    if (settings.inferred_grounds && !catalog.areas().empty()) {
        spawn_areas();
        return built;
    }
    size_t index = 0;
    for (const auto& definition : catalog.grounds()) {
        ++index;
        if (definition.water == SportWater::Salt ? !settings.saltwater : !settings.freshwater) continue;
        if (!definition.observed && !settings.inferred_grounds) continue;
        SportGround g;
        g.definition = definition;
        g.area_respawn_s = definition.water == SportWater::Fresh ? 150.0 : 300.0;
        const auto salt = (static_cast<uint64_t>(index) << 48) ^ static_cast<uint64_t>(std::llround(definition.center[0])) ^
                          (static_cast<uint64_t>(std::llround(definition.center[1])) << 20);
        g.tracking_guid = sport_ground_guid(definition.tracking_guid, salt);
        built.push_back(std::move(g));
    }
    if (!areas.empty()) spawn_areas();
    return built;
}

}  // namespace aoc::world::fishing
