#pragma once
// Sport fishing's switches, config/sport-fishing.json (docs/sport-fishing.md
// "What is inferred"). Every piece of the minigame retail's 13 captures do
// not show is one of these, with retail's behaviour -- where a capture shows
// it -- as the default. An absent file is the defaults; a value of the wrong
// kind keeps its default and is said once (`warnings`).
#include "world/fishing/sport_catalog.h"
#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <limits>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <vector>
#include <nlohmann/json.hpp>

namespace aoc::world::fishing {

namespace detail {

inline bool is_blank_text(std::string_view text) {
    return std::all_of(text.begin(), text.end(), [](unsigned char ch) { return std::isspace(ch) != 0; });
}

inline void push_warning(std::vector<std::string>* warnings, std::string message) {
    if (warnings) warnings->push_back(std::move(message));
}

inline bool read_finite_double(const nlohmann::json& value, double& out) {
    if (!value.is_number()) return false;
    const double x = value.get<double>();
    if (!std::isfinite(x)) return false;
    out = x;
    return true;
}

inline bool read_whole_int(const nlohmann::json& value, int& out) {
    if (!value.is_number_integer()) return false;
    if (value.is_number_unsigned()) {
        const uint64_t u = value.get<uint64_t>();
        if (u > static_cast<uint64_t>(std::numeric_limits<int>::max())) return false;
        out = static_cast<int>(u);
        return true;
    }
    const int64_t n = value.get<int64_t>();
    if (n < std::numeric_limits<int>::min() || n > std::numeric_limits<int>::max()) return false;
    out = static_cast<int>(n);
    return true;
}

/// Validates a dynamic bounds anchor ("sea_min_x"/"sea_max_x" for X, "sea_min_y"/"sea_max_y" for Y, or "node:<name>").
inline bool is_valid_bound_anchor(std::string_view anchor, bool is_x) {
    if (is_x && (anchor == "sea_min_x" || anchor == "sea_max_x")) return true;
    if (!is_x && (anchor == "sea_min_y" || anchor == "sea_max_y")) return true;
    constexpr std::string_view kNodePrefix = "node:";
    return anchor.size() > kNodePrefix.size() && anchor.compare(0, kNodePrefix.size(), kNodePrefix) == 0 &&
           !is_blank_text(anchor.substr(kNodePrefix.size()));
}

/// Parses one bounds edge (finite world cm, anchor string, or `{anchor, offset_cm}` object).
inline bool parse_bound_edge(const nlohmann::json& bounds_obj, const std::string& prefix, const char* key, bool is_x,
                             double& static_val, std::optional<SportAreaBoundEdge>& spec,
                             std::vector<std::string>* warnings) {
    const auto edge_it = bounds_obj.find(key);
    if (edge_it == bounds_obj.end()) {
        push_warning(warnings, prefix + ".bounds." + key + " is missing; skipped");
        return false;
    }
    if (edge_it->is_number()) {
        if (!read_finite_double(*edge_it, static_val)) {
            push_warning(warnings, prefix + ".bounds." + key + " must be a finite number; skipped");
            return false;
        }
        spec.reset();
        return true;
    }
    if (edge_it->is_string()) {
        const auto& anchor = edge_it->get_ref<const std::string&>();
        if (!is_valid_bound_anchor(anchor, is_x)) {
            push_warning(warnings, prefix + ".bounds." + key + " has invalid anchor \"" + anchor + "\"; skipped");
            return false;
        }
        static_val = 0.0;
        spec = SportAreaBoundEdge{0.0, anchor};
        return true;
    }
    if (edge_it->is_object()) {
        const auto anchor_it = edge_it->find("anchor");
        if (anchor_it == edge_it->end() || !anchor_it->is_string() ||
            !is_valid_bound_anchor(anchor_it->get_ref<const std::string&>(), is_x)) {
            push_warning(warnings, prefix + ".bounds." + key + ".anchor is missing or invalid; skipped");
            return false;
        }
        double offset = 0.0;
        if (const auto off_it = edge_it->find("offset_cm"); off_it != edge_it->end() && !off_it->is_null()) {
            if (!read_finite_double(*off_it, offset)) {
                push_warning(warnings, prefix + ".bounds." + key + ".offset_cm must be a finite number; skipped");
                return false;
            }
        }
        static_val = 0.0;
        spec = SportAreaBoundEdge{offset, anchor_it->get<std::string>()};
        return true;
    }
    push_warning(warnings, prefix + ".bounds." + key +
                               " must be a finite number, anchor string, or {anchor, offset_cm}; skipped");
    return false;
}

/// Parses and validates a rectangular `bounds` object for an `extra_population_areas` entry.
inline bool parse_area_bounds(const nlohmann::json& bounds_val, const std::string& prefix,
                              std::optional<SportAreaBounds>& out, std::vector<std::string>* warnings) {
    if (!bounds_val.is_object()) {
        push_warning(warnings, prefix + ".bounds is not an object; skipped");
        return false;
    }
    SportAreaBounds b;
    if (!parse_bound_edge(bounds_val, prefix, "min_x", true, b.min_x, b.min_x_spec, warnings) ||
        !parse_bound_edge(bounds_val, prefix, "max_x", true, b.max_x, b.max_x_spec, warnings) ||
        !parse_bound_edge(bounds_val, prefix, "min_y", false, b.min_y, b.min_y_spec, warnings) ||
        !parse_bound_edge(bounds_val, prefix, "max_y", false, b.max_y, b.max_y_spec, warnings)) {
        return false;
    }
    const bool static_x = !b.min_x_spec && !b.max_x_spec;
    const bool static_y = !b.min_y_spec && !b.max_y_spec;
    if ((static_x && (!(b.min_x < b.max_x) || !std::isfinite(b.max_x - b.min_x))) ||
        (static_y && (!(b.min_y < b.max_y) || !std::isfinite(b.max_y - b.min_y)))) {
        push_warning(warnings, prefix + ".bounds requires finite min_x < max_x and min_y < max_y with finite span; skipped");
        return false;
    }
    if (const auto z_it = bounds_val.find("z"); z_it != bounds_val.end() && !z_it->is_null()) {
        double z = 0.0;
        if (!read_finite_double(*z_it, z)) {
            push_warning(warnings, prefix + ".bounds.z is not a finite number; skipped");
            return false;
        }
        b.z = z;
    }
    out = std::move(b);
    return true;
}

/// Parses and validates a non-empty `circles` array for an `extra_population_areas` entry.
inline bool parse_area_circles(const nlohmann::json& circles_val, const std::string& prefix,
                               std::vector<SportAreaCircle>& out, std::vector<std::string>* warnings) {
    if (!circles_val.is_array() || circles_val.empty()) {
        push_warning(warnings, prefix + ".circles must be a non-empty array; skipped");
        return false;
    }
    for (size_t ci = 0; ci < circles_val.size(); ++ci) {
        const auto& crow = circles_val[ci];
        const std::string cprefix = prefix + ".circles[" + std::to_string(ci) + "]";
        if (!crow.is_object()) {
            push_warning(warnings, cprefix + " is not an object; area skipped");
            return false;
        }
        const auto center_it = crow.find("center");
        if (center_it == crow.end() || !center_it->is_array() || center_it->size() != 3) {
            push_warning(warnings, cprefix + ".center must be [x, y, z]; area skipped");
            return false;
        }
        SportAreaCircle sc;
        if (!read_finite_double((*center_it)[0], sc.center[0]) ||
            !read_finite_double((*center_it)[1], sc.center[1]) ||
            !read_finite_double((*center_it)[2], sc.center[2])) {
            push_warning(warnings, cprefix + ".center components must be finite numbers; area skipped");
            return false;
        }
        const auto ext_it = crow.find("extent_cm");
        if (ext_it == crow.end() || !read_finite_double(*ext_it, sc.extent_cm) || !(sc.extent_cm > 0.0)) {
            push_warning(warnings, cprefix + ".extent_cm must be a finite number > 0; area skipped");
            return false;
        }
        if (const auto w_it = crow.find("weight"); w_it != crow.end()) {
            if (!read_whole_int(*w_it, sc.weight) || sc.weight <= 0) {
                push_warning(warnings, cprefix + ".weight must be a positive whole number; area skipped");
                return false;
            }
        }
        if (const auto ms_it = crow.find("max_spawns"); ms_it != crow.end()) {
            if (!read_whole_int(*ms_it, sc.max_spawns)) {
                push_warning(warnings, cprefix + ".max_spawns must be a whole number; area skipped");
                return false;
            }
        }
        out.push_back(sc);
    }
    return !out.empty();
}

/// Parses and validates `min_spawns` / `max_spawns` for an `extra_population_areas` entry.
inline bool parse_area_spawn_counts(const nlohmann::json& row, const std::string& prefix,
                                    SportPopulationArea& area, std::vector<std::string>* warnings) {
    const auto max_it = row.find("max_spawns");
    const auto min_it = row.find("min_spawns");
    int max_spawns = 0;
    bool has_max = false;
    if (max_it != row.end()) {
        if (!read_whole_int(*max_it, max_spawns) || max_spawns < 1) {
            push_warning(warnings, prefix + ".max_spawns must be a whole number >= 1; skipped");
            return false;
        }
        has_max = true;
    }
    int min_spawns = 0;
    bool has_valid_min = false;
    if (min_it != row.end()) {
        if (read_whole_int(*min_it, min_spawns)) {
            has_valid_min = true;
        } else if (has_max) {
            push_warning(warnings, prefix + ".min_spawns is not a whole number; defaulting to max_spawns");
        }
    }
    if (!has_max) {
        if (has_valid_min && min_spawns >= 1) {
            max_spawns = min_spawns;
        } else {
            push_warning(warnings, prefix + " requires max_spawns >= 1 (or min_spawns >= 1); skipped");
            return false;
        }
    }
    area.max_spawns = max_spawns;
    if (!has_valid_min) {
        area.min_spawns = max_spawns;
    } else if (min_spawns < 0) {
        push_warning(warnings, prefix + ".min_spawns < 0; clamped to 0");
        area.min_spawns = 0;
    } else if (min_spawns > max_spawns) {
        push_warning(warnings, prefix + ".min_spawns > max_spawns; clamped to max_spawns");
        area.min_spawns = max_spawns;
    } else {
        area.min_spawns = min_spawns;
    }
    return true;
}

/// Parses one `extra_population_areas` entry non-throwingly; returns std::nullopt when disabled or invalid.
inline std::optional<SportPopulationArea> parse_extra_population_area(const nlohmann::json& row, size_t index,
                                                                      const std::set<std::string>& seen_names,
                                                                      std::vector<std::string>* warnings) {
    const std::string prefix = "extra_population_areas[" + std::to_string(index) + "]";
    if (!row.is_object()) {
        push_warning(warnings, prefix + " is not an object; skipped");
        return std::nullopt;
    }
    if (const auto en = row.find("enabled"); en != row.end()) {
        if (!en->is_boolean()) {
            push_warning(warnings, prefix + ".enabled is not true or false; skipped");
            return std::nullopt;
        }
        if (!en->get<bool>()) return std::nullopt;
    }

    const auto name_it = row.find("name");
    if (name_it == row.end() || !name_it->is_string() || is_blank_text(name_it->get_ref<const std::string&>())) {
        push_warning(warnings, prefix + ".name must be a non-empty string; skipped");
        return std::nullopt;
    }
    SportPopulationArea area;
    area.name = name_it->get<std::string>();
    if (area.name == "gm") {
        push_warning(warnings, prefix + ".name \"gm\" is reserved; skipped");
        return std::nullopt;
    }
    if (seen_names.count(area.name)) {
        push_warning(warnings, prefix + ": duplicate area name \"" + area.name + "\"; skipped");
        return std::nullopt;
    }

    if (const auto water_it = row.find("water"); water_it != row.end()) {
        if (!water_it->is_string()) {
            push_warning(warnings, prefix + ".water must be \"Salt\" or \"Fresh\"; skipped");
            return std::nullopt;
        }
        const auto& w = water_it->get_ref<const std::string&>();
        if (w == "Salt") {
            area.water = SportWater::Salt;
        } else if (w == "Fresh") {
            area.water = SportWater::Fresh;
        } else {
            push_warning(warnings, prefix + ".water is Salt or Fresh, not \"" + w + "\"; skipped");
            return std::nullopt;
        }
    }

    const auto bounds_it = row.find("bounds");
    const auto circles_it = row.find("circles");
    const bool has_bounds = bounds_it != row.end() && !bounds_it->is_null();
    const bool has_circles = circles_it != row.end() && !circles_it->is_null();
    if (has_bounds && has_circles) {
        push_warning(warnings, prefix + " specifies both bounds and circles; skipped");
        return std::nullopt;
    }
    if (!has_bounds && !has_circles) {
        push_warning(warnings, prefix + " requires either bounds or circles; skipped");
        return std::nullopt;
    }
    if (has_bounds) {
        if (!parse_area_bounds(*bounds_it, prefix, area.bounds, warnings)) return std::nullopt;
    } else {
        if (!parse_area_circles(*circles_it, prefix, area.circles, warnings)) return std::nullopt;
    }
    if (!parse_area_spawn_counts(row, prefix, area, warnings)) return std::nullopt;

    const bool is_salt = area.water == SportWater::Salt;
    area.force_respawn = 0;
    if (const auto fr_it = row.find("force_respawn"); fr_it != row.end()) {
        int fr = 0;
        if (read_whole_int(*fr_it, fr) && fr >= 0) {
            area.force_respawn = fr;
        } else {
            push_warning(warnings, prefix + ".force_respawn is not a whole number >= 0; its default stays");
        }
    }

    area.prevent_overlap = true;
    if (const auto po_it = row.find("prevent_overlap"); po_it != row.end()) {
        if (po_it->is_boolean()) {
            area.prevent_overlap = po_it->get<bool>();
        } else {
            push_warning(warnings, prefix + ".prevent_overlap is not true or false; its default stays");
        }
    }

    area.partition_length_cm = is_salt ? 30000.0 : 10000.0;
    if (const auto pl_it = row.find("partition_length_cm"); pl_it != row.end()) {
        double pl = 0.0;
        if (read_finite_double(*pl_it, pl) && (pl == 0.0 || pl >= 1.0)) {
            area.partition_length_cm = pl;
        } else {
            push_warning(warnings, prefix + ".partition_length_cm must be 0 or >= 1; its default stays");
        }
    }

    area.respawn_s = is_salt ? 300.0 : 150.0;
    if (const auto rs_it = row.find("respawn_s"); rs_it != row.end()) {
        double rs = 0.0;
        if (read_finite_double(*rs_it, rs) && rs > 0.0) {
            area.respawn_s = rs;
        } else {
            push_warning(warnings, prefix + ".respawn_s is not a finite number > 0; its default stays");
        }
    }

    area.min_depth_cm = is_salt ? 500.0 : 0.0;
    if (const auto md_it = row.find("min_depth_cm"); md_it != row.end()) {
        double md = 0.0;
        if (read_finite_double(*md_it, md) && md >= 0.0) {
            area.min_depth_cm = md;
        } else {
            push_warning(warnings, prefix + ".min_depth_cm is not a finite number >= 0; its default stays");
        }
    }

    const auto parse_salt_clearance = [&](const char* key, double& out) {
        out = 0.0;
        const auto it = row.find(key);
        if (it == row.end()) return;
        double value = 0.0;
        if (!read_finite_double(*it, value) || value < 0.0) {
            push_warning(warnings, prefix + "." + key + " is not a finite number >= 0; its default stays");
        } else if (!is_salt) {
            if (value > 0.0) {
                push_warning(warnings, prefix + "." + key + " applies to Salt areas only; ignored for Fresh");
            }
        } else {
            out = value;
        }
    };
    parse_salt_clearance("min_shore_distance_cm", area.min_shore_distance_cm);
    parse_salt_clearance("min_edge_distance_cm", area.min_edge_distance_cm);

    area.require_open_ocean = is_salt;
    if (const auto oo_it = row.find("require_open_ocean"); oo_it != row.end()) {
        if (!oo_it->is_boolean()) {
            push_warning(warnings, prefix + ".require_open_ocean is not true or false; its default stays");
        } else if (is_salt) {
            area.require_open_ocean = oo_it->get<bool>();
        }
    }
    if (is_salt && !area.require_open_ocean) {
        if (area.min_shore_distance_cm > 0.0) {
            push_warning(warnings, prefix + ".min_shore_distance_cm requires require_open_ocean: true; ignored");
            area.min_shore_distance_cm = 0.0;
        }
        if (area.min_edge_distance_cm > 0.0) {
            push_warning(warnings, prefix + ".min_edge_distance_cm requires require_open_ocean: true; ignored");
            area.min_edge_distance_cm = 0.0;
        }
    }
    return area;
}

/// Parses the optional `extra_population_areas` array from `config/sport-fishing.json` non-throwingly.
inline void parse_extra_population_areas(const nlohmann::json& entries, std::vector<SportPopulationArea>& out,
                                         std::vector<std::string>* warnings) {
    if (!entries.is_array()) {
        push_warning(warnings, "extra_population_areas is not an array; its default stays");
        return;
    }
    std::set<std::string> seen_names;
    for (size_t i = 0; i < entries.size(); ++i) {
        auto parsed = parse_extra_population_area(entries[i], i, seen_names, warnings);
        if (!parsed) continue;
        seen_names.insert(parsed->name);
        out.push_back(std::move(*parsed));
    }
}

}  // namespace detail

struct SportFishingSettings {
    bool enabled = true;                  // off: every sport cast and chum is refused
    bool saltwater = true;                // CacheDB Sport_Fishing_Deep_Sea areas (or observed TUR grounds)
    bool freshwater = true;               // CacheDB Sport_Fishing_Fresh_Water areas (Anvils, Riverlands, Jundark)
    bool inferred_grounds = true;         // spawn all CacheDB population areas; false: only the 9 observed TUR points
    bool grant_records_to_load = true;    // the 8 fishing abilities in RecordsToLoad (retail's list)
    // The five counters in KnownAbilities for a character that knows the sport cast: the client fails an ability
    // it does not know (sport_rules.h sport_known_abilities). INFERRED: that they come with the cast.
    bool counters_known = true;
    bool require_chum = true;             // a cast needs a chummed ground
    double ground_radius_cm = 5000;       // legacy override; retail capsules are 5000 cm salt / 4000 cm fresh
    double ground_radius_salt_cm = 5000;  // BP_FishingGroundMed_C FishingGroundCapsule.CapsuleRadius
    double ground_radius_fresh_cm = 4000; // BP_FishingGroundFreshwaterMed_C FishingGroundCapsule.CapsuleRadius
    std::string ground_tracking = "range";  // "range": every ground in range on the radar; "off": none
    double ground_tracking_range_cm = 150000;  // the Corsair radar's "Fish Node Scan Range 1500 m"
    double ground_tracking_interval_s = 1.0;
    bool send_current_fishing_grounds = false;  // PlayerInfo CurrentFishingGrounds = [] on leaving one
    // Each ground in range is an AFishingGround actor open on the client, and PlayerInfo CurrentFishingGrounds
    // names the ones the player stands in -- what the client's IsWithinFishingGround / IsWithinActiveFishingGround
    // read for the chum's and the cast's requirements. Range matches BP_FishingGroundBase_C NetCullDistance (250 m).
    bool ground_actors = true;
    double ground_actor_range_cm = 25000;
    std::string ground_actor_class_salt = "/Game/Blueprints/BP_FishingGroundMed.BP_FishingGroundMed_C";
    std::string ground_actor_class_fresh =
        "/Game/Blueprints/BP_FishingGroundFreshwaterMed.BP_FishingGroundFreshwaterMed_C";
    double chum_duration_s = 3600;
    // < 0: use each area's retail CacheDB RespawnTime (300 s salt / 150 s fresh); 0: never respawn; > 0: override.
    double ground_respawn_s = -1;
    int max_fish_hooked = 200;            // BP_FishingGround{Med,FreshwaterMed}_C MaxFishHookedCount; 0: unlimited
    double hook_first_roll_s = 6.0;
    double hook_roll_interval_s = 3.0;
    double hook_chance_scale = 1.0;       // times the lure's Hook_Rate per roll
    double cast_cancel_move_cm = 100;     // INFERRED: the CancelOnMove branch's distance ("distance" only)
    // What ends a cast still waiting for a bite when the player moves. "moving": retail's CancelOnMove
    // branch, IsMoving(GetOwner()) -- a step with input, on land or on a deck (retail's first step, ~9 cm,
    // ended the cast 0.1 s later, aoc_tank_sports_fishing_20260203_234713 pkt23361); "distance": the old rule,
    // cast_cancel_move_cm from where the cast was made, which a deck never moves.
    std::string cast_cancel_on = "moving";
    double cast_cancel_move_grace_s = 0.5;  // a step this soon after the press is the cast's own (fishing.json's)
    // INFERRED: the sport cast pressed again while it waits is a fresh cast (its one montage variant, a new
    // DefaultGroup use replacing the old, as retail's pkt19666 and pkt1793 replace theirs); off: refused.
    bool recast_replaces = true;
    // INFERRED: Cast Fishing Pole and the sport cast are one DefaultGroup use at a time. The AFK cast pressed
    // during a sport cast's wait replaces it (a fish on the line refuses it); the sport cast is refused while
    // Cast Fishing Pole runs (its only montage variant needs Fishing_Buff == 0). Off: both run side by side.
    bool exclusive_with_afk = true;
    // What taking the gear off does to a sport session at once: "rod_and_lure" (the rod or the lure leaving
    // slot 35 / 74 ends a cast and lets a hooked fish escape), "rod" (the lure's leaving waits for the next
    // hook roll), "off" (only the hook roll looks). Retail's Durability_Cancel reads the rod's slot; no branch
    // reads the lure (INFERRED either way).
    std::string end_on_unequip = "rod_and_lure";
    // EActionBarType::Fishing (19), slots 0-4: the five counters (Pull Right, Pull Left, Rapid Reel, Slow Reel,
    // Ease Line) the "Sport Fishing - Ability 1-5" keys press. Off: none goes out, not even the ones a hook stored.
    bool fishing_bar = true;
    // When bank 19 gets them. "hook": retail's HookFish (protocol-ref) fills the bank at the bite, and the character
    // keeps it -- into the stored bar, so every later full bar carries them. Retail's full bars of players who had
    // fished hold the five, and those of players with none on the bar hold no bank 19 at all (docs/sport-fishing.md
    // 9 and 12). "every_bar": the old way, added to every full bar and sent at a connection's first cast, never
    // stored -- every character's every full bar holds the five, a fresh one's too (Round 11, reports 17 and 20).
    std::string fishing_bar_at = "hook";
    bool no_bite_callout = false;         // retail's 120 s with no bite was never captured
    std::string tick_source = "server";   // "server": 0.5 s ticks on our clock; "client_requests": answer 22s
    std::string problem_weights = "observed";  // "observed": retail's frequencies; "uniform"
    double repeat_weight_factor = 0.5;    // the weight of repeating the last problem
    std::string root_motion = "velocity_table";  // "velocity_table": the fish moves; "in_place": it does not
    double movement_hz = 15;
    bool send_idle_movement = false;
    bool execute = true;                  // the critical catch
    double execute_threshold = 0.075;
    int execute_after_turns = 2;
    std::string execute_flight = "teleport";  // "teleport" (the arc of retail's keyframes is not built)
    int escape_strain_limit = 30;
    bool fight_timer = true;              // TEMP_FISH_FightTimer by size, then the fish escapes
    bool debug_timer_despawn = true;      // 30 s without a problem: the fish despawns
    // INFERRED: farther from the fish than where it surfaced plus this, it escapes. Retail's line never parted
    // and its fish were up to 70 m from the fisher; 5000 ended most fights a fisher answered right.
    double max_line_cm = 30000;
    // INFERRED (#1875): deepest a hooked fish may dive below where it surfaced. One retail Dive drops 403 cm/s for
    // 3 s (1209 cm); without a floor below surface_z, consecutive Dives with the 3.07 s gap sank fish 25-50+ m into
    // deep ocean water where they became unfishable. 0 disables the depth clamp.
    double max_dive_depth_cm = 1250;
    // INFERRED (#1875, #1912): 2D distance from the fisher at which the next decision forces FISHING_Fish_Breach so
    // the fish swims back before crossing the counters' 80 m client range (design/ability-targeting.json
    // valid_distance 8000; retail's 13 captures drifted up to ~70 m). At 68 m, any properly answered Run stays
    // inside 80 m 3D (~78.6 m max at max_dive_depth_cm), while a missed/unanswered Run past ~60 m can still escape
    // as on retail without inflating Breach (Rapid Reel) frequency. 0 disables distance-forced Breach.
    double breach_return_distance_cm = 6800;
    // INFERRED (optional): maximum FISHING_Fish_Run (swim-away) moves allowed without a reel/attack move (Dive or
    // Breach) in between. 0 (retail default) disables the cap so observed retail problem weights (~24% Run) hold.
    int max_runs_without_reel = 0;
    bool encounter_ending_callout = false;
    bool passive_strain_confirmation = false;
    bool keep_lure = true;                // U < 0.001 x Fishing level keeps the lure
    bool lure_kept_callout = true;
    double rod_durability_loss = 10;
    std::string crate_roll = "correlated";  // "correlated" or "independent"
    double crate_weight_noise = 0.12;
    double corpse_lifetime_s = 120;
    double corpse_close_after_take_ms = 30;
    // INFERRED: a caught fish's corpse farther than this from the fisher (2D) is laid 2.6 m from them, where a
    // Breach's swim back leaves a fish; retail's ten lay 1.5-20.6 m off and were all taken. 0: never.
    double corpse_bring_in_cm = 2000;
    bool clear_npc_attackers_on_escape = true;
    std::map<std::string, std::vector<double>> info_ranges{{"Small", {1, 10}}, {"Medium", {10, 20}},
                                                           {"Large", {20, 30}}};
    bool gm_commands = true;
    // This server's own, beside the spec's:
    bool fish_lawless_buff = true;        // retail's open-sea fish carried Lawless_Buff in its open
    bool fish_to_watchers = true;         // the players watching a fisher are shown the hooked fish (#1775)
    bool player_in_combat = true;         // the fisher shows in combat from the first landed tick
    bool crate_custom_data = true;        // the crate carries FishLength (6) and FishWeight (7)
    double sale_reach_cm = 1000;          // a crate sale's reach, as the trader's
    std::vector<SportPopulationArea> extra_population_areas;  // optional config-defined spawn areas (empty: strict retail)

