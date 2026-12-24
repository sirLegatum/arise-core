#undef NDEBUG
// Standalone zero-data unit tests for configurable extra sport fishing population areas
// (config/sport-fishing.json extra_population_areas, rectangular bounds, open-ocean and depth filtering).
#include "world/fishing/sport_spawns.h"

#include <cassert>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <limits>
#include <optional>
#include <random>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace {

using namespace aoc::world;
using namespace aoc::world::fishing;

nlohmann::json make_axis_aligned_box(const char* kind, double min_x, double max_x, double min_y, double max_y,
                                     double min_z, double max_z, const char* owner = nullptr) {
    nlohmann::json box{
        {"kind", kind},
        {"center", {(min_x + max_x) * 0.5, (min_y + max_y) * 0.5, (min_z + max_z) * 0.5}},
        {"axes", {{1.0, 0.0, 0.0}, {0.0, 1.0, 0.0}, {0.0, 0.0, 1.0}}},
        {"extent", {(max_x - min_x) * 0.5, (max_y - min_y) * 0.5, (max_z - min_z) * 0.5}},
    };
    if (owner) box["owner"] = owner;
    return box;
}

WaterVolumes make_synthetic_world_water() {
    nlohmann::json doc{
        {"format", "aoc-water/1"},
        {"sea_surface_z", 3800.0},
        {"volumes",
         {
             // West open ocean
             make_axis_aligned_box("sea", -2400000.0, -2100000.0, -300000.0, 300000.0, 0.0, 3800.0),
             // South open ocean
             make_axis_aligned_box("sea", -1000000.0, 1000000.0, 1600000.0, 2200000.0, 0.0, 3800.0),
             // Sea-level inland lake overlapping South Ocean (must be excluded when require_open_ocean is true)
             make_axis_aligned_box("sea", -900000.0, -500000.0, 1650000.0, 2150000.0, 0.0, 3800.0,
                                   "BP_WaterLake_South"),
             // Anti-water volume inside South Ocean (must be excluded)
             make_axis_aligned_box("anti", -450000.0, -150000.0, 1650000.0, 2150000.0, 3000.0, 4600.0),
             // Elevated inland freshwater lake (surface Z = 5200)
             make_axis_aligned_box("swim", 500000.0, 700000.0, -100000.0, 100000.0, 4000.0, 5200.0),
         }},
    };
    return WaterVolumes::parse(doc);
}

WaterGroundAt make_synthetic_ground() {
    return [](double x, double y) -> std::optional<double> {
        // Island in South Ocean: dry land above sea_surface_z (3800)
        if (x >= -100000.0 && x <= 200000.0 && y >= 1650000.0 && y <= 2150000.0) return 4200.0;
        // Shallow beach in South Ocean: depth 300 cm (< 500 cm min_depth_cm)
        if (x > 200000.0 && x <= 500000.0 && y >= 1650000.0 && y <= 2150000.0) return 3500.0;
        // Elevated freshwater lake floor
        if (x >= 500000.0 && x <= 700000.0 && y >= -100000.0 && y <= 100000.0) return 4500.0;
        // Deep open sea elsewhere: depth 2800 cm (>= 500 cm)
        return 1000.0;
    };
}

SportFishingCatalog make_synthetic_catalog(bool include_areas = true) {
    nlohmann::json counters = nlohmann::json::array();
    nlohmann::json problems = nlohmann::json::array();
    const char* problem_names[5] = {
        "FISHING_Fish_SwimLeft", "FISHING_Fish_SwimRight", "FISHING_Fish_Breach",
        "FISHING_Fish_Dive", "FISHING_Fish_Run"};
    const char* counter_names[5] = {
        "FISHING_PLAYER_Pull_Right", "FISHING_PLAYER_Pull_Left", "FISHING_PLAYER_Rapid_Reel",
        "FISHING_PLAYER_Slow_Reel", "FISHING_PLAYER_EaseLine"};
    for (uint64_t i = 0; i < 5; ++i) {
        counters.push_back({{"name", counter_names[i]}, {"id", 2001ULL + i}});
        problems.push_back({
            {"fish_ability", problem_names[i]},
            {"fish_ability_id", 3101ULL + i},
            {"montage", "/Game/Test/FishMove"},
            {"montage_guid", 4001ULL + i},
            {"effect", std::string("FISH_Problem_") + std::to_string(i)},
            {"effect_id", 5001ULL + i},
            {"counter", counter_names[i]},
            {"counter_id", 2001ULL + i},
            {"counter_montage", "/Game/Test/CounterMove"},
            {"counter_montage_guid", 6001ULL + i},
            {"solved_hit", "FISH_Hit_ProblemSolved"},
            {"solved_hit_id", 7001ULL},
            {"velocity", {0.0, 0.0, 0.0}},
            {"slow_velocity", nullptr},
            {"montage_seconds", 5.0},
            {"weight", 1.0},
            {"next", {{5.0, 1.0}}},
        });
    }

    auto make_crate = [](const char* name, uint64_t id) {
        return nlohmann::json{
            {"item", name},
            {"item_id", id},
            {"size_data", 8001ULL},
            {"weight_kg", {1.0, 5.0}},
            {"length_cm", {10.0, 50.0}},
        };
    };

    auto make_callout = [](const char* key) {
        return nlohmann::json{{"key", key}, {"category", 124}, {"type", 1}};
    };

    nlohmann::json doc{
        {"schema", "sport-fishing/1"},
        {"abilities",
         {
             {"cast", {{"name", "FISHING_PLAYER_Cast"}, {"id", 1001ULL}}},
             {"chum", {{"name", "FISHING_PLAYER_Chum"}, {"id", 1002ULL}}},
             {"counters", counters},
             {"release", {{"name", "FISHING_PLAYER_Release"}, {"id", 1003ULL}}},
             {"fish",
              {
                  {{"name", "FISHING_Fish_Execute"}, {"id", 3001ULL}},
                  {{"name", "FISHING_Fish_Escape"}, {"id", 3002ULL}},
              }},
             {"fish_records_to_load_ids", {3001ULL, 3002ULL}},
             {"player_records_to_load", {"FISHING_PLAYER_Cast"}},
             {"hooked_montage", {{"path", "/Game/Test/Hooked"}, {"montage_guid", 1ULL}}},
         }},
        {"problems", problems},
        {"hits", nlohmann::json::object()},
        {"damage", nlohmann::json::object()},
        {"effects", nlohmann::json::object()},
        {"stats", nlohmann::json::object()},
        {"leveling_type", {{"id", 1ULL}}},
        {"alignments", {{"SportFish", 1ULL}, {"SportFisher", 2ULL}, {"Instigator", 3ULL}}},
        {"sizes",
         {
             {"Small",
              {{"fish_size", 1},
               {"crate", "Small"},
               {"size_data", "Fry"},
               {"level", 10},
               {"info_range", {1.0, 10.0}},
               {"callout", "HookSmall"},
               {"stat_initializer", 9001ULL},
               {"max_health", 1000.0},
               {"health_regen_per_s", 0.0}}},
             {"Medium",
              {{"fish_size", 2},
               {"crate", "Medium"},
               {"size_data", "Med"},
               {"level", 15},
               {"info_range", {10.0, 20.0}},
               {"callout", "HookMed"},
               {"stat_initializer", 9002ULL},
               {"max_health", 2000.0},
               {"health_regen_per_s", 0.0}}},
             {"Large",
              {{"fish_size", 3},
               {"crate", "Large"},
               {"size_data", "Big"},
               {"level", 20},
               {"info_range", {20.0, 30.0}},
               {"callout", "HookBig"},
               {"stat_initializer", 9003ULL},
               {"max_health", 3000.0},
               {"health_regen_per_s", 0.0}}},
         }},
        {"species",
         {
             {{"name", "TestSaltFish"},
              {"water", "Salt"},
              {"spawn_slot", 1},
              {"class_path", "/Game/Test/SaltFish.SaltFish_C"},
              {"class_cdo", "Default__SaltFish_C"},
              {"package", "/Game/Test/SaltFish"},
              {"class_checksum", 1234ULL},
              {"crates",
               {
                   {"Small", make_crate("Crate_Salt_Small", 10001ULL)},
                   {"Medium", make_crate("Crate_Salt_Medium", 10002ULL)},
                   {"Large", make_crate("Crate_Salt_Large", 10003ULL)},
               }},
              {"value", {{"record", 11001ULL}, {"base", 100.0}, {"k", 10.0}, {"weight_mult", 1.0}}}},
             {{"name", "TestFreshFish"},
              {"water", "Fresh"},
              {"spawn_slot", 1},
              {"class_path", "/Game/Test/FreshFish.FreshFish_C"},
              {"class_cdo", "Default__FreshFish_C"},
              {"package", "/Game/Test/FreshFish"},
              {"class_checksum", 5678ULL},
              {"crates",
               {
                   {"Small", make_crate("Crate_Fresh_Small", 10004ULL)},
                   {"Medium", make_crate("Crate_Fresh_Medium", 10005ULL)},
                   {"Large", make_crate("Crate_Fresh_Large", 10006ULL)},
               }},
              {"value", {{"record", 11002ULL}, {"base", 80.0}, {"k", 8.0}, {"weight_mult", 1.0}}}},
         }},
        {"lures", nlohmann::json::array()},
        {"rods", nlohmann::json::array()},
        {"chum", nlohmann::json::array()},
        {"grounds",
         {
             {{"tracking_guid", nullptr},
              {"center", {-2250000.0, -50000.0, 3900.0}},
              {"water", "Salt"},
              {"set", "Deep_Sea_West"},
              {"source", "observed"}},
             {{"tracking_guid", nullptr},
              {"center", {-2200000.0, 50000.0, 3900.0}},
              {"water", "Salt"},
              {"set", "Deep_Sea_West"},
              {"source", "observed"}},
         }},
        {"areas",
         include_areas ? nlohmann::json{
                             {{"name", "Deep_Sea_West"},
                              {"water", "Salt"},
                              {"min_spawns", 4},
                              {"max_spawns", 4},
                              {"force_respawn", 1},
                              {"prevent_overlap", true},
                              {"partition_length_cm", 30000.0},
                              {"respawn_s", 300.0},
                              {"circles",
                               {
                                   {{"center", {-2250000.0, 0.0, 3900.0}},
                                    {"extent_cm", 120000.0},
                                    {"weight", 1},
                                    {"max_spawns", -1}},
                               }}},
                             {{"name", "Fresh_Lake_Test"},
                              {"water", "Fresh"},
                              {"min_spawns", 2},
                              {"max_spawns", 2},
                              {"force_respawn", 0},
                              {"prevent_overlap", true},
                              {"partition_length_cm", 10000.0},
                              {"respawn_s", 150.0},
                              {"circles",
                               {
                                   {{"center", {600000.0, 0.0, 5200.0}},
                                    {"extent_cm", 70000.0},
                                    {"weight", 1},
                                    {"max_spawns", -1}},
                               }}},
                         }
                       : nlohmann::json::array()},
        {"tracking", {{"variant", 3}, {"map_icon_visual", 1ULL}, {"map_icon_type", 2ULL}}},
        {"callouts",
         {
             {"table", "TestTable"},
             {"catch", make_callout("Catch")},
             {"critical", make_callout("Crit")},
             {"escaped", make_callout("Esc")},
             {"ending", make_callout("End")},
             {"error_despawn", make_callout("Err")},
             {"default", {{"category", 124}, {"type", 1}, {"point_size", 32}}},
             {"lure_lost", {{"namespace", "NS"}, {"key", "Lost"}}},
             {"lure_kept", {{"key", "Kept"}}},
             {"no_bite", {{"key", "NoBite"}}},
         }},
        {"xp", {{"hook", 75}, {"catch", 125}}},
        {"rules",
         {
             {"strain_limit", 30},
             {"passive_strain_stacks", 1},
             {"strain_removed_per_solved_tick", {{"Small", 3}, {"Medium", 2}, {"Large", 1}}},
             {"execute_threshold", 0.075},
             {"execute_after_turns", 2},
             {"rod_durability_loss", 10.0},
             {"keep_lure_per_level", 0.001},
             {"fish_spawn_z_offset_cm", -60.0},
             {"ground_radius_cm", 3000.0},
         }},
        {"timing",
         {
             {"cast_max_s", 120.0},
             {"cast_hit_s", 0.3271},
             {"hook_first_roll_s", 6.0},
             {"hook_roll_interval_s", 3.0},
             {"hooked_montage_after_s", 0.06},
             {"hook_callout_after_s", 0.53},
             {"cast_end_after_hook_s", 1.0},
             {"face_player_after_hook_s", 0.6},
             {"first_problem_after_hook_s", 2.53},
             {"counter_tick_s", 0.5},
             {"counter_ticks", 11},
             {"problem_effect_s", 5.0},
             {"regen_interval_s", 2.0},
             {"movement_update_s", 0.0667},
             {"resurface_velocity", {127.0, 252.0, 372.0}},
             {"chum_cast_s", 2.0},
             {"chum_duration_s", 3600.0},
             {"chum_end_s", 3.69},
             {"escape_callout_after_limit_s", 0.035},
             {"escape_close_after_s", 2.04},
             {"execute_end_s", 1.94},
             {"lure_callout_lifetime_s", 3.0},
             {"debug_timer_s", 30.0},
             {"fight_timer_s", {{"Small", 720.0}, {"Medium", 450.0}, {"Large", 360.0}}},
         }},
    };
    return SportFishingCatalog::from_json(doc);
}

