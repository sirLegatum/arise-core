#pragma once
// Sport fishing's design data (docs/sport-fishing.md "The data"):
// design/sport-fishing.json, written by design generator
// from the design records this server already reads -- the abilities, their
// montages and hits, the effects, the lures', rods' and crates' stats, the
// fish's stat lists, the Fishing leveling type -- joined with what no design
// file carries and the generator cites: CacheDB's FFishingSizeData (t126) and
// crate base values (t20), the two spawn tables (t287), the captured class
// GUIDs and montage GUIDs, the fishing grounds the Corsair's radar listed, the
// root-motion velocities, the problem gaps and the timing and rule constants
// the 13 sport-fishing captures settled.
//
// Header-only and free of I/O but `load`, like world/trade_catalog.h. An
// absent file is an empty catalog: nobody can sport-fish, and the server says
// so (sport_fishing.inl).
#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include <nlohmann/json.hpp>

namespace aoc::world::fishing {

enum class SportWater { Salt, Fresh };
inline std::string_view sport_water_name(SportWater water) { return water == SportWater::Salt ? "Salt" : "Fresh"; }

/// ESportFishSize: what SportFishInfo.Size carries (3 bits) and what the
/// FishSize blackboard int the strain arithmetic reads is.
enum class SportFishSize : uint8_t { Small = 1, Medium = 2, Large = 3 };
inline constexpr std::array<SportFishSize, 3> kSportFishSizes{SportFishSize::Small, SportFishSize::Medium,
                                                              SportFishSize::Large};
inline std::string_view sport_size_name(SportFishSize size) {
    switch (size) {
    case SportFishSize::Small: return "Small";
    case SportFishSize::Medium: return "Medium";
    case SportFishSize::Large: return "Large";
    }
    return "Small";
}
inline size_t sport_size_index(SportFishSize size) { return static_cast<size_t>(size) - 1; }

/// A montage the server exports by its package path, and the static GUID
/// retail exported it under in the captures (for the wire tests; the server
/// mints its own, game_server_abilities.inl `montage_asset_ids`).
struct SportMontage {
    std::string name;   // CM_M_ABLT_SportFishing_Montage
    std::string path;   // /Game/Characters/Animations/00_ABLT/CM_M_ABLT_SportFishing_Montage
    uint64_t retail_guid = 0;
    bool exportable() const { return !name.empty() && !path.empty(); }
};

struct SportAbility {
    std::string name;
    uint64_t id = 0;
    SportMontage montage;
};

/// One of the fish's five moves and the player's answer to it.
struct SportProblem {
    size_t index = 0;
    std::string fish_ability;           // FISHING_Fish_SwimLeft
    uint64_t fish_ability_id = 0;
    SportMontage montage;               // what the fish plays (SwimLeft plays SportFish_SwimRight_Montage)
    std::string effect;                 // FISH_Problem_SwimLeft
    uint64_t effect_id = 0;
    std::string counter;                // FISHING_PLAYER_Pull_Right
    uint64_t counter_id = 0;
    SportMontage counter_montage;
    std::string solved_hit;             // FISH_Hit_ProblemSolved, ..._ReelIn_Damage, ..._ReelIn_Big_Damage
    uint64_t solved_hit_id = 0;
    std::optional<SportMontage> slow_montage;   // what an answered swim or run switches to
    std::array<double, 3> velocity{};           // root motion, cm/s in the fish's frame
    std::optional<std::array<double, 3>> slow_velocity;
    double montage_seconds = 5.0;
    double weight = 1.0;                        // how often retail's fish chose it
    std::vector<std::pair<double, double>> next;  // seconds to the next problem's start, weight
    /// A reel answers a Dive or a Breach and takes health; a pull or the
    /// eased line answers a swim or a run and takes 1.
    bool reel() const { return solved_hit != "FISH_Hit_ProblemSolved"; }
};

struct SportHit {
    std::string name;
    uint64_t id = 0;
};

struct SportEffect {
    std::string name;
    uint64_t id = 0;
    double duration = 0;     // seconds; 0 when the record's is an expression or none
    bool infinite = false;
    double tick = 0;
    int stack_limit = 0;
};

struct SportSize {
    SportFishSize size = SportFishSize::Small;
    std::string name;            // Small
    int fish_size = 1;           // the FishSize blackboard int
    std::string crate_word;      // Crate_Fishing_<Small>_Salt_Tuna
    std::string size_data_word;  // FFishingSizeData <Fry>
    int level = 10;              // the NPC level its stats are read at (INFERRED)
    std::array<double, 2> info_range{};  // SportFishInfo weight and length, uniform in this range
    std::string hooked_callout;  // SportFishing_FishHooked_Small
    uint64_t stat_initializer = 0;
    double max_health = 0;
    double regen_per_s = 0;
};

struct SportCrate {
    std::string item;            // Crate_Fishing_Small_Salt_Sailfish
    uint64_t item_id = 0;
    std::string display;         // Sailfish Fry Crate
    int level = 0;
    uint64_t size_data = 0;      // FFishingSizeData record
    std::array<double, 2> weight_kg{}, length_cm{};
    uint64_t loot_table = 0;     // Sport_Fishing_Fish_Loot_<Species>_<Size>, 0 when none
};

/// Commodity_Fish_Crate_<Species>_BaseValue: base + k * (GetFishWeight() * mult), copper.
struct SportCrateValue {
    uint64_t record = 0;
    double base = 0, k = 0, weight_mult = 0;
};

struct SportSpecies {
    size_t index = 0;
    std::string name;            // Sailfish
    SportWater water = SportWater::Salt;
    int spawn_slot = 1;          // which of the lure's Type_Fish0N weights picks it
    double base_weight = 0.0;    // t287 FSportFishingSpawnOption::DistributionWeight (0 in CL439850)
    std::string class_path;      // /Game/.../SportFish_Sailfish.SportFish_Sailfish_C
    std::string cdo;             // Default__SportFish_Sailfish_C
    std::string package;         // /Game/.../SportFish_Sailfish
    uint32_t class_checksum = 0;
    uint64_t class_guid = 0, package_guid = 0;   // retail's static GUIDs; 0 for the freshwater four
    std::array<SportCrate, 3> crates{};          // by size
    SportCrateValue value;
    const SportCrate& crate(SportFishSize size) const { return crates[sport_size_index(size)]; }
};

struct SportLure {
    std::string item;
    uint64_t item_id = 0;
    std::string display;
    int level = 0;
    double power = 0, hook_rate = 0;
    std::array<double, 3> size_weights{};   // Small, Medium, Large
    std::array<double, 4> type_weights{};   // spawn slots 1..4
    double rare_chance = 0;
};

struct SportRod {
    std::string item;
    uint64_t item_id = 0;
    int level = 0;
    double power = 0;
    double max_durability = 0;
};

struct SportChum {
    std::string item;
    uint64_t item_id = 0;
    SportWater water = SportWater::Salt;
};

/// A fishing ground: where chum makes the water fishable.
struct SportGroundDefinition {
    std::string tracking_guid;   // 32 hex digits; empty: the server makes one from its place
    std::array<double, 3> center{};
    SportWater water = SportWater::Salt;
    std::string set;             // the population set it belongs to
    bool observed = true;        // listed by retail's radar (else INFERRED)
};

/// One sub-area circle of a CacheDB FPopulationAreaRecordBase (t228, structs.hpp:41351).
struct SportAreaCircle {
    std::array<double, 3> center{};
    double extent_cm = 0.0;
    int weight = 1;
    int max_spawns = -1;         // <= 0: unlimited (retail uses -1 and -4)
};

/// One edge of a rectangular spawn region: either an explicit world coordinate (`anchor` empty)
/// or a runtime-resolved world anchor ("sea_min_x", "sea_max_x", "sea_min_y", "sea_max_y", or "node:<name>")
/// plus optional `offset_cm` stored in `value`.
struct SportAreaBoundEdge {
    double value = 0.0;
    std::string anchor;
    bool dynamic() const { return !anchor.empty(); }
};

/// Optional axis-aligned 2D rectangular spawn bounds (world cm), for config-defined areas.
struct SportAreaBounds {
    double min_x = 0.0;
    double max_x = 0.0;
    double min_y = 0.0;
    double max_y = 0.0;
    std::optional<double> z;  // omitted: sea_surface_z + 100 (Salt) or water surface (Fresh)
    std::optional<SportAreaBoundEdge> min_x_spec;
    std::optional<SportAreaBoundEdge> max_x_spec;
    std::optional<SportAreaBoundEdge> min_y_spec;
    std::optional<SportAreaBoundEdge> max_y_spec;
    bool has_dynamic_edges() const {
        return (min_x_spec && min_x_spec->dynamic()) || (max_x_spec && max_x_spec->dynamic()) ||
               (min_y_spec && min_y_spec->dynamic()) || (max_y_spec && max_y_spec->dynamic());
    }
};

/// One placed CacheDB FPopulationSetRecordBase -> FPopulationAreaRecordBase (t361/t234/t228/t230).
struct SportPopulationArea {
    std::string name;            // e.g. Deep_Sea_Fishing_TUR_West, Sport_Fishing_Fresh_Water_Riverlands
    uint64_t area_id = 0;
    uint64_t set_id = 0;
    SportWater water = SportWater::Salt;
    int min_spawns = 0;
    int max_spawns = 0;
    int force_respawn = 0;       // ForceRespawnNumSpawns (5 deep sea, 0 fresh)
    bool prevent_overlap = false;
    double partition_length_cm = 0.0;
    double respawn_s = 300.0;    // FPopulationInstanceRecordBase::RespawnTime (300 s salt, 150 s fresh)
    std::vector<SportAreaCircle> circles;
    std::optional<SportAreaBounds> bounds;
    double min_depth_cm = 0.0;            // > 0 requires terrain floor at least min_depth_cm below surface when loaded
    double min_shore_distance_cm = 0.0;   // > 0 requires 2D open-ocean + depth clearance from shore/islands/shallows (Salt)
    double min_edge_distance_cm = 0.0;    // > 0 requires 2D sea-volume clearance from outer ocean/map border (Salt)
    bool require_open_ocean = false;      // when true for Salt, validates via WaterVolumes::open_ocean_at(...)
    bool has_geometry() const { return !circles.empty() || bounds.has_value(); }
};

struct SportCallout {
    std::string key;
    uint8_t category = 124, type = 1;
};

/// The minigame's clocks (seconds), the captures' measurements.
struct SportTiming {
    double cast_max = 120.0, cast_hit = 0.3271, hook_first_roll = 6.0, hook_roll_interval = 3.0;
    double hooked_montage_after = 0.06, hook_callout_after = 0.53, cast_end_after_hook = 1.0;
    double face_player_after_hook = 0.6, first_problem_after_hook = 2.53;
    double counter_tick = 0.5;
    int counter_ticks = 11;
    double problem_effect = 5.0, regen_interval = 2.0, movement_update = 0.0667;
    std::array<double, 3> resurface_velocity{127.0, 252.0, 372.0};
    double chum_cast = 2.0, chum_duration = 3600.0, chum_end = 3.69;
    double escape_callout_after_limit = 0.035, escape_close_after = 2.04, execute_end = 1.94;
    double lure_callout_lifetime = 3.0, debug_timer = 30.0;
    std::array<double, 3> fight_timer{720.0, 450.0, 360.0};
};

struct SportRules {
    int strain_limit = 30;
    int passive_strain_stacks = 1;
    std::array<int, 3> strain_removed_per_solved_tick{3, 2, 1};   // Small, Medium, Large
    double execute_threshold = 0.075;
    int execute_after_turns = 2;
    double rod_durability_loss = 10.0;
    double keep_lure_per_level = 0.001;
    double fish_spawn_z_offset = -60.0;
    double ground_radius = 3000.0;
    double ground_radius_salt = 5000.0;   // BP_FishingGroundMed_C CapsuleRadius
    double ground_radius_fresh = 4000.0;  // BP_FishingGroundFreshwaterMed_C CapsuleRadius
    uint32_t max_fish_hooked = 200;       // BP_FishingGround{Med,FreshwaterMed}_C MaxFishHookedCount
    double ground_net_cull_cm = 25000.0;  // BP_FishingGroundBase_C sqrt(NetCullDistanceSquared)
    double ground_radius_for(SportWater water) const {
        return water == SportWater::Fresh ? ground_radius_fresh : ground_radius_salt;
    }
};

class SportFishingCatalog {
public:
    static uint64_t record_id(const nlohmann::json& value) {
        if (value.is_number_unsigned()) return value.get<uint64_t>();
        if (!value.is_string()) throw std::runtime_error("a record id is a string");
        const auto text = value.get<std::string>();
        size_t used = 0;
        const uint64_t id = std::stoull(text, &used, 0);
        if (used != text.size()) throw std::runtime_error("not a record id: " + text);
        return id;
    }
    static uint64_t optional_id(const nlohmann::json& object, const char* key) {
        const auto it = object.find(key);
        return it == object.end() || it->is_null() ? 0 : record_id(*it);
    }
    static SportWater water_of(const std::string& text) {
        if (text == "Salt") return SportWater::Salt;
        if (text == "Fresh") return SportWater::Fresh;
        throw std::runtime_error("a water is Salt or Fresh, not " + text);
    }
    static SportMontage montage_of(const std::string& path, const nlohmann::json& guid) {
        SportMontage out;
        out.path = path;
        const auto slash = path.rfind('/');
        out.name = slash == std::string::npos ? path : path.substr(slash + 1);
        out.retail_guid = guid.is_null() ? 0 : record_id(guid);
        return out;
    }
    static SportAbility ability_of(const nlohmann::json& row) {
        SportAbility out;
        out.name = row.at("name").get<std::string>();
        out.id = record_id(row.at("id"));
        if (row.contains("montage"))
            out.montage = montage_of(row.at("montage").get<std::string>(),
                                     row.value("montage_guid", nlohmann::json()));
        return out;
    }
    static double number_or_zero(const nlohmann::json& value) {
        if (value.is_number()) return value.get<double>();
        if (value.is_string()) {
            const auto text = value.get<std::string>();
            try {
                size_t used = 0;
                const double number = std::stod(text, &used);
                return used == text.size() ? number : 0.0;
            } catch (const std::exception&) {
                return 0.0;
            }
        }
        return 0.0;
    }
    static std::array<double, 3> vector3(const nlohmann::json& value) {
        const auto v = value.get<std::vector<double>>();
        if (v.size() != 3) throw std::runtime_error("a vector has three components");
        return {v[0], v[1], v[2]};
    }
    template <size_t N>
    static std::array<double, N> array_of(const nlohmann::json& value) {
        const auto v = value.get<std::vector<double>>();
        if (v.size() != N) throw std::runtime_error("an array has the wrong length");
        std::array<double, N> out{};
        std::copy(v.begin(), v.end(), out.begin());
        return out;
    }