    bool velocity_table() const { return root_motion != "in_place"; }
    bool client_ticks() const { return tick_source == "client_requests"; }
    bool tracking_on() const { return ground_tracking != "off"; }
    bool fishing_bar_on_hook() const { return fishing_bar_at != "every_bar"; }
    double radius_for(SportWater water) const {
        return water == SportWater::Fresh ? ground_radius_fresh_cm : ground_radius_salt_cm;
    }
    double respawn_for(SportWater water, double area_respawn_s = 0.0) const {
        if (ground_respawn_s == 0.0) return 0.0;
        if (ground_respawn_s > 0.0) return ground_respawn_s;
        if (area_respawn_s > 0.0) return area_respawn_s;
        return water == SportWater::Fresh ? 150.0 : 300.0;
    }

    static SportFishingSettings from_json(const nlohmann::json& d, std::vector<std::string>* warnings = nullptr) {
        SportFishingSettings s;
        const auto warn = [&](const std::string& key, const char* kind) {
            if (warnings) warnings->push_back(key + " is not " + kind + "; its default stays");
        };
        const auto flag = [&](const char* key, bool& into) {
            const auto it = d.find(key);
            if (it == d.end()) return;
            if (it->is_boolean()) into = it->get<bool>(); else warn(key, "true or false");
        };
        const auto number = [&](const char* key, double& into) {
            const auto it = d.find(key);
            if (it == d.end()) return;
            if (it->is_number()) into = it->get<double>(); else warn(key, "a number");
        };
        const auto whole = [&](const char* key, int& into) {
            const auto it = d.find(key);
            if (it == d.end()) return;
            if (it->is_number_integer()) into = it->get<int>(); else warn(key, "a whole number");
        };
        const auto word = [&](const char* key, std::string& into, std::initializer_list<const char*> allowed) {
            const auto it = d.find(key);
            if (it == d.end()) return;
            if (!it->is_string()) return warn(key, "a word");
            const auto value = it->get<std::string>();
            for (const auto* one : allowed)
                if (value == one) { into = value; return; }
            std::string list;
            for (const auto* one : allowed) list += (list.empty() ? "" : " or ") + std::string(one);
            if (warnings) warnings->push_back(std::string(key) + " is " + list + ", not \"" + value + "\"; its default stays");
        };
        flag("enabled", s.enabled);
        flag("saltwater", s.saltwater);
        flag("freshwater", s.freshwater);
        flag("inferred_grounds", s.inferred_grounds);
        flag("grant_records_to_load", s.grant_records_to_load);
        flag("counters_known", s.counters_known);
        flag("require_chum", s.require_chum);
        const bool has_legacy_radius = d.contains("ground_radius_cm");
        number("ground_radius_cm", s.ground_radius_cm);
        number("ground_radius_salt_cm", s.ground_radius_salt_cm);
        number("ground_radius_fresh_cm", s.ground_radius_fresh_cm);
        if (has_legacy_radius) {
            if (!d.contains("ground_radius_salt_cm")) s.ground_radius_salt_cm = s.ground_radius_cm;
            if (!d.contains("ground_radius_fresh_cm")) s.ground_radius_fresh_cm = s.ground_radius_cm;
        }
        word("ground_tracking", s.ground_tracking, {"range", "off"});
        number("ground_tracking_range_cm", s.ground_tracking_range_cm);
        number("ground_tracking_interval_s", s.ground_tracking_interval_s);
        flag("send_current_fishing_grounds", s.send_current_fishing_grounds);
        flag("ground_actors", s.ground_actors);
        number("ground_actor_range_cm", s.ground_actor_range_cm);
        const auto class_path = [&](const char* key, std::string& into) {
            const auto it = d.find(key);
            if (it == d.end()) return;
            const auto value = it->is_string() ? it->get<std::string>() : std::string{};
            const auto dot = value.rfind('.');
            if (value.rfind("/Game/", 0) == 0 && dot != std::string::npos && dot + 3 < value.size() &&
                value.compare(value.size() - 2, 2, "_C") == 0)
                into = value;
            else
                warn(key, "a class path /Game/<package>.<Class>_C");
        };
        class_path("ground_actor_class_salt", s.ground_actor_class_salt);
        class_path("ground_actor_class_fresh", s.ground_actor_class_fresh);
        number("chum_duration_s", s.chum_duration_s);
        number("ground_respawn_s", s.ground_respawn_s);
        whole("max_fish_hooked", s.max_fish_hooked);
        number("hook_first_roll_s", s.hook_first_roll_s);
        number("hook_roll_interval_s", s.hook_roll_interval_s);
        number("hook_chance_scale", s.hook_chance_scale);
        number("cast_cancel_move_cm", s.cast_cancel_move_cm);
        word("cast_cancel_on", s.cast_cancel_on, {"moving", "distance"});
        number("cast_cancel_move_grace_s", s.cast_cancel_move_grace_s);
        flag("recast_replaces", s.recast_replaces);
        flag("exclusive_with_afk", s.exclusive_with_afk);
        word("end_on_unequip", s.end_on_unequip, {"rod_and_lure", "rod", "off"});
        flag("fishing_bar", s.fishing_bar);
        word("fishing_bar_at", s.fishing_bar_at, {"hook", "every_bar"});
        flag("no_bite_callout", s.no_bite_callout);
        word("tick_source", s.tick_source, {"server", "client_requests"});
        word("problem_weights", s.problem_weights, {"observed", "uniform"});
        number("repeat_weight_factor", s.repeat_weight_factor);
        word("root_motion", s.root_motion, {"velocity_table", "in_place"});
        number("movement_hz", s.movement_hz);
        flag("send_idle_movement", s.send_idle_movement);
        flag("execute", s.execute);
        number("execute_threshold", s.execute_threshold);
        whole("execute_after_turns", s.execute_after_turns);
        word("execute_flight", s.execute_flight, {"teleport"});
        whole("escape_strain_limit", s.escape_strain_limit);
        flag("fight_timer", s.fight_timer);
        flag("debug_timer_despawn", s.debug_timer_despawn);
        number("max_line_cm", s.max_line_cm);
        number("max_dive_depth_cm", s.max_dive_depth_cm);
        number("breach_return_distance_cm", s.breach_return_distance_cm);
        whole("max_runs_without_reel", s.max_runs_without_reel);
        flag("encounter_ending_callout", s.encounter_ending_callout);
        flag("passive_strain_confirmation", s.passive_strain_confirmation);
        flag("keep_lure", s.keep_lure);
        flag("lure_kept_callout", s.lure_kept_callout);
        number("rod_durability_loss", s.rod_durability_loss);
        word("crate_roll", s.crate_roll, {"correlated", "independent"});
        number("crate_weight_noise", s.crate_weight_noise);
        number("corpse_lifetime_s", s.corpse_lifetime_s);
        number("corpse_close_after_take_ms", s.corpse_close_after_take_ms);
        number("corpse_bring_in_cm", s.corpse_bring_in_cm);
        flag("clear_npc_attackers_on_escape", s.clear_npc_attackers_on_escape);
        if (const auto it = d.find("info_ranges"); it != d.end()) {
            if (!it->is_object()) {
                warn("info_ranges", "an object of [min, max] by size");
            } else {
                for (const auto& [size, range] : it->items()) {
                    if (!range.is_array() || range.size() != 2 || !range[0].is_number() || !range[1].is_number() ||
                        range[1].get<double>() < range[0].get<double>()) {
                        warn("info_ranges." + size, "[min, max]");
                        continue;
                    }
                    s.info_ranges[size] = {range[0].get<double>(), range[1].get<double>()};
                }
            }
        }
        flag("gm_commands", s.gm_commands);
        flag("fish_lawless_buff", s.fish_lawless_buff);
        flag("fish_to_watchers", s.fish_to_watchers);
        flag("player_in_combat", s.player_in_combat);
        flag("crate_custom_data", s.crate_custom_data);
        number("sale_reach_cm", s.sale_reach_cm);
        if (const auto it = d.find("extra_population_areas"); it != d.end()) {
            detail::parse_extra_population_areas(*it, s.extra_population_areas, warnings);
        }
        // Bounds the rest of the code counts on.
        if (!(s.movement_hz > 0 && s.movement_hz <= 60)) s.movement_hz = 15;
        if (!(s.hook_roll_interval_s > 0)) s.hook_roll_interval_s = 3.0;
        if (s.escape_strain_limit < 1) s.escape_strain_limit = 30;
        if (s.execute_after_turns < 0) s.execute_after_turns = 2;
        if (!(s.ground_radius_cm > 0)) s.ground_radius_cm = 5000;
        if (!(s.ground_radius_salt_cm > 0)) s.ground_radius_salt_cm = 5000;
        if (!(s.ground_radius_fresh_cm > 0)) s.ground_radius_fresh_cm = 4000;
        if (!(s.ground_tracking_interval_s > 0)) s.ground_tracking_interval_s = 1.0;
        if (!(s.ground_actor_range_cm >= std::max(s.ground_radius_salt_cm, s.ground_radius_fresh_cm)))
            s.ground_actor_range_cm = 25000;
        if (s.max_fish_hooked < 0) s.max_fish_hooked = 200;
        if (!(s.cast_cancel_move_grace_s >= 0)) s.cast_cancel_move_grace_s = 0.5;
        if (!(s.max_dive_depth_cm >= 0)) s.max_dive_depth_cm = 1250;
        if (!(s.breach_return_distance_cm >= 0)) s.breach_return_distance_cm = 6800;
        if (s.max_runs_without_reel < 0) s.max_runs_without_reel = 0;
        return s;
    }
    static SportFishingSettings load(const std::filesystem::path& path, std::vector<std::string>* warnings = nullptr,
                                     bool* missing = nullptr) {
        std::ifstream input(path);
        if (missing) *missing = !input;
        if (!input) return {};
        return from_json(nlohmann::json::parse(input), warnings);
    }
    std::array<double, 2> info_range(const std::string& size, const std::array<double, 2>& fallback) const {
        const auto it = info_ranges.find(size);
        if (it == info_ranges.end() || it->second.size() != 2) return fallback;
        return {it->second[0], it->second[1]};
    }
};

}  // namespace aoc::world::fishing