void test_shipped_config_default() {
    const auto path = std::filesystem::path(AOC_REPO_ROOT) / "config/sport-fishing.json";
    std::vector<std::string> warnings;
    bool missing = true;
    const auto settings = SportFishingSettings::load(path, &warnings, &missing);
    assert(!missing);
    assert(warnings.empty());
    assert(settings.extra_population_areas.size() == 2);

    const auto& south = settings.extra_population_areas[0];
    assert(south.name == "Deep_Sea_Fishing_South_Ocean");
    assert(south.water == SportWater::Salt);
    assert(south.bounds.has_value() && south.bounds->has_dynamic_edges());
    assert(south.bounds->min_x_spec && south.bounds->min_x_spec->anchor == "node:Jundark South" &&
           south.bounds->min_x_spec->value == 0.0);
    assert(south.bounds->max_x_spec && south.bounds->max_x_spec->anchor == "node:Sandsquall Eastern" &&
           south.bounds->max_x_spec->value == 0.0);
    assert(south.bounds->min_y_spec && south.bounds->min_y_spec->anchor == "node:Jundark South" &&
           south.bounds->min_y_spec->value == -100000.0);
    assert(south.bounds->max_y_spec && south.bounds->max_y_spec->anchor == "sea_max_y" &&
           south.bounds->max_y_spec->value == 0.0);
    assert(south.min_spawns == 12 && south.max_spawns == 16 && south.force_respawn == 4);
    assert(south.min_depth_cm == 500.0);
    assert(south.min_shore_distance_cm == 60000.0);
    assert(south.min_edge_distance_cm == 60000.0);
    assert(south.require_open_ocean == true);

    const auto& east = settings.extra_population_areas[1];
    assert(east.name == "Deep_Sea_Fishing_East_Desert_Ocean");
    assert(east.water == SportWater::Salt);
    assert(east.bounds.has_value() && east.bounds->has_dynamic_edges());
    assert(east.bounds->min_x_spec && east.bounds->min_x_spec->anchor == "node:Sandsquall Eastern" &&
           east.bounds->min_x_spec->value == -150000.0);
    assert(east.bounds->max_x_spec && east.bounds->max_x_spec->anchor == "sea_max_x" &&
           east.bounds->max_x_spec->value == 0.0);
    assert(east.bounds->min_y_spec && east.bounds->min_y_spec->anchor == "node:Miraleth" &&
           east.bounds->min_y_spec->value == 0.0);
    assert(east.bounds->max_y_spec && east.bounds->max_y_spec->anchor == "sea_max_y" &&
           east.bounds->max_y_spec->value == 0.0);
    assert(east.min_spawns == 10 && east.max_spawns == 14 && east.force_respawn == 3);
    assert(east.min_depth_cm == 500.0);
    assert(east.min_shore_distance_cm == 50000.0);
    assert(east.min_edge_distance_cm == 50000.0);
    assert(east.require_open_ocean == true);
}