    static SportFishingCatalog from_json(const nlohmann::json& document) {
        SportFishingCatalog c;
        if (document.value("schema", std::string{}) != "sport-fishing/1")
            throw std::runtime_error("design/sport-fishing.json is schema sport-fishing/1");
        const auto& abilities = document.at("abilities");
        c.cast_ = ability_of(abilities.at("cast"));
        c.chum_ability_ = ability_of(abilities.at("chum"));
        for (const auto& row : abilities.at("counters")) c.counters_.push_back(ability_of(row));
        c.release_ = ability_of(abilities.at("release"));
        for (const auto& row : abilities.at("fish")) c.fish_abilities_.push_back(ability_of(row));
        for (const auto& id : abilities.at("fish_records_to_load_ids")) c.fish_records_to_load_.push_back(record_id(id));
        c.player_records_to_load_ = abilities.at("player_records_to_load").get<std::vector<std::string>>();
        const auto& hooked = abilities.at("hooked_montage");
        c.hooked_montage_ = montage_of(hooked.at("path").get<std::string>(), hooked.at("montage_guid"));
        for (const auto& name : {"FISHING_Fish_Execute", "FISHING_Fish_Escape"})
            if (!c.fish_ability(name)) throw std::runtime_error(std::string("the fish abilities name ") + name);

        for (const auto& row : document.at("problems")) {
            SportProblem p;
            p.index = c.problems_.size();
            p.fish_ability = row.at("fish_ability").get<std::string>();
            p.fish_ability_id = record_id(row.at("fish_ability_id"));
            p.montage = montage_of(row.at("montage").get<std::string>(), row.at("montage_guid"));
            p.effect = row.at("effect").get<std::string>();
            p.effect_id = record_id(row.at("effect_id"));
            p.counter = row.at("counter").get<std::string>();
            p.counter_id = record_id(row.at("counter_id"));
            p.counter_montage = montage_of(row.at("counter_montage").get<std::string>(), row.at("counter_montage_guid"));
            p.solved_hit = row.at("solved_hit").get<std::string>();
            p.solved_hit_id = record_id(row.at("solved_hit_id"));
            if (row.contains("slow_montage_path") && !row.at("slow_montage_path").is_null())
                p.slow_montage = montage_of(row.at("slow_montage_path").get<std::string>(), row.at("slow_montage_guid"));
            p.velocity = vector3(row.at("velocity"));
            if (!row.at("slow_velocity").is_null()) p.slow_velocity = vector3(row.at("slow_velocity"));
            p.montage_seconds = row.at("montage_seconds").get<double>();
            p.weight = row.at("weight").get<double>();
            for (const auto& gap : row.at("next")) p.next.emplace_back(gap.at(0).get<double>(), gap.at(1).get<double>());
            if (p.next.empty() || !(p.montage_seconds > 0)) throw std::runtime_error(p.fish_ability + ": no timing");
            c.problems_.push_back(std::move(p));
        }
        if (c.problems_.size() != 5) throw std::runtime_error("the fish has five problems");

        for (const auto& [name, row] : document.at("hits").items())
            c.hits_[name] = SportHit{row.at("name").get<std::string>(), record_id(row.at("id"))};
        for (const auto& [name, row] : document.at("damage").items()) c.damage_[name] = record_id(row.at("id"));
        for (const auto& [name, row] : document.at("effects").items()) {
            SportEffect e;
            e.name = row.at("name").get<std::string>();
            e.id = record_id(row.at("id"));
            e.duration = number_or_zero(row.value("duration", nlohmann::json()));
            e.infinite = row.value("infinite", false);
            e.tick = row.value("tick", 0.0);
            e.stack_limit = row.value("stack_limit", 0);
            c.effects_[name] = e;
        }
        for (const auto& [name, id] : document.at("stats").items()) c.stats_[name] = record_id(id);
        c.leveling_type_ = record_id(document.at("leveling_type").at("id"));
        const auto& alignments = document.at("alignments");
        c.sport_fish_alignment_ = record_id(alignments.at("SportFish"));
        c.sport_fisher_alignment_ = record_id(alignments.at("SportFisher"));
        c.instigator_alignment_ = record_id(alignments.at("Instigator"));

        for (const auto size : kSportFishSizes) {
            const auto& row = document.at("sizes").at(std::string(sport_size_name(size)));
            SportSize s;
            s.size = size;
            s.name = std::string(sport_size_name(size));
            s.fish_size = row.at("fish_size").get<int>();
            s.crate_word = row.at("crate").get<std::string>();
            s.size_data_word = row.at("size_data").get<std::string>();
            s.level = row.at("level").get<int>();
            s.info_range = array_of<2>(row.at("info_range"));
            s.hooked_callout = row.at("callout").get<std::string>();
            s.stat_initializer = record_id(row.at("stat_initializer"));
            s.max_health = row.at("max_health").get<double>();
            s.regen_per_s = row.at("health_regen_per_s").get<double>();
            if (!(s.max_health > 0)) throw std::runtime_error(s.name + ": a fish has health");
            c.sizes_[sport_size_index(size)] = s;
        }

        for (const auto& row : document.at("species")) {
            SportSpecies sp;
            sp.index = c.species_.size();
            sp.name = row.at("name").get<std::string>();
            sp.water = water_of(row.at("water").get<std::string>());
            sp.spawn_slot = row.at("spawn_slot").get<int>();
            if (sp.spawn_slot < 1 || sp.spawn_slot > 4) throw std::runtime_error(sp.name + ": spawn slots are 1 to 4");
            sp.base_weight = row.value("base_weight", 0.0);
            sp.class_path = row.at("class_path").get<std::string>();
            sp.cdo = row.at("class_cdo").get<std::string>();
            sp.package = row.at("package").get<std::string>();
            sp.class_checksum = static_cast<uint32_t>(record_id(row.at("class_checksum")));
            sp.class_guid = optional_id(row, "class_guid");
            sp.package_guid = optional_id(row, "package_guid");
            for (const auto size : kSportFishSizes) {
                const auto& crate = row.at("crates").at(std::string(sport_size_name(size)));
                SportCrate out;
                out.item = crate.at("item").get<std::string>();
                out.item_id = record_id(crate.at("item_id"));
                out.display = crate.value("display", out.item);
                out.level = crate.value("level", 0);
                out.size_data = record_id(crate.at("size_data"));
                out.weight_kg = array_of<2>(crate.at("weight_kg"));
                out.length_cm = array_of<2>(crate.at("length_cm"));
                out.loot_table = optional_id(crate, "loot_table");
                sp.crates[sport_size_index(size)] = out;
            }
            const auto& value = row.at("value");
            sp.value = SportCrateValue{record_id(value.at("record")), value.at("base").get<double>(),
                                       value.at("k").get<double>(), value.at("weight_mult").get<double>()};
            c.species_.push_back(std::move(sp));
        }
        if (c.species_.empty()) throw std::runtime_error("no species");

        for (const auto& row : document.at("lures")) {
            SportLure lure;
            lure.item = row.at("item").get<std::string>();
            lure.item_id = record_id(row.at("item_id"));
            lure.display = row.value("display", lure.item);
            lure.level = row.value("level", 0);
            lure.power = row.at("power").get<double>();
            lure.hook_rate = row.at("hook_rate").get<double>();
            lure.size_weights = array_of<3>(row.at("size_weights"));
            lure.type_weights = array_of<4>(row.at("type_weights"));
            lure.rare_chance = row.value("rare_chance", 0.0);
            c.lures_.push_back(std::move(lure));
        }
        for (const auto& row : document.at("rods")) {
            SportRod rod;
            rod.item = row.at("item").get<std::string>();
            rod.item_id = record_id(row.at("item_id"));
            rod.level = row.value("level", 0);
            rod.power = row.at("power").get<double>();
            rod.max_durability = number_or_zero(row.value("max_durability", nlohmann::json()));
            c.rods_.push_back(std::move(rod));
        }
        for (const auto& row : document.at("chum"))
            c.chum_.push_back(SportChum{row.at("item").get<std::string>(), record_id(row.at("item_id")),
                                        water_of(row.at("water").get<std::string>())});
        for (const auto& row : document.at("grounds")) {
            SportGroundDefinition g;
            if (!row.at("tracking_guid").is_null()) {
                std::string guid;
                for (const char ch : row.at("tracking_guid").get<std::string>())
                    if (ch != '-') guid.push_back(ch);
                // sport_ground_guid (CharacterGuidCodec::parse) would answer a made-up guid for a text that is no hex,
                // so it is refused here, where the data is read, instead of a ground quietly getting another guid.
                if (guid.size() != 32 || guid.find_first_not_of("0123456789abcdefABCDEF") != std::string::npos)
                    throw std::runtime_error("a TrackingGuid is 32 hex digits");
                g.tracking_guid = guid;
            }
            g.center = vector3(row.at("center"));
            g.water = water_of(row.at("water").get<std::string>());
            g.set = row.value("set", std::string{});
            g.observed = row.value("source", std::string("observed")) == "observed";
            c.grounds_.push_back(std::move(g));
        }
        if (const auto areas = document.find("areas"); areas != document.end() && areas->is_array()) {
            for (const auto& row : *areas) {
                SportPopulationArea a;
                a.name = row.at("name").get<std::string>();
                a.area_id = optional_id(row, "area_id");
                a.set_id = optional_id(row, "set_id");
                a.water = water_of(row.at("water").get<std::string>());
                a.min_spawns = row.at("min_spawns").get<int>();
                a.max_spawns = row.at("max_spawns").get<int>();
                a.force_respawn = row.value("force_respawn", 0);
                a.prevent_overlap = row.value("prevent_overlap", false);
                a.partition_length_cm = row.value("partition_length_cm", 0.0);
                a.respawn_s = row.value("respawn_s", a.water == SportWater::Fresh ? 150.0 : 300.0);
                for (const auto& circle : row.at("circles")) {
                    SportAreaCircle sc;
                    sc.center = vector3(circle.at("center"));
                    sc.extent_cm = circle.at("extent_cm").get<double>();
                    sc.weight = circle.value("weight", 1);
                    sc.max_spawns = circle.value("max_spawns", -1);
                    a.circles.push_back(sc);
                }
                if (!a.circles.empty() && a.max_spawns > 0) c.areas_.push_back(std::move(a));
            }
        }
        const auto& tracking = document.at("tracking");
        c.tracking_variant_ = static_cast<uint8_t>(tracking.at("variant").get<int>());
        c.map_icon_ = record_id(tracking.at("map_icon_visual"));
        c.map_icon_type_ = record_id(tracking.at("map_icon_type"));

        const auto& callouts = document.at("callouts");
        c.callout_table_ = callouts.at("table").get<std::string>();
        const auto callout = [&](const char* key) {
            const auto& row = callouts.at(key);
            return SportCallout{row.at("key").get<std::string>(), static_cast<uint8_t>(row.at("category").get<int>()),
                                static_cast<uint8_t>(row.at("type").get<int>())};
        };
        c.catch_callout_ = callout("catch");
        c.critical_callout_ = callout("critical");
        c.escaped_callout_ = callout("escaped");
        c.ending_callout_ = callout("ending");
        c.error_despawn_callout_ = callout("error_despawn");
        const auto& fallback = callouts.at("default");
        c.default_category_ = static_cast<uint8_t>(fallback.at("category").get<int>());
        c.default_type_ = static_cast<uint8_t>(fallback.at("type").get<int>());
        c.point_size_ = static_cast<uint8_t>(fallback.value("point_size", 32));
        c.lure_lost_namespace_ = callouts.at("lure_lost").at("namespace").get<std::string>();
        c.lure_lost_key_ = callouts.at("lure_lost").at("key").get<std::string>();
        c.lure_kept_key_ = callouts.at("lure_kept").at("key").get<std::string>();
        c.no_bite_key_ = callouts.at("no_bite").at("key").get<std::string>();

        c.hook_xp_ = document.at("xp").at("hook").get<int64_t>();
        c.catch_xp_ = document.at("xp").at("catch").get<int64_t>();

        const auto& rules = document.at("rules");
        auto& r = c.rules_;
        r.strain_limit = rules.at("strain_limit").get<int>();
        r.passive_strain_stacks = rules.at("passive_strain_stacks").get<int>();
        const auto& removed = rules.at("strain_removed_per_solved_tick");
        r.strain_removed_per_solved_tick = {removed.at("Small").get<int>(), removed.at("Medium").get<int>(),
                                            removed.at("Large").get<int>()};
        r.execute_threshold = rules.at("execute_threshold").get<double>();
        r.execute_after_turns = rules.at("execute_after_turns").get<int>();
        r.rod_durability_loss = rules.at("rod_durability_loss").get<double>();
        r.keep_lure_per_level = rules.at("keep_lure_per_level").get<double>();
        r.fish_spawn_z_offset = rules.at("fish_spawn_z_offset_cm").get<double>();
        r.ground_radius = rules.at("ground_radius_cm").get<double>();
        r.ground_radius_salt = rules.value("ground_radius_salt_cm", 5000.0);
        r.ground_radius_fresh = rules.value("ground_radius_fresh_cm", 4000.0);
        r.max_fish_hooked = static_cast<uint32_t>(std::max(0, rules.value("max_fish_hooked", 200)));
        r.ground_net_cull_cm = rules.value("ground_net_cull_cm", 25000.0);

        const auto& timing = document.at("timing");
        auto& t = c.timing_;
        t.cast_max = timing.at("cast_max_s").get<double>();
        t.cast_hit = timing.at("cast_hit_s").get<double>();
        t.hook_first_roll = timing.at("hook_first_roll_s").get<double>();
        t.hook_roll_interval = timing.at("hook_roll_interval_s").get<double>();
        t.hooked_montage_after = timing.at("hooked_montage_after_s").get<double>();
        t.hook_callout_after = timing.at("hook_callout_after_s").get<double>();
        t.cast_end_after_hook = timing.at("cast_end_after_hook_s").get<double>();
        t.face_player_after_hook = timing.at("face_player_after_hook_s").get<double>();
        t.first_problem_after_hook = timing.at("first_problem_after_hook_s").get<double>();
        t.counter_tick = timing.at("counter_tick_s").get<double>();
        t.counter_ticks = timing.at("counter_ticks").get<int>();
        t.problem_effect = timing.at("problem_effect_s").get<double>();
        t.regen_interval = timing.at("regen_interval_s").get<double>();
        t.movement_update = timing.at("movement_update_s").get<double>();
        t.resurface_velocity = array_of<3>(timing.at("resurface_velocity"));
        t.chum_cast = timing.at("chum_cast_s").get<double>();
        t.chum_duration = timing.at("chum_duration_s").get<double>();
        t.chum_end = timing.at("chum_end_s").get<double>();
        t.escape_callout_after_limit = timing.at("escape_callout_after_limit_s").get<double>();
        t.escape_close_after = timing.at("escape_close_after_s").get<double>();
        t.execute_end = timing.at("execute_end_s").get<double>();
        t.lure_callout_lifetime = timing.at("lure_callout_lifetime_s").get<double>();
        t.debug_timer = timing.at("debug_timer_s").get<double>();
        const auto& fight = timing.at("fight_timer_s");
        t.fight_timer = {fight.at("Small").get<double>(), fight.at("Medium").get<double>(),
                         fight.at("Large").get<double>()};

        if (document.contains("vendor")) {
            const auto& vendor = document.at("vendor");
            c.vendor_def_ = record_id(vendor.at("vendor_def"));
            c.money_tier_ = optional_id(vendor, "money_tier");
        }
        for (const auto& counter : c.counters_)
            if (!c.problem_by_counter(counter.id))
                throw std::runtime_error(counter.name + " answers none of the fish's problems");
        return c;
    }

    /// An absent file is an empty catalog.
    static SportFishingCatalog load(const std::filesystem::path& path) {
        std::ifstream input(path);
        if (!input) return {};
        return from_json(nlohmann::json::parse(input));
    }

    bool empty() const { return species_.empty(); }

    // ---- abilities ----
    const SportAbility& cast() const { return cast_; }
    const SportAbility& chum_ability() const { return chum_ability_; }
    const SportAbility& release() const { return release_; }
    const std::vector<SportAbility>& counters() const { return counters_; }
    const SportAbility* counter(uint64_t id) const {
        for (const auto& counter : counters_)
            if (counter.id == id) return &counter;
        return nullptr;
    }
    const SportAbility* fish_ability(std::string_view name) const {
        for (const auto& ability : fish_abilities_)
            if (ability.name == name) return &ability;
        return nullptr;
    }
    const std::vector<SportAbility>& fish_abilities() const { return fish_abilities_; }
    const std::vector<uint64_t>& fish_records_to_load() const { return fish_records_to_load_; }
    const std::vector<std::string>& player_records_to_load() const { return player_records_to_load_; }
    const SportMontage& hooked_montage() const { return hooked_montage_; }
    /// The abilities the sport-fishing path answers itself: the cast, the
    /// five counters and the release. The chum is an item's cast and goes
    /// through the item path.
    bool owns(uint64_t ability) const {
        return ability && (ability == cast_.id || ability == release_.id || counter(ability));
    }