void test_settings_from_json_valid_and_malformed() {
    // 1) Valid bounds (Salt defaults), valid bounds (min_spawns-only + explicit z), valid circles (Salt & Fresh),
    //    and disabled entry (skipped silently).
    {
        nlohmann::json cfg{
            {"extra_population_areas",
             {
                 {{"name", "South_Ocean_Bounds"},
                  {"bounds",
                   {{"min_x", -1000000.0}, {"max_x", 1000000.0}, {"min_y", 1600000.0}, {"max_y", 2200000.0}}},
                  {"max_spawns", 10}},
                 {{"name", "South_Ocean_MinOnly"},
                  {"water", "Salt"},
                  {"bounds",
                   {{"min_x", 0.0}, {"max_x", 50000.0}, {"min_y", 0.0}, {"max_y", 50000.0}, {"z", 3950.0}}},
                  {"min_spawns", 3},
                  {"force_respawn", 2},
                  {"prevent_overlap", false},
                  {"partition_length_cm", 20000.0},
                  {"respawn_s", 240.0},
                  {"min_depth_cm", 750.0},
                  {"require_open_ocean", false}},
                 {{"name", "Custom_Salt_Circle"},
                  {"circles", {{{"center", {-2250000.0, 0.0, 3900.0}}, {"extent_cm", 45000.0}}}},
                  {"min_spawns", 2},
                  {"max_spawns", 5}},
                 {{"name", "Custom_Fresh_Circle"},
                  {"water", "Fresh"},
                  {"circles",
                   {{{"center", {600000.0, 0.0, 5200.0}},
                     {"extent_cm", 30000.0},
                     {"weight", 3},
                     {"max_spawns", 2}}}},
                  {"max_spawns", 4},
                  {"require_open_ocean", true}},
                 {{"name", "Disabled_Area"},
                  {"enabled", false}},
             }},
        };
        std::vector<std::string> warnings;
        const auto s = SportFishingSettings::from_json(cfg, &warnings);
        assert(warnings.empty());
        assert(s.extra_population_areas.size() == 4);

        const auto& a0 = s.extra_population_areas[0];
        assert(a0.name == "South_Ocean_Bounds");
        assert(a0.water == SportWater::Salt);
        assert(a0.has_geometry());
        assert(a0.bounds.has_value() && a0.circles.empty());
        assert(!a0.bounds->z.has_value());
        assert(a0.min_spawns == 10 && a0.max_spawns == 10);
        assert(a0.force_respawn == 0);
        assert(a0.prevent_overlap == true);
        assert(a0.partition_length_cm == 30000.0);
        assert(a0.respawn_s == 300.0);
        assert(a0.min_depth_cm == 500.0);
        assert(a0.require_open_ocean == true);

        const auto& a1 = s.extra_population_areas[1];
        assert(a1.name == "South_Ocean_MinOnly");
        assert(a1.bounds.has_value() && a1.bounds->z.has_value() && *a1.bounds->z == 3950.0);
        assert(a1.min_spawns == 3 && a1.max_spawns == 3);
        assert(a1.force_respawn == 2);
        assert(a1.prevent_overlap == false);
        assert(a1.partition_length_cm == 20000.0);
        assert(a1.respawn_s == 240.0);
        assert(a1.min_depth_cm == 750.0);
        assert(a1.require_open_ocean == false);

        const auto& a2 = s.extra_population_areas[2];
        assert(a2.name == "Custom_Salt_Circle");
        assert(a2.water == SportWater::Salt);
        assert(!a2.bounds.has_value() && a2.circles.size() == 1);
        assert(a2.circles[0].weight == 1 && a2.circles[0].max_spawns == -1);
        assert(a2.min_spawns == 2 && a2.max_spawns == 5);
        assert(a2.require_open_ocean == true && a2.min_depth_cm == 500.0);

        const auto& a3 = s.extra_population_areas[3];
        assert(a3.name == "Custom_Fresh_Circle");
        assert(a3.water == SportWater::Fresh);
        assert(a3.circles.size() == 1 && a3.circles[0].weight == 3 && a3.circles[0].max_spawns == 2);
        assert(a3.partition_length_cm == 10000.0);
        assert(a3.respawn_s == 150.0);
        assert(a3.min_depth_cm == 0.0);
        assert(a3.require_open_ocean == false);
    }

    // 2) Non-array extra_population_areas
    {
        std::vector<std::string> warnings;
        const auto s = SportFishingSettings::from_json(nlohmann::json{{"extra_population_areas", "bad"}}, &warnings);
        assert(s.extra_population_areas.empty());
        assert(warnings.size() == 1);
    }

    // 3) Malformed entries: every invalid case warns and skips without throwing
    {
        const nlohmann::json valid_bounds{{"min_x", 0.0}, {"max_x", 1000.0}, {"min_y", 0.0}, {"max_y", 1000.0}};
        const nlohmann::json valid_circles{{{"center", {0.0, 0.0, 3900.0}}, {"extent_cm", 500.0}}};
        nlohmann::json nan_bounds = valid_bounds;
        nan_bounds["min_x"] = std::numeric_limits<double>::quiet_NaN();
        nlohmann::json inf_bounds = valid_bounds;
        inf_bounds["z"] = std::numeric_limits<double>::infinity();

        nlohmann::json cfg{
            {"extra_population_areas",
             {
                 42,                                                                                       // not object
                 {{"name", "BadEnabled"}, {"enabled", "false"}, {"bounds", valid_bounds}, {"max_spawns", 1}},
                 {{"bounds", valid_bounds}, {"max_spawns", 1}},                                           // missing name
                 {{"name", ""}, {"bounds", valid_bounds}, {"max_spawns", 1}},                             // empty name
                 {{"name", "   \t "}, {"bounds", valid_bounds}, {"max_spawns", 1}},                       // whitespace-only name
                 {{"name", "gm"}, {"bounds", valid_bounds}, {"max_spawns", 1}},                           // reserved name
                 {{"name", "BadWater"}, {"water", "Brackish"}, {"bounds", valid_bounds}, {"max_spawns", 1}},
                 {{"name", "NoGeometry"}, {"max_spawns", 1}},                                             // neither
                 {{"name", "BothGeometry"}, {"bounds", valid_bounds}, {"circles", valid_circles}, {"max_spawns", 1}},
                 {{"name", "BoundsNotObj"}, {"bounds", 123}, {"max_spawns", 1}},
                 {{"name", "BoundsInvertedX"},
                  {"bounds", {{"min_x", 100.0}, {"max_x", 100.0}, {"min_y", 0.0}, {"max_y", 100.0}}},
                  {"max_spawns", 1}},
                 {{"name", "BoundsInvertedY"},
                  {"bounds", {{"min_x", 0.0}, {"max_x", 100.0}, {"min_y", 200.0}, {"max_y", 100.0}}},
                  {"max_spawns", 1}},
                 {{"name", "BoundsOverflowSpan"},
                  {"bounds", {{"min_x", -1e308}, {"max_x", 1e308}, {"min_y", 0.0}, {"max_y", 100.0}}},
                  {"max_spawns", 1}},
                 {{"name", "BoundsNaN"}, {"bounds", nan_bounds}, {"max_spawns", 1}},
                 {{"name", "BoundsInfZ"}, {"bounds", inf_bounds}, {"max_spawns", 1}},
                 {{"name", "EmptyCircles"}, {"circles", nlohmann::json::array()}, {"max_spawns", 1}},
                 {{"name", "BadCircleCenter"},
                  {"circles", {{{"center", {0.0, 0.0}}, {"extent_cm", 500.0}}}},
                  {"max_spawns", 1}},
                 {{"name", "BadCircleExtent"},
                  {"circles", {{{"center", {0.0, 0.0, 3900.0}}, {"extent_cm", 0.0}}}},
                  {"max_spawns", 1}},
                 {{"name", "BadCircleWeight"},
                  {"circles", {{{"center", {0.0, 0.0, 3900.0}}, {"extent_cm", 500.0}, {"weight", 0}}}},
                  {"max_spawns", 1}},
                 {{"name", "BadCircleMaxSpawns"},
                  {"circles", {{{"center", {0.0, 0.0, 3900.0}}, {"extent_cm", 500.0}, {"max_spawns", "bad"}}}},
                  {"max_spawns", 1}},
                 {{"name", "MissingCounts"}, {"bounds", valid_bounds}},
                 {{"name", "ZeroMaxSpawns"}, {"bounds", valid_bounds}, {"max_spawns", 0}},
                 {{"name", "FloatMaxSpawns"}, {"bounds", valid_bounds}, {"max_spawns", 2.5}},
                 // Valid keeper + duplicate name test
                 {{"name", "Keeper"}, {"bounds", valid_bounds}, {"max_spawns", 4}, {"min_spawns", 9}},
                 {{"name", "Keeper"}, {"bounds", valid_bounds}, {"max_spawns", 2}},
                 // Valid keeper with clamped negative min_spawns and bad optional fields (defaults kept + warnings)
                 {{"name", "ClampedKeeper"},
                  {"bounds", valid_bounds},
                  {"max_spawns", 5},
                  {"min_spawns", -3},
                  {"force_respawn", -1},
                  {"prevent_overlap", "yes"},
                  {"partition_length_cm", 1e-20},
                  {"respawn_s", 0.0},
                  {"min_depth_cm", -1.0},
                  {"require_open_ocean", "yes"}},
             }},
        };

        std::vector<std::string> warnings;
        const auto s = SportFishingSettings::from_json(cfg, &warnings);
        assert(s.extra_population_areas.size() == 2);
        assert(s.extra_population_areas[0].name == "Keeper");
        assert(s.extra_population_areas[0].min_spawns == 4 && s.extra_population_areas[0].max_spawns == 4);
        assert(s.extra_population_areas[1].name == "ClampedKeeper");
        assert(s.extra_population_areas[1].min_spawns == 0 && s.extra_population_areas[1].max_spawns == 5);
        assert(s.extra_population_areas[1].force_respawn == 0);
        assert(s.extra_population_areas[1].prevent_overlap == true);
        assert(s.extra_population_areas[1].partition_length_cm == 30000.0);
        assert(s.extra_population_areas[1].respawn_s == 300.0);
        assert(s.extra_population_areas[1].min_depth_cm == 500.0);
        assert(s.extra_population_areas[1].require_open_ocean == true);
        // 23 skipped entries + 1 duplicate + 1 clamp on Keeper + 7 warnings on ClampedKeeper = 32 warnings
        assert(warnings.size() == 32);
    }
}