    // ---- problems ----
    const std::vector<SportProblem>& problems() const { return problems_; }
    const SportProblem* problem_by_counter(uint64_t counter) const {
        for (const auto& problem : problems_)
            if (problem.counter_id == counter) return &problem;
        return nullptr;
    }
    const SportProblem* problem_by_name(std::string_view name) const {
        for (const auto& problem : problems_) {
            const std::string_view ability = problem.fish_ability;
            if (ability == name || (ability.size() > name.size() &&
                                    ability.substr(ability.size() - name.size()) == name &&
                                    ability[ability.size() - name.size() - 1] == '_'))
                return &problem;
        }
        return nullptr;
    }

    // ---- records ----
    uint64_t hit(std::string_view name) const {
        const auto it = hits_.find(std::string(name));
        return it == hits_.end() ? 0 : it->second.id;
    }
    uint64_t damage(std::string_view name) const {
        const auto it = damage_.find(std::string(name));
        return it == damage_.end() ? 0 : it->second;
    }
    const SportEffect* effect(std::string_view name) const {
        const auto it = effects_.find(std::string(name));
        return it == effects_.end() ? nullptr : &it->second;
    }
    uint64_t effect_id(std::string_view name) const {
        const auto* e = effect(name);
        return e ? e->id : 0;
    }
    uint64_t stat(std::string_view name) const {
        const auto it = stats_.find(std::string(name));
        return it == stats_.end() ? 0 : it->second;
    }
    uint64_t leveling_type() const { return leveling_type_; }
    uint64_t sport_fish_alignment() const { return sport_fish_alignment_; }
    uint64_t sport_fisher_alignment() const { return sport_fisher_alignment_; }
    uint64_t instigator_alignment() const { return instigator_alignment_; }