void test_open_ocean_and_min_depth_filtering() {
    const auto water = make_synthetic_world_water();
    const auto ground = make_synthetic_ground();

    // Direct point validation checks across every exclusion category.
    double out_z = 0.0;
    // Deep open ocean in South Ocean
    assert(sport_water_point_valid(&water, SportWater::Salt, 750000.0, 1900000.0, 3900.0, out_z, &ground, 500.0, true,
                                   true));
    assert(std::abs(out_z - 3900.0) < 1e-6);
    // Island (floor 4200 > 3800)
    assert(!sport_water_point_valid(&water, SportWater::Salt, 50000.0, 1900000.0, 3900.0, out_z, &ground, 500.0, true,
                                    true));
    // Shallow beach (floor 3500, depth 300 < 500)
    assert(!sport_water_point_valid(&water, SportWater::Salt, 350000.0, 1900000.0, 3900.0, out_z, &ground, 500.0, true,
                                    true));
    // Same beach passes if min_depth_cm == 0
    assert(sport_water_point_valid(&water, SportWater::Salt, 350000.0, 1900000.0, 3900.0, out_z, &ground, 0.0, true,
                                   true));
    // Overlapping sea-level inland lake (owner BP_WaterLake_South)
    assert(!sport_water_point_valid(&water, SportWater::Salt, -700000.0, 1900000.0, 3900.0, out_z, &ground, 500.0, true,
                                    true));
    // Anti-water volume
    assert(!sport_water_point_valid(&water, SportWater::Salt, -300000.0, 1900000.0, 3900.0, out_z, &ground, 500.0, true,
                                    true));
    // Freshwater bounds without explicit z discovers elevated lake surface at Z = 5200
    assert(sport_water_point_valid(&water, SportWater::Fresh, 600000.0, 0.0, 0.0, out_z, &ground, 0.0, false, true));
    assert(std::abs(out_z - 5200.0) < 1e-6);
    // Missing ground (nullptr or nullopt) still accepts valid deep open ocean even with min_depth_cm > 0
    assert(sport_water_point_valid(&water, SportWater::Salt, 750000.0, 1900000.0, 3900.0, out_z, nullptr, 500.0, true,
                                   true));
    assert(std::abs(out_z - 3900.0) < 1e-6);
    const WaterGroundAt nullopt_ground = [](double, double) -> std::optional<double> { return std::nullopt; };
    assert(sport_water_point_valid(&water, SportWater::Salt, 750000.0, 1900000.0, 3900.0, out_z, &nullopt_ground, 500.0,
                                   true, true));
    assert(std::abs(out_z - 3900.0) < 1e-6);
    // Memoization check: ground callback is invoked at most once per candidate (x, y)
    int ground_calls = 0;
    const WaterGroundAt counting_ground = [&](double x, double y) -> std::optional<double> {
        ++ground_calls;
        return ground(x, y);
    };
    assert(sport_water_point_valid(&water, SportWater::Salt, 750000.0, 1900000.0, 3900.0, out_z, &counting_ground,
                                   500.0, true, true));
    assert(ground_calls == 1);

    // Spawn 16 grounds across South Ocean bounds containing inland lake, anti volume, island, beach, and deep sea.
    SportPopulationArea south;
    south.name = "Deep_Sea_South";
    south.water = SportWater::Salt;
    south.min_spawns = 16;
    south.max_spawns = 16;
    south.prevent_overlap = true;
    south.partition_length_cm = 30000.0;
    south.respawn_s = 300.0;
    south.min_depth_cm = 500.0;
    south.require_open_ocean = true;
    south.bounds = SportAreaBounds{-1000000.0, 1000000.0, 1600000.0, 2200000.0, std::nullopt};

    SportFishingSettings settings;
    const double sep = sport_min_separation_cm(south, settings);
    std::mt19937_64 rng(0x50A7F15BULL);
    uint64_t serial = 0;
    std::vector<SportGround> spawned;
    std::set<std::pair<int64_t, int64_t>> cells;

    for (int i = 0; i < 16; ++i) {
        auto g = sport_spawn_in_area(south, 0, spawned, 0.0, &water, sep, rng, serial, &ground);
        assert(g.has_value());
        assert(g->definition.set == "Deep_Sea_South");
        assert(g->definition.water == SportWater::Salt);
        assert(g->circle_index == SIZE_MAX);
        assert(g->has_cell);
        assert(sport_point_in_area(south, g->definition.center));
        const double x = g->definition.center[0];
        const double y = g->definition.center[1];
        const double z = g->definition.center[2];
        assert(x >= south.bounds->min_x && x <= south.bounds->max_x);
        assert(y >= south.bounds->min_y && y <= south.bounds->max_y);
        assert(std::abs(z - 3900.0) < 1e-6);
        // Must never land in inland lake, anti volume, island, or shallow beach
        const bool in_inland_lake = (x >= -900000.0 && x <= -500000.0 && y >= 1650000.0 && y <= 2150000.0);
        const bool in_anti = (x >= -450000.0 && x <= -150000.0 && y >= 1650000.0 && y <= 2150000.0);
        const bool on_island = (x >= -100000.0 && x <= 200000.0 && y >= 1650000.0 && y <= 2150000.0);
        const bool on_beach = (x > 200000.0 && x <= 500000.0 && y >= 1650000.0 && y <= 2150000.0);
        assert(!in_inland_lake);
        assert(!in_anti);
        assert(!on_island);
        assert(!on_beach);
        const auto floor = ground(x, y);
        assert(floor.has_value() && *floor <= 3300.0);
        assert(cells.insert({g->cell_x, g->cell_y}).second);
        for (const auto& prev : spawned) {
            assert(sport_distance_2d(prev.definition.center, g->definition.center) >= south.partition_length_cm - 1e-6);
        }
        spawned.push_back(std::move(*g));
    }
    assert(spawned.size() == 16);
}