    // ---- fish ----
    const SportSize& size(SportFishSize size) const { return sizes_[sport_size_index(size)]; }
    const std::vector<SportSpecies>& species() const { return species_; }
    const SportSpecies* species_named(std::string_view name) const {
        for (const auto& sp : species_) {
            if (sp.name.size() != name.size()) continue;
            bool same = true;
            for (size_t i = 0; i < name.size() && same; ++i)
                same = std::tolower(static_cast<unsigned char>(sp.name[i])) ==
                       std::tolower(static_cast<unsigned char>(name[i]));
            if (same) return &sp;
        }
        return nullptr;
    }
    /// The species of `water` in spawn-slot order (1..4).
    std::vector<const SportSpecies*> species_of(SportWater water) const {
        std::vector<const SportSpecies*> out;
        for (const auto& sp : species_)
            if (sp.water == water) out.push_back(&sp);
        std::sort(out.begin(), out.end(), [](const auto* a, const auto* b) { return a->spawn_slot < b->spawn_slot; });
        return out;
    }
    /// Which fish a crate holds, by the crate's item id.
    struct CrateOf {
        const SportSpecies* species = nullptr;
        SportFishSize size = SportFishSize::Small;
    };
    std::optional<CrateOf> crate(uint64_t item_id) const {
        for (const auto& sp : species_)
            for (const auto size : kSportFishSizes)
                if (sp.crate(size).item_id == item_id) return CrateOf{&sp, size};
        return std::nullopt;
    }