void test_combined_catalog_and_extra_areas() {
    const auto catalog = make_synthetic_catalog();
    const auto water = make_synthetic_world_water();
    const auto ground = make_synthetic_ground();

    SportPopulationArea south;
    south.name = "Deep_Sea_South";
    south.water = SportWater::Salt;
    south.min_spawns = 5;
    south.max_spawns = 5;
    south.prevent_overlap = true;
    south.partition_length_cm = 30000.0;
    south.respawn_s = 300.0;
    south.min_depth_cm = 500.0;
    south.require_open_ocean = true;
    south.bounds = SportAreaBounds{550000.0, 950000.0, 1650000.0, 2150000.0, std::nullopt};

    // 1) Both West (catalog) and South (extra) + Fresh (catalog) hit independent quotas
    {
        SportFishingSettings settings;
        settings.inferred_grounds = true;
        settings.saltwater = true;
        settings.freshwater = true;
        settings.extra_population_areas = {south};

        std::mt19937_64 rng(42);
        uint64_t serial = 0;
        const auto built = sport_build_initial_grounds(catalog, settings, &water, rng, serial, &ground);
        size_t west_n = 0, south_n = 0, fresh_n = 0;
        for (const auto& g : built) {
            if (g.definition.set == "Deep_Sea_West") {
                assert(g.area_index == 0);
                ++west_n;
            } else if (g.definition.set == "Fresh_Lake_Test") {
                assert(g.area_index == 1);
                ++fresh_n;
            } else if (g.definition.set == "Deep_Sea_South") {
                assert(g.area_index == 2);
                ++south_n;
            }
        }
        assert(west_n == 4);
        assert(fresh_n == 2);
        assert(south_n == 5);
        assert(built.size() == 11);
    }

    // 2) saltwater = false disables BOTH catalog and extra saltwater areas while keeping freshwater
    {
        SportFishingSettings settings;
        settings.inferred_grounds = true;
        settings.saltwater = false;
        settings.freshwater = true;
        settings.extra_population_areas = {south};

        std::mt19937_64 rng(43);
        uint64_t serial = 0;
        const auto built = sport_build_initial_grounds(catalog, settings, &water, rng, serial, &ground);
        assert(built.size() == 2);
        for (const auto& g : built) {
            assert(g.definition.water == SportWater::Fresh);
            assert(g.definition.set == "Fresh_Lake_Test");
        }
    }

    // 3) inferred_grounds = false keeps observed catalog grounds AND spawns configured extra_population_areas
    {
        SportFishingSettings settings;
        settings.inferred_grounds = false;
        settings.saltwater = true;
        settings.freshwater = true;
        settings.extra_population_areas = {south};

        const auto eff = sport_effective_areas(catalog, settings);
        assert(eff.size() == 1 && eff[0].name == "Deep_Sea_South");

        std::mt19937_64 rng(44);
        uint64_t serial = 0;
        const auto built = sport_build_initial_grounds(catalog, settings, &water, rng, serial, &ground);
        size_t observed_n = 0, south_n = 0;
        for (const auto& g : built) {
            if (g.definition.observed) {
                assert(g.area_index == SIZE_MAX);
                assert(g.definition.set == "Deep_Sea_West");
                ++observed_n;
            } else {
                assert(g.area_index == 0);
                assert(g.definition.set == "Deep_Sea_South");
                ++south_n;
            }
        }
        assert(observed_n == 2);
        assert(south_n == 5);
        assert(built.size() == 7);
    }

    // 4) Empty catalog.areas() + inferred_grounds = true still loads catalog.grounds() AND spawns extra areas
    {
        const auto no_areas_catalog = make_synthetic_catalog(/*include_areas=*/false);
        assert(no_areas_catalog.areas().empty());
        SportFishingSettings settings;
        settings.inferred_grounds = true;
        settings.saltwater = true;
        settings.freshwater = true;
        settings.extra_population_areas = {south};

        std::mt19937_64 rng(45);
        uint64_t serial = 0;
        const auto built = sport_build_initial_grounds(no_areas_catalog, settings, &water, rng, serial, &ground);
        size_t catalog_ground_n = 0, south_n = 0;
        for (const auto& g : built) {
            if (g.area_index == SIZE_MAX) {
                assert(g.definition.set == "Deep_Sea_West");
                ++catalog_ground_n;
            } else {
                assert(g.area_index == 0);
                assert(g.definition.set == "Deep_Sea_South");
                ++south_n;
            }
        }
        assert(catalog_ground_n == 2);
        assert(south_n == 5);
        assert(built.size() == 7);
    }

    // 5) Colliding extra area name with catalog.areas() is skipped without corrupting catalog areas
    {
        SportPopulationArea colliding = south;
        colliding.name = "Deep_Sea_West";  // collides with catalog.areas()[0]
        colliding.max_spawns = 99;
        SportFishingSettings settings;
        settings.inferred_grounds = true;
        settings.extra_population_areas = {colliding, south};

        std::vector<std::string> skipped;
        const auto eff = sport_effective_areas(catalog, settings, &skipped);
        assert(skipped.size() == 1 && skipped[0].find("Deep_Sea_West") != std::string::npos);
        assert(eff.size() == 3);
        assert(eff[0].name == "Deep_Sea_West" && eff[0].max_spawns == 4 && !eff[0].bounds.has_value());
        assert(eff[1].name == "Fresh_Lake_Test");
        assert(eff[2].name == "Deep_Sea_South" && eff[2].bounds.has_value());
    }
}

void test_topmost_surface_and_stacked_volumes() {
    // Coastal Swim lake (top 4200) over underlying Sea tile (top 3800), plus stacked Swim box (top 5600)
    // and an Anti box blocking a higher Swim box (top 7000). Also test Salt without sea_surface_z.
    nlohmann::json doc{
        {"format", "aoc-water/1"},
        {"volumes",
         {
             // Sea tile at custom elevation 2400 (no sea_surface_z header field)
             make_axis_aligned_box("sea", 0.0, 200000.0, 0.0, 200000.0, 0.0, 2400.0),
             // Coastal Swim lake over Sea at [0..100000] x [0..100000], top = 4200
             make_axis_aligned_box("swim", 0.0, 100000.0, 0.0, 100000.0, 3500.0, 4200.0),
             // Higher stacked Swim lake over [50000..100000] x [0..100000], top = 5600
             make_axis_aligned_box("swim", 50000.0, 100000.0, 0.0, 100000.0, 4800.0, 5600.0),
             // Even higher Swim box over [75000..100000] x [0..100000], top = 7000, blocked by Anti
             make_axis_aligned_box("swim", 75000.0, 100000.0, 0.0, 100000.0, 6500.0, 7000.0),
             make_axis_aligned_box("anti", 75000.0, 100000.0, 0.0, 100000.0, 6800.0, 7200.0),
         }},
    };
    const auto water = WaterVolumes::parse(doc);
    assert(!water.sea_surface_z().has_value());

    const WaterGroundAt low_floor = [](double, double) -> std::optional<double> { return 1000.0; };
    double out_z = 0.0;

    // Coastal Swim over Sea (top 4200 > Sea 2400): succeeds with ground == nullptr AND with floor 1000 < 2400
    assert(sport_water_point_valid(&water, SportWater::Fresh, 25000.0, 50000.0, 0.0, out_z, nullptr, 0.0, false, true));
    assert(std::abs(out_z - 4200.0) < 1e-6);
    assert(sport_water_point_valid(&water, SportWater::Fresh, 25000.0, 50000.0, 0.0, out_z, &low_floor, 0.0, false,
                                   true));
    assert(std::abs(out_z - 4200.0) < 1e-6);

    // Stacked Swim boxes: picks highest valid surface (5600)
    assert(sport_water_point_valid(&water, SportWater::Fresh, 60000.0, 50000.0, 0.0, out_z, &low_floor, 0.0, false,
                                   true));
    assert(std::abs(out_z - 5600.0) < 1e-6);

    // Anti-blocked 7000 Swim falls back cleanly to next highest valid Swim surface (5600)
    assert(sport_water_point_valid(&water, SportWater::Fresh, 85000.0, 50000.0, 0.0, out_z, &low_floor, 0.0, false,
                                   true));
    assert(std::abs(out_z - 5600.0) < 1e-6);

    // Salt without sea_surface_z discovers sea top 2400 via topmost_surface_at and places at 2400 + 100 = 2500
    assert(sport_water_point_valid(&water, SportWater::Salt, 150000.0, 50000.0, 3900.0, out_z, &low_floor, 500.0, true,
                                   true));
    assert(std::abs(out_z - (2400.0 + kSaltGroundZOffsetCm)) < 1e-6);
    assert(sport_water_point_valid(&water, SportWater::Salt, 150000.0, 50000.0, 3900.0, out_z, &low_floor, 500.0, false,
                                   true));
    assert(std::abs(out_z - (2400.0 + kSaltGroundZOffsetCm)) < 1e-6);
}

void test_narrow_bounds_and_numeric_guards() {
    // 1) Narrow bounds (1000 x 1000) with default partition_length_cm = 30000: grid disables cleanly and spawns succeed
    nlohmann::json doc{
        {"format", "aoc-water/1"},
        {"sea_surface_z", 3800.0},
        {"volumes", {make_axis_aligned_box("sea", -10000.0, 10000.0, -10000.0, 10000.0, 0.0, 3800.0)}},
    };
    const auto water = WaterVolumes::parse(doc);

    SportPopulationArea narrow;
    narrow.name = "Tiny_Cove";
    narrow.water = SportWater::Salt;
    narrow.min_spawns = 2;
    narrow.max_spawns = 2;
    narrow.prevent_overlap = true;
    narrow.partition_length_cm = 30000.0;
    narrow.require_open_ocean = true;
    narrow.bounds = SportAreaBounds{0.0, 1000.0, 0.0, 1000.0, std::nullopt};
    assert(!sport_bounds_use_grid(narrow));

    SportFishingSettings settings;
    const double sep = sport_min_separation_cm(narrow, settings);
    std::mt19937_64 rng(777);
    uint64_t serial = 0;
    std::vector<SportGround> built;
    for (int i = 0; i < 2; ++i) {
        auto g = sport_spawn_in_area(narrow, 0, built, 0.0, &water, sep, rng, serial);
        assert(g.has_value());
        assert(!g->has_cell);
        assert(sport_point_in_area(narrow, g->definition.center));
        assert(std::abs(g->definition.center[2] - 3900.0) < 1e-6);
        built.push_back(std::move(*g));
    }

    // 2) Overflowing bounds (-1e308 .. 1e308) rejected safely without UB
    SportPopulationArea overflow = narrow;
    overflow.bounds = SportAreaBounds{-1e308, 1e308, 0.0, 1000.0, std::nullopt};
    assert(!sport_bounds_use_grid(overflow));
    assert(!sport_spawn_in_area(overflow, 0, {}, 0.0, &water, sep, rng, serial).has_value());

    // 3) Tiny partition_length_cm (1e-20) disables grid snapping and guards sport_partition_cell
    SportPopulationArea tiny_pl = narrow;
    tiny_pl.bounds = SportAreaBounds{0.0, 100000.0, 0.0, 100000.0, std::nullopt};
    tiny_pl.partition_length_cm = 1e-20;
    assert(!sport_bounds_use_grid(tiny_pl));
    const auto cell = sport_partition_cell(50000.0, 50000.0, {0.0, 0.0}, 1e-20);
    assert(cell.first == 0 && cell.second == 0);
}