    // ---- gear ----
    const std::vector<SportLure>& lures() const { return lures_; }
    const SportLure* lure(uint64_t item_id) const {
        for (const auto& lure : lures_)
            if (lure.item_id == item_id) return &lure;
        return nullptr;
    }
    const std::vector<SportRod>& rods() const { return rods_; }
    const SportRod* rod(uint64_t item_id) const {
        for (const auto& rod : rods_)
            if (rod.item_id == item_id) return &rod;
        return nullptr;
    }
    const std::vector<SportChum>& chum() const { return chum_; }
    const SportChum* chum(uint64_t item_id) const {
        for (const auto& chum : chum_)
            if (chum.item_id == item_id) return &chum;
        return nullptr;
    }

    // ---- grounds ----
    const std::vector<SportGroundDefinition>& grounds() const { return grounds_; }
    const std::vector<SportPopulationArea>& areas() const { return areas_; }
    uint8_t tracking_variant() const { return tracking_variant_; }
    uint64_t map_icon() const { return map_icon_; }
    uint64_t map_icon_type() const { return map_icon_type_; }

    // ---- callouts ----
    const std::string& callout_table() const { return callout_table_; }
    const SportCallout& catch_callout() const { return catch_callout_; }
    const SportCallout& critical_callout() const { return critical_callout_; }
    const SportCallout& escaped_callout() const { return escaped_callout_; }
    const SportCallout& ending_callout() const { return ending_callout_; }
    const SportCallout& error_despawn_callout() const { return error_despawn_callout_; }
    SportCallout hooked_callout(SportFishSize fish) const {
        return SportCallout{size(fish).hooked_callout, default_category_, default_type_};
    }
    uint8_t point_size() const { return point_size_; }
    const std::string& lure_lost_namespace() const { return lure_lost_namespace_; }
    const std::string& lure_lost_key() const { return lure_lost_key_; }
    const std::string& lure_kept_key() const { return lure_kept_key_; }
    const std::string& no_bite_key() const { return no_bite_key_; }