void test_narrow_strip_fallback_sweep() {
    // >95% dry land inside a 1.5 km x 1.5 km sea box; only a narrow deep-ocean pocket is valid.
    nlohmann::json doc{
        {"format", "aoc-water/1"},
        {"sea_surface_z", 3800.0},
        {"volumes", {make_axis_aligned_box("sea", 0.0, 1500000.0, 0.0, 1500000.0, 0.0, 3800.0)}},
    };
    const auto water = WaterVolumes::parse(doc);
    // Deep pocket: [1200000, 1380000] x [1200000, 1380000] (~1.44% of bounds area)
    const WaterGroundAt ground = [](double x, double y) -> std::optional<double> {
        if (x >= 1200000.0 && x <= 1380000.0 && y >= 1200000.0 && y <= 1380000.0) return 1000.0;
        return 4500.0;  // dry land
    };

    for (const bool prevent_overlap : {true, false}) {
        SportPopulationArea strip;
        strip.name = "Narrow_Pocket";
        strip.water = SportWater::Salt;
        strip.min_spawns = 4;
        strip.max_spawns = 4;
        strip.prevent_overlap = prevent_overlap;
        strip.partition_length_cm = 30000.0;
        strip.min_depth_cm = 500.0;
        strip.require_open_ocean = true;
        strip.bounds = SportAreaBounds{0.0, 1500000.0, 0.0, 1500000.0, std::nullopt};

        SportFishingSettings settings;
        const double sep = sport_min_separation_cm(strip, settings);
        std::mt19937_64 rng(prevent_overlap ? 1001ULL : 1002ULL);
        uint64_t serial = 0;
        std::vector<SportGround> built;
        for (int i = 0; i < 4; ++i) {
            auto g = sport_spawn_in_area(strip, 0, built, 0.0, &water, sep, rng, serial, &ground);
            assert(g.has_value());
            assert(g->definition.center[0] >= 1200000.0 && g->definition.center[0] <= 1380000.0);
            assert(g->definition.center[1] >= 1200000.0 && g->definition.center[1] <= 1380000.0);
            assert(std::abs(g->definition.center[2] - 3900.0) < 1e-6);
            for (const auto& prev : built) {
                assert(sport_distance_2d(prev.definition.center, g->definition.center) >= sep - 1e-6);
            }
            built.push_back(std::move(*g));
        }
        assert(built.size() == 4);
    }
}

void test_relocation_and_point_in_area() {
    const auto water = make_synthetic_world_water();
    const auto ground = make_synthetic_ground();

    SportPopulationArea south;
    south.name = "Deep_Sea_South";
    south.water = SportWater::Salt;
    south.min_spawns = 6;
    south.max_spawns = 6;
    south.prevent_overlap = true;
    south.partition_length_cm = 30000.0;
    south.respawn_s = 300.0;
    south.min_depth_cm = 500.0;
    south.require_open_ocean = true;
    south.bounds = SportAreaBounds{550000.0, 950000.0, 1650000.0, 2150000.0, std::nullopt};

    SportFishingSettings settings;
    const double sep = sport_min_separation_cm(south, settings);
    std::mt19937_64 rng(999);
    uint64_t serial = 0;
    std::vector<SportGround> grounds;
    for (int i = 0; i < 6; ++i) {
        auto g = sport_spawn_in_area(south, 0, grounds, 0.0, &water, sep, rng, serial, &ground);
        assert(g.has_value());
        grounds.push_back(std::move(*g));
    }

    // Expire ground[0] and relocate at now = 500.0
    grounds[0].retired_at = 100.0;
    const auto old_guid = grounds[0].tracking_guid;
    auto replacement = sport_spawn_in_area(south, 0, grounds, 500.0, &water, sep, rng, serial, &ground);
    assert(replacement.has_value());
    assert(replacement->tracking_guid != old_guid);
    assert(sport_point_in_area(south, replacement->definition.center));
    assert(std::abs(replacement->definition.center[2] - 3900.0) < 1e-6);
    for (size_t i = 1; i < grounds.size(); ++i) {
        assert(!(replacement->cell_x == grounds[i].cell_x && replacement->cell_y == grounds[i].cell_y));
        assert(sport_distance_2d(replacement->definition.center, grounds[i].definition.center) >=
               south.partition_length_cm - 1e-6);
    }

    // Shrunk bounds rejects a ground outside the new rectangle and keeps one inside
    SportPopulationArea shrunk = south;
    shrunk.bounds = SportAreaBounds{600000.0, 700000.0, 1700000.0, 1800000.0, std::nullopt};
    assert(sport_point_in_area(shrunk, {650000.0, 1750000.0, 3900.0}));
    assert(!sport_point_in_area(shrunk, {900000.0, 2100000.0, 3900.0}));

    // Circle area point-in-area check
    SportPopulationArea circled;
    circled.name = "Circle_Check";
    circled.prevent_overlap = true;
    circled.partition_length_cm = 10000.0;
    circled.circles.push_back(SportAreaCircle{{100000.0, 100000.0, 3900.0}, 20000.0, 1, -1});
    assert(sport_point_in_area(circled, {125000.0, 100000.0, 3900.0}));  // within 20000 + 7500 pad
    assert(!sport_point_in_area(circled, {130000.0, 100000.0, 3900.0})); // outside 27500
}

void test_open_ocean_bounds_and_dynamic_anchors() {
    // 1) WaterVolumes::open_ocean_bounds(): empty, inland-only, and multi-box union
    {
        WaterVolumes empty_w;
        assert(!empty_w.open_ocean_bounds().has_value());

        const auto inland_only = WaterVolumes::parse(nlohmann::json{
            {"format", "aoc-water/1"},
            {"sea_surface_z", 3800.0},
            {"volumes",
             {
                 make_axis_aligned_box("sea", 0.0, 10000.0, 0.0, 10000.0, 0.0, 3800.0, "BP_WaterLake_Inland"),
                 make_axis_aligned_box("swim", 0.0, 50000.0, 0.0, 50000.0, 0.0, 4200.0),
             }},
        });
        assert(!inland_only.open_ocean_bounds().has_value());

        const auto union_sea = WaterVolumes::parse(nlohmann::json{
            {"format", "aoc-water/1"},
            {"sea_surface_z", 3800.0},
            {"volumes",
             {
                 make_axis_aligned_box("sea", -500000.0, -100000.0, 0.0, 400000.0, 0.0, 3800.0),
                 make_axis_aligned_box("sea", 200000.0, 900000.0, -300000.0, 800000.0, 0.0, 3800.0),
                 // Inland sea lake extending farther out must NOT expand open_ocean_bounds()
                 make_axis_aligned_box("sea", -2000000.0, 2000000.0, -2000000.0, 2000000.0, 0.0, 3800.0,
                                       "BP_WaterLake_Huge"),
             }},
        });
        const auto bounds = union_sea.open_ocean_bounds();
        assert(bounds.has_value());
        assert(std::abs(bounds->min_x - (-500000.0)) < 1e-6);
        assert(std::abs(bounds->max_x - 900000.0) < 1e-6);
        assert(std::abs(bounds->min_y - (-300000.0)) < 1e-6);
        assert(std::abs(bounds->max_y - 800000.0) < 1e-6);
    }

    // 2) Malformed anchor strings/objects & clearance warnings in from_json
    {
        nlohmann::json nan_off = {{"anchor", "sea_max_y"}, {"offset_cm", std::numeric_limits<double>::quiet_NaN()}};
        nlohmann::json cfg{
            {"extra_population_areas",
             {
                 // Wrong axis anchor (sea_max_y on min_x)
                 {{"name", "BadAxis"},
                  {"bounds", {{"min_x", "sea_max_y"}, {"max_x", "sea_max_x"}, {"min_y", 0.0}, {"max_y", 100.0}}},
                  {"max_spawns", 2}},
                 // Blank node name
                 {{"name", "BlankNode"},
                  {"bounds", {{"min_x", "node:   "}, {"max_x", "sea_max_x"}, {"min_y", 0.0}, {"max_y", 100.0}}},
                  {"max_spawns", 2}},
                 // Unknown anchor string
                 {{"name", "UnknownAnchor"},
                  {"bounds", {{"min_x", "coast_east"}, {"max_x", "sea_max_x"}, {"min_y", 0.0}, {"max_y", 100.0}}},
                  {"max_spawns", 2}},
                 // Missing anchor field in object
                 {{"name", "MissingAnchorKey"},
                  {"bounds",
                   {{"min_x", {{"offset_cm", 100.0}}}, {"max_x", "sea_max_x"}, {"min_y", 0.0}, {"max_y", 100.0}}},
                  {"max_spawns", 2}},
                 // Non-finite offset_cm in object
                 {{"name", "NaNOffset"},
                  {"bounds", {{"min_x", 0.0}, {"max_x", 100.0}, {"min_y", 0.0}, {"max_y", nan_off}}},
                  {"max_spawns", 2}},
                 // Invalid clearance fields on Salt (warnings, defaults 0 kept)
                 {{"name", "BadClearanceSalt"},
                  {"bounds", {{"min_x", 0.0}, {"max_x", 1000.0}, {"min_y", 0.0}, {"max_y", 1000.0}}},
                  {"max_spawns", 2},
                  {"min_shore_distance_cm", -100.0},
                  {"min_edge_distance_cm", "far"}},
                 // Partially-static inverted axis (min_x >= max_x while Y is dynamic)
                 {{"name", "PartiallyStaticInverted"},
                  {"bounds", {{"min_x", 500.0}, {"max_x", 100.0}, {"min_y", 0.0}, {"max_y", "sea_max_y"}}},
                  {"max_spawns", 2}},
                 // Positive clearance fields on Salt with require_open_ocean: false (warnings, forced 0)
                 {{"name", "ClearanceWithoutOpenOcean"},
                  {"water", "Salt"},
                  {"require_open_ocean", false},
                  {"bounds", {{"min_x", 0.0}, {"max_x", 1000.0}, {"min_y", 0.0}, {"max_y", 1000.0}}},
                  {"max_spawns", 2},
                  {"min_shore_distance_cm", 5000.0},
                  {"min_edge_distance_cm", 5000.0}},
                 // Positive clearance fields on Fresh (warnings, forced 0)
                 {{"name", "ClearanceOnFresh"},
                  {"water", "Fresh"},
                  {"bounds", {{"min_x", 0.0}, {"max_x", 1000.0}, {"min_y", 0.0}, {"max_y", 1000.0}}},
                  {"max_spawns", 2},
                  {"min_shore_distance_cm", 5000.0},
                  {"min_edge_distance_cm", 5000.0}},
             }},
        };
        std::vector<std::string> warnings;
        const auto s = SportFishingSettings::from_json(cfg, &warnings);
        assert(s.extra_population_areas.size() == 3);
        assert(s.extra_population_areas[0].name == "BadClearanceSalt");
        assert(s.extra_population_areas[0].min_shore_distance_cm == 0.0);
        assert(s.extra_population_areas[0].min_edge_distance_cm == 0.0);
        assert(s.extra_population_areas[1].name == "ClearanceWithoutOpenOcean");
        assert(!s.extra_population_areas[1].require_open_ocean);
        assert(s.extra_population_areas[1].min_shore_distance_cm == 0.0);
        assert(s.extra_population_areas[1].min_edge_distance_cm == 0.0);
        assert(s.extra_population_areas[2].name == "ClearanceOnFresh");
        assert(s.extra_population_areas[2].min_shore_distance_cm == 0.0);
        assert(s.extra_population_areas[2].min_edge_distance_cm == 0.0);
        // 6 skipped malformed bounds + 2 warnings on BadClearanceSalt + 2 on ClearanceWithoutOpenOcean + 2 on ClearanceOnFresh = 12
        assert(warnings.size() == 12);
    }

    // 3) Dynamic anchor resolution failures are skipped cleanly and unresolved bounds fail closed
    {
        const auto catalog = make_synthetic_catalog(/*include_areas=*/false);
        const auto water = make_synthetic_world_water();
        const SportNodeLookup nodes = [](std::string_view name) -> std::optional<std::array<double, 2>> {
            if (name == "NorthNode") return std::array<double, 2>{100000.0, 2000000.0};
            if (name == "SouthNode") return std::array<double, 2>{-100000.0, 1700000.0};
            return std::nullopt;
        };

        nlohmann::json cfg{
            {"extra_population_areas",
             {
                 {{"name", "MissingNodeArea"},
                  {"bounds",
                   {{"min_x", "node:DoesNotExist"}, {"max_x", "sea_max_x"}, {"min_y", "sea_min_y"}, {"max_y", "sea_max_y"}}},
                  {"max_spawns", 2}},
                 {{"name", "InvertedResolvedArea"},
                  {"bounds",
                   {{"min_x", "node:NorthNode"}, {"max_x", "node:SouthNode"}, {"min_y", 0.0}, {"max_y", 1000.0}}},
                  {"max_spawns", 2}},
                 {{"name", "SeaAnchorArea"},
                  {"bounds",
                   {{"min_x", "sea_min_x"}, {"max_x", "sea_max_x"}, {"min_y", "sea_min_y"}, {"max_y", "sea_max_y"}}},
                  {"max_spawns", 2}},
             }},
        };
        std::vector<std::string> warnings;
        const auto settings = SportFishingSettings::from_json(cfg, &warnings);
        assert(warnings.empty());
        assert(settings.extra_population_areas.size() == 3);

        // Unresolved dynamic area fails closed in helpers
        assert(!sport_bounds_use_grid(settings.extra_population_areas[0]));
        assert(!sport_point_in_area(settings.extra_population_areas[0], {0.0, 0.0, 3900.0}));
        std::mt19937_64 rng(123);
        uint64_t serial = 0;
        assert(!sport_spawn_in_area(settings.extra_population_areas[0], 0, {}, 0.0, &water, 0.0, rng, serial).has_value());

        // Without WaterVolumes or node lookup: all 3 dynamic areas fail resolution cleanly with messages
        std::vector<std::string> skipped_no_ctx;
        const auto eff_no_ctx = sport_effective_areas(catalog, settings, &skipped_no_ctx, nullptr, nullptr);
        assert(eff_no_ctx.empty());
        assert(skipped_no_ctx.size() == 3);

        // With WaterVolumes and node lookup: missing node + inverted bounds skip, SeaAnchorArea resolves
        std::vector<std::string> skipped_with_ctx;
        const auto eff_with_ctx = sport_effective_areas(catalog, settings, &skipped_with_ctx, &water, &nodes);
        assert(skipped_with_ctx.size() == 2);
        assert(eff_with_ctx.size() == 1);
        assert(eff_with_ctx[0].name == "SeaAnchorArea");
        assert(eff_with_ctx[0].bounds.has_value() && !eff_with_ctx[0].bounds->has_dynamic_edges());
    }
}

void test_clearance_rings_shore_and_edge() {
    // Sea box [0, 600000] x [0, 600000] extending under coastal land on X < 150000 (simulating retail sea boxes
    // overlapping coastal land) and ending at outer ocean border X = 600000 / Y = 600000.
    const auto water = WaterVolumes::parse(nlohmann::json{
        {"format", "aoc-water/1"},
        {"sea_surface_z", 3800.0},
        {"volumes", {make_axis_aligned_box("sea", 0.0, 600000.0, 0.0, 600000.0, 0.0, 3800.0)}},
    });
    // Terrain:
    // - Dry coast on X <= 150000
    // - Shallow shelf on 150000 < X <= 180000 (floor 3500 -> depth 300 < 500)
    // - Small mid-ocean island centered at (380000, 300000), radius 12000 (hits inner ring 0.5 * 60000 = 30000
    //   when testing candidate at (350000, 300000), while the outer ring at 60000 jumps past it!)
    const WaterGroundAt ground = [](double x, double y) -> std::optional<double> {
        if (x <= 150000.0) return 4500.0;
        if (x <= 180000.0) return 3500.0;
        if (std::hypot(x - 380000.0, y - 300000.0) <= 12000.0) return 4200.0;
        return 1000.0;
    };

    double out_z = 0.0;
    // 1) Small mid-ocean island at +30000 cm (+X) from (350000, 300000): caught by inner ring (0.5 * 60000 = 30000)
    assert(sport_water_point_valid(&water, SportWater::Salt, 350000.0, 300000.0, 3900.0, out_z, &ground, 500.0, true,
                                   true, 0.0, 0.0));
    assert(!sport_water_point_valid(&water, SportWater::Salt, 350000.0, 300000.0, 3900.0, out_z, &ground, 500.0, true,
                                    true, 60000.0, 0.0));

    // 2) Shallow shelf at X = 180000: candidate at (230000, 300000) is 50000 cm from shelf -> rejected by 60000 shore ring
    assert(!sport_water_point_valid(&water, SportWater::Salt, 230000.0, 300000.0, 3900.0, out_z, &ground, 500.0, true,
                                    true, 60000.0, 0.0));
    // Candidate at (260000, 300000) is 80000 cm from shelf and 120000 cm from island -> accepted!
    assert(sport_water_point_valid(&water, SportWater::Salt, 260000.0, 300000.0, 3900.0, out_z, &ground, 500.0, true,
                                   true, 60000.0, 0.0));

    // 3) min_edge_distance_cm: rejects candidate within 60000 of outer sea border X = 600000
    assert(!sport_water_point_valid(&water, SportWater::Salt, 560000.0, 300000.0, 3900.0, out_z, &ground, 500.0, true,
                                    true, 0.0, 60000.0));
    // Does NOT reject candidate near dry coast (200000, 300000) when only min_edge_distance_cm = 60000 is set,
    // because the sea volume extends under the coast all the way to X = 0!
    assert(sport_water_point_valid(&water, SportWater::Salt, 200000.0, 300000.0, 3900.0, out_z, &ground, 500.0, true,
                                   true, 0.0, 60000.0));
    // Both clearances pass comfortably in open deep interior (260000, 300000)
    assert(sport_water_point_valid(&water, SportWater::Salt, 260000.0, 300000.0, 3900.0, out_z, &ground, 500.0, true,
                                   true, 60000.0, 60000.0));
}