    int64_t hook_xp() const { return hook_xp_; }
    int64_t catch_xp() const { return catch_xp_; }
    const SportRules& rules() const { return rules_; }
    const SportTiming& timing() const { return timing_; }

    // ---- the sale ----
    uint64_t vendor_def() const { return vendor_def_; }
    uint64_t money_tier() const { return money_tier_; }

private:
    SportAbility cast_, chum_ability_, release_;
    std::vector<SportAbility> counters_, fish_abilities_;
    std::vector<uint64_t> fish_records_to_load_;
    std::vector<std::string> player_records_to_load_;
    SportMontage hooked_montage_;
    std::vector<SportProblem> problems_;
    std::map<std::string, SportHit> hits_;
    std::map<std::string, uint64_t> damage_;
    std::map<std::string, SportEffect> effects_;
    std::map<std::string, uint64_t> stats_;
    uint64_t leveling_type_ = 0;
    uint64_t sport_fish_alignment_ = 0, sport_fisher_alignment_ = 0, instigator_alignment_ = 0;
    std::array<SportSize, 3> sizes_{};
    std::vector<SportSpecies> species_;
    std::vector<SportLure> lures_;
    std::vector<SportRod> rods_;
    std::vector<SportChum> chum_;
    std::vector<SportGroundDefinition> grounds_;
    std::vector<SportPopulationArea> areas_;
    uint8_t tracking_variant_ = 3;
    uint64_t map_icon_ = 0, map_icon_type_ = 0;
    std::string callout_table_;
    SportCallout catch_callout_, critical_callout_, escaped_callout_, ending_callout_, error_despawn_callout_;
    uint8_t default_category_ = 124, default_type_ = 1, point_size_ = 32;
    std::string lure_lost_namespace_, lure_lost_key_, lure_kept_key_;
    std::string no_bite_key_;
    int64_t hook_xp_ = 75, catch_xp_ = 125;
    SportRules rules_;
    SportTiming timing_;
    uint64_t vendor_def_ = 0, money_tier_ = 0;
};

}  // namespace aoc::world::fishing