void test_shipped_verra_south_and_east_desert_bands_end_to_end() {
    // Load the REAL shipped config/sport-fishing.json and run it against a realistic synthetic Verra world.
    const auto cfg_path = std::filesystem::path(AOC_REPO_ROOT) / "config/sport-fishing.json";
    std::vector<std::string> warnings;
    bool missing = true;
    const auto settings = SportFishingSettings::load(cfg_path, &warnings, &missing);
    assert(!missing && warnings.empty());

    const auto catalog = make_synthetic_catalog(/*include_areas=*/true);

    // Synthetic Verra open-ocean water boxes (UE coordinates: +X = East, +Y = South):
    //   West Ocean:  [-2400000, -1800000] x [-400000, 1200000]
    //   South Ocean: [-1800000,  2200000] x [ 800000, 2200000]  (sea_max_y = 2200000)
    //   East Ocean:  [ 1000000,  2200000] x [-400000, 2200000]  (sea_max_x = 2200000)
    //   Fresh Lake:  [  500000,   700000] x [-100000,  100000]
    const auto water = WaterVolumes::parse(nlohmann::json{
        {"format", "aoc-water/1"},
        {"sea_surface_z", 3800.0},
        {"volumes",
         {
             make_axis_aligned_box("sea", -2400000.0, -1800000.0, -400000.0, 1200000.0, 0.0, 3800.0),
             make_axis_aligned_box("sea", -1800000.0, 2200000.0, 800000.0, 2200000.0, 0.0, 3800.0),
             make_axis_aligned_box("sea", 1000000.0, 2200000.0, -400000.0, 2200000.0, 0.0, 3800.0),
             make_axis_aligned_box("swim", 500000.0, 700000.0, -100000.0, 100000.0, 4000.0, 5200.0),
         }},
    });

    const SportNodeLookup nodes = [](std::string_view name) -> std::optional<std::array<double, 2>> {
        if (name == "Miraleth") return std::array<double, 2>{1000000.0, 0.0};
        if (name == "Jundark South") return std::array<double, 2>{-500000.0, 1100000.0};
        if (name == "Sandsquall Eastern") return std::array<double, 2>{1250000.0, 1000000.0};
        return std::nullopt;
    };

    // Continent + Sandsquall Desert landmass on [-1800000, 1400000] x [-400000, 1300000] (except the fresh lake),
    // 500m shallow coastal shelf outside it (to X=1450000, Y=1350000), plus two mid-ocean islands.
    const WaterGroundAt ground = [](double x, double y) -> std::optional<double> {
        if (x >= 500000.0 && x <= 700000.0 && y >= -100000.0 && y <= 100000.0) return 4500.0;  // fresh lake floor
        if (x >= -1800000.0 && x <= 1400000.0 && y >= -400000.0 && y <= 1300000.0) return 5000.0;  // continent + desert
        if (x >= -1800000.0 && x <= 1450000.0 && y >= -400000.0 && y <= 1350000.0) return 3500.0;  // shallow shelf
        if (std::hypot(x - 350000.0, y - 1750000.0) <= 40000.0) return 4500.0;                     // South island
        if (std::hypot(x - 1800000.0, y - 700000.0) <= 35000.0) return 4500.0;                     // East island
        return 1000.0;  // deep open ocean (depth 2800 >= 500)
    };

    std::mt19937_64 rng(0x7E22A001ULL);
    uint64_t serial = 0;
    const auto built = sport_build_initial_grounds(catalog, settings, &water, rng, serial, &ground, &nodes);

    size_t west_n = 0, fresh_n = 0, south_n = 0, east_n = 0;
    for (const auto& g : built) {
        const double x = g.definition.center[0];
        const double y = g.definition.center[1];
        const double z = g.definition.center[2];
        if (g.definition.set == "Deep_Sea_West") {
            assert(g.definition.water == SportWater::Salt);
            assert(x <= -1800000.0);
            ++west_n;
        } else if (g.definition.set == "Fresh_Lake_Test") {
            assert(g.definition.water == SportWater::Fresh);
            ++fresh_n;
        } else if (g.definition.set == "Deep_Sea_Fishing_South_Ocean") {
            assert(g.definition.water == SportWater::Salt);
            assert(std::abs(z - 3900.0) < 1e-6);
            // Resolved bounds: [-500000, 1250000] x [1000000, 2200000]
            assert(x >= -500000.0 && x <= 1250000.0);
            assert(y >= 1000000.0 && y <= 2200000.0);
            // Must be >= 60000 cm clear of southern shelf (Y = 1350000) and >= 60000 cm inside southern border (2200000)
            assert(y >= 1350000.0 + 60000.0 - 1e-6);
            assert(y <= 2200000.0 - 60000.0 + 1e-6);
            // Clear of South mid-ocean island (worst-case 12-point ring lower bound for R=40000, r=60000 is ~94818 cm)
            assert(std::hypot(x - 350000.0, y - 1750000.0) >= 94000.0);
            const auto fl = ground(x, y);
            assert(fl.has_value() && *fl <= 3300.0);
            ++south_n;
        } else if (g.definition.set == "Deep_Sea_Fishing_East_Desert_Ocean") {
            assert(g.definition.water == SportWater::Salt);
            assert(std::abs(z - 3900.0) < 1e-6);
            // Resolved bounds: [1100000, 2200000] x [0, 2200000]
            assert(x >= 1100000.0 && x <= 2200000.0);
            assert(y >= 0.0 && y <= 2200000.0);
            // Must be >= 50000 cm inside eastern and southern map borders (2200000)
            assert(x <= 2200000.0 - 50000.0 + 1e-6);
            assert(y <= 2200000.0 - 50000.0 + 1e-6);
            // Must be clear of Sandsquall Desert + shelf (X <= 1450000 && Y <= 1350000) by ~50000 cm
            const double dx_shelf = std::max(0.0, 1450000.0 - x);
            const double dy_shelf = std::max(0.0, 1350000.0 - y);
            if (dx_shelf > 0.0 && dy_shelf > 0.0) {
                assert(false);  // inside shelf/desert!
            }
            if (y <= 1350000.0) {
                assert(x >= 1450000.0 + 50000.0 - 1e-6);
            } else if (x <= 1450000.0) {
                assert(y >= 1350000.0 + 50000.0 - 1e-6);
            } else {
                // Worst-case 12-point ring clearance at a 90-degree corner (210/240 deg rays bracketing 225 deg) is r * sqrt(2)/2 ~= 35355 cm.
                assert(std::hypot(x - 1450000.0, y - 1350000.0) >= 35000.0);
            }
            // Clear of East mid-ocean island (worst-case 12-point ring lower bound for R=35000, r=50000 is ~80816 cm)
            assert(std::hypot(x - 1800000.0, y - 700000.0) >= 80000.0);
            const auto fl = ground(x, y);
            assert(fl.has_value() && *fl <= 3300.0);
            ++east_n;
        } else {
            assert(false);
        }
    }
    assert(west_n == 4);
    assert(fresh_n == 2);
    assert(south_n >= 12 && south_n <= 16);
    assert(east_n >= 10 && east_n <= 14);
}

}  // namespace

int main() {
    test_shipped_config_default();
    test_settings_from_json_valid_and_malformed();
    test_open_ocean_and_min_depth_filtering();
    test_combined_catalog_and_extra_areas();
    test_topmost_surface_and_stacked_volumes();
    test_narrow_bounds_and_numeric_guards();
    test_narrow_strip_fallback_sweep();
    test_relocation_and_point_in_area();
    test_open_ocean_bounds_and_dynamic_anchors();
    test_clearance_rings_shore_and_edge();
    test_shipped_verra_south_and_east_desert_bands_end_to_end();
    std::cout << "test_sport_fishing_extra_areas: all checks passed\n";
    return 0;
}
