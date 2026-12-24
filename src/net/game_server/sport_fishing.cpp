// Out-of-line GameServer members split from sport_fishing.inl (#35 phase B).
#include "net/game_server/game_server.h"   // first: winsock order on Windows
#include "items/item_rarity.h"
#include "world/city_node_catalog.h"
#include "world/fishing/sport_spawns.h"
#include "world/fishing/sport_water.h"
#include "world/water_ground.h"

namespace {

/// world/fishing/sport_water.h's rule for the fish of a ground of `water`, the ground under it the landscape's or a
/// node town's own (world/water_ground.h; none for a fish under the landscape). The fish keeps off the floor by the
/// depth it surfaces at under its water (design/sport-fishing.json rules fish_spawn_z_offset_cm).
std::array<double, 3> keep_fish_in_water(const aoc::world::WaterVolumes* water_volumes, const aoc::world::TerrainHeights& terrain,
                                         const aoc::world::NodePlatforms& platforms, aoc::world::fishing::SportWater water,
                                         const aoc::world::fishing::SportFishingCatalog& catalog,
                                         const aoc::world::fishing::SportFish& fish, const std::array<double, 3>& from,
                                         const std::array<double, 3>& candidate, double max_dive_depth_cm = 0.0) {
    const auto ground = aoc::world::water_ground_for(&terrain, &platforms, candidate[0], candidate[1], fish.surface_z);
    return aoc::world::fishing::sport_keep_in_water(water_volumes, ground ? &*ground : nullptr, water, from, candidate,
                                                    fish.surface_z, -catalog.rules().fish_spawn_z_offset,
                                                    max_dive_depth_cm);
}

/// Terrain + node-platform floor callback for sport-fishing ground water/depth validation when terrain is loaded.
std::optional<aoc::world::WaterGroundAt> sport_water_ground(const aoc::world::TerrainHeights& terrain,
                                                            const aoc::world::NodePlatforms& platforms) {
    if (terrain.empty()) return std::nullopt;
    return aoc::world::WaterGroundAt([&terrain, &platforms](double x, double y) -> std::optional<double> {
        return aoc::world::water_floor_at(terrain, &platforms, x, y);
    });
}

/// Resolves a named Verra city node to its finite 2D world coordinates (cm) for `"node:<name>"` bounds anchors.
std::optional<std::array<double, 2>> sport_lookup_city_node(const aoc::world::CityNodeCatalog& nodes,
                                                            std::string_view name) {
    const auto match = nodes.matching("Verra_World_Master", std::string(name));
    if (!match.found) return std::nullopt;
    const double x = match.found->location[0];
    const double y = match.found->location[1];
    if (!std::isfinite(x) || !std::isfinite(y)) return std::nullopt;
    return std::array<double, 2>{x, y};
}

/// Re-indexes a preserved hot-reload ground's area link, respawn timer, surface Z, circle membership, and grid cell
/// against its matched population area so live chummed grounds stay consistent after a config reload.
void sport_refit_kept_ground(aoc::world::fishing::SportGround& kept,
                             const aoc::world::fishing::SportPopulationArea& matched_area, size_t matched_index,
                             double matched_z) {
    namespace sf = aoc::world::fishing;
    kept.area_index = matched_index;
    kept.area_respawn_s = matched_area.respawn_s;
    kept.definition.center[2] = matched_z;
    if (matched_area.circles.empty()) {
        kept.circle_index = SIZE_MAX;
    } else {
        const bool use_grid = sf::sport_bounds_use_grid(matched_area);
        const double pad = use_grid ? matched_area.partition_length_cm * 0.75 : 0.0;
        const auto fits_circle = [&](size_t ci) {
            if (ci >= matched_area.circles.size()) return false;
            const auto& c = matched_area.circles[ci];
            return c.weight > 0 && sf::sport_distance_2d(c.center, kept.definition.center) <= c.extent_cm + pad;
        };
        if (!fits_circle(kept.circle_index)) {
            kept.circle_index = SIZE_MAX;
            for (size_t ci = 0; ci < matched_area.circles.size(); ++ci) {
                if (fits_circle(ci)) {
                    kept.circle_index = ci;
                    break;
                }
            }
        }
    }
    if (sf::sport_bounds_use_grid(matched_area)) {
        const auto bbox_min = sf::sport_area_bbox_min(matched_area);
        std::tie(kept.cell_x, kept.cell_y) = sf::sport_partition_cell(
            kept.definition.center[0], kept.definition.center[1], bbox_min, matched_area.partition_length_cm);
        kept.has_cell = true;
    } else {
        kept.has_cell = false;
        kept.cell_x = 0;
        kept.cell_y = 0;
    }
}

}  // namespace

const aoc::world::fishing::SportFishingCatalog* GameServer::sport_catalog() {
    if (!sport_catalog_tried_) {
        sport_catalog_tried_ = true;
        const auto path = config_.design_directory / "sport-fishing.json";
        try {
            auto loaded = aoc::world::fishing::SportFishingCatalog::load(path);
            if (loaded.empty()) {
                spdlog::warn("[SportFishing] {} is missing: every sport cast and chum is refused", path.string());
            } else {
                sport_catalog_.emplace(std::move(loaded));
                const auto& c = *sport_catalog_;
                spdlog::info("[SportFishing] {}: {} species, {} lures, {} rods, {} problems, {} grounds, VendorDef {:#x}",
                             path.string(), c.species().size(), c.lures().size(), c.rods().size(), c.problems().size(),
                             c.grounds().size(), c.vendor_def());
            }
        } catch (const std::exception& ex) {
            spdlog::error("[SportFishing] {} could not be read ({}): no sport fishing", path.string(), ex.what());
        }
    }
    return sport_catalog_ ? &*sport_catalog_ : nullptr;
}

const aoc::world::fishing::SportFishingSettings& GameServer::sport_settings() {
    const auto now = std::chrono::steady_clock::now();
    if (sport_settings_ && now < sport_settings_checked_ + std::chrono::seconds(2)) return *sport_settings_;
    sport_settings_checked_ = now;
    const auto path = aoc::util::resolve_runtime_directory("config") / "sport-fishing.json";
    std::error_code error;
    const auto written = std::filesystem::last_write_time(path, error);
    const auto stamp = error ? std::nullopt : std::optional<std::filesystem::file_time_type>(written);
    if (sport_settings_ && stamp == sport_settings_written_) return *sport_settings_;
    sport_settings_written_ = stamp;
    std::vector<std::string> warnings;
    bool missing = false;
    try {
        sport_settings_ = aoc::world::fishing::SportFishingSettings::load(path, &warnings, &missing);
    } catch (const std::exception& ex) {
        spdlog::warn("[SportFishing] {} could not be read ({}); {}", path.string(), ex.what(),
                     sport_settings_ ? "the switches read before stay" : "the defaults apply");
        if (!sport_settings_) sport_settings_.emplace();
        return *sport_settings_;
    }
    for (const auto& warning : warnings) spdlog::warn("[SportFishing] {}: {}", path.string(), warning);
    const auto& s = *sport_settings_;
    spdlog::info("[SportFishing] Switches{}: enabled {}, salt {}, fresh {}, extra areas {}, chum {}, ticks {}, root motion {}, "
                 "execute {} ({:.3f}, {} turns), escape at {}, keep lure {}, crate roll {}", missing ? " (no file: defaults)" : "",
                 s.enabled, s.saltwater, s.freshwater, s.extra_population_areas.size(), s.require_chum, s.tick_source, s.root_motion, s.execute,
                 s.execute_threshold, s.execute_after_turns, s.escape_strain_limit, s.keep_lure, s.crate_roll);
    sport_grounds_built_ = false;   // a water switched on or off changes the grounds
    return *sport_settings_;
}

void GameServer::sport_mark_grounds_dirty() {
    ++sport_grounds_version_;
    for (auto& [key, cs] : clients_) {
        cs.sport_fishing.next_tracking_at = 0;
        cs.sport_fishing.ground_actors_next_at = 0;
    }
}

void GameServer::sport_release_ground_actor(const aoc::world::fishing::SportGuid& guid) {
    for (const auto& [key, cs] : clients_)
        if (cs.sport_fishing.ground_views.count(guid)) return;
    if (sport_ground_actor_ids_.erase(guid))
        native_pc_allocator_.release_player_block(
            fmt::format("sportground:{:08x}{:08x}{:08x}{:08x}", guid[0], guid[1], guid[2], guid[3]));
}

bool GameServer::sport_ground_in_flight(size_t ground) const {
    return std::any_of(sport_chum_throws_.begin(), sport_chum_throws_.end(),
                       [ground](const SportChumThrow& t) { return t.ground == ground; });
}

void GameServer::sport_build_grounds() {
    namespace sf = aoc::world::fishing;
    if (sport_grounds_built_) return;
    sport_grounds_built_ = true;
    const auto* catalog = sport_catalog();
    if (!catalog) return;
    const auto& settings = sport_settings();
    const double now = sport_now();
    const auto* water = water_volumes();
    const sf::SportNodeLookup sport_node_lookup = [this](std::string_view name) {
        return sport_lookup_city_node(city_node_catalog(), name);
    };
    std::vector<std::string> skipped_extra_messages;
    const auto areas = sf::sport_effective_areas(*catalog, settings, &skipped_extra_messages, water, &sport_node_lookup);
    for (const auto& message : skipped_extra_messages) {
        spdlog::warn("[SportFishing] {}", message);
    }
    const auto water_ground = sport_water_ground(terrain(), node_platforms());
    const auto* ground_ptr = water_ground ? &*water_ground : nullptr;
    std::vector<sf::SportGround> built;
    if (!settings.inferred_grounds || catalog->areas().empty()) {
        size_t index = 0;
        for (const auto& definition : catalog->grounds()) {
            ++index;
            if (definition.water == sf::SportWater::Salt ? !settings.saltwater : !settings.freshwater) continue;
            if (!definition.observed && !settings.inferred_grounds) continue;
            sf::SportGround g;
            g.definition = definition;
            g.area_respawn_s = definition.water == sf::SportWater::Fresh ? 150.0 : 300.0;
            const auto salt = (static_cast<uint64_t>(index) << 48) ^
                              static_cast<uint64_t>(std::llround(definition.center[0])) ^
                              (static_cast<uint64_t>(std::llround(definition.center[1])) << 20);
            g.tracking_guid = sf::sport_ground_guid(definition.tracking_guid, salt);
            for (const auto& old : sport_grounds_) {
                if (old.tracking_guid == g.tracking_guid) {
                    g.chummed_until = old.chummed_until;
                    g.retired_at = old.retired_at;
                    g.chummed_by = old.chummed_by;
                    g.hooked = old.hooked;
                    break;
                }
            }
            built.push_back(std::move(g));
        }
    }
    if (!areas.empty()) {
        // Keep existing live grounds belonging to still-enabled population areas so config reloads do not drop chum.
        std::vector<int> kept_per_area(areas.size(), 0);
        for (const auto& old : sport_grounds_) {
            if (old.definition.set == "gm" || old.definition.observed || old.area_index == SIZE_MAX) continue;
            size_t matched = SIZE_MAX;
            double matched_z = old.definition.center[2];
            for (size_t ai = 0; ai < areas.size(); ++ai) {
                const auto& area = areas[ai];
                if (area.name != old.definition.set || area.water != old.definition.water) continue;
                if (area.water == sf::SportWater::Salt ? !settings.saltwater : !settings.freshwater) continue;
                if (kept_per_area[ai] >= area.max_spawns) continue;
                if (!sf::sport_point_in_area(area, old.definition.center)) continue;
                const bool is_bounds = area.circles.empty() && area.bounds.has_value();
                const bool use_surface_offset = is_bounds && !area.bounds->z.has_value();
                const double ref_z = (is_bounds && area.bounds->z) ? *area.bounds->z : old.definition.center[2];
                double valid_z = ref_z;
                if (!sf::sport_water_point_valid(water, area.water, old.definition.center[0], old.definition.center[1],
                                                 ref_z, valid_z, ground_ptr, area.min_depth_cm,
                                                 area.require_open_ocean, use_surface_offset,
                                                 area.min_shore_distance_cm, area.min_edge_distance_cm))
                    continue;
                matched = ai;
                matched_z = valid_z;
                break;
            }
            if (matched == SIZE_MAX) continue;
            auto kept = old;
            sport_refit_kept_ground(kept, areas[matched], matched, matched_z);
            built.push_back(std::move(kept));
            ++kept_per_area[matched];
        }
        for (size_t ai = 0; ai < areas.size(); ++ai) {
            const auto& area = areas[ai];
            if (area.water == sf::SportWater::Salt ? !settings.saltwater : !settings.freshwater) continue;
            const int low = std::max(0, area.min_spawns);
            const int high = std::max(low, area.max_spawns);
            const int target = high > low ? std::uniform_int_distribution<int>(low, high)(sport_dice_) : low;
            const double sep = sf::sport_min_separation_cm(area, settings);
            while (kept_per_area[ai] < target) {
                auto spawned = sf::sport_spawn_in_area(area, ai, built, now, water, sep, sport_dice_,
                                                       sport_ground_serial_, ground_ptr);
                if (!spawned) break;
                built.push_back(std::move(*spawned));
                ++kept_per_area[ai];
            }
        }
    }
    // A GM's grounds after the catalog's, so a catalog ground keeps its index while the switches stay.
    for (const auto& ground : sport_grounds_)
        if (ground.definition.set == "gm") built.push_back(ground);
    std::vector<sf::SportGuid> removed_guids;
    for (const auto& old : sport_grounds_) {
        const bool kept = std::any_of(built.begin(), built.end(),
                                      [&](const auto& g) { return g.tracking_guid == old.tracking_guid; });
        if (!kept) removed_guids.push_back(old.tracking_guid);
    }
    sport_reindex_grounds(built);
    sport_grounds_ = std::move(built);
    for (const auto& guid : removed_guids) sport_release_ground_actor(guid);
    size_t salt = 0, fresh = 0, observed = 0;
    for (const auto& ground : sport_grounds_) {
        (ground.definition.water == sf::SportWater::Salt ? salt : fresh) += 1;
        observed += ground.definition.observed ? 1 : 0;
    }
    const size_t catalog_areas = settings.inferred_grounds ? catalog->areas().size() : 0;
    const size_t extra_areas = areas.size() - catalog_areas;
    spdlog::info("[SportFishing] {} fishing grounds: {} saltwater, {} freshwater, {} observed ({} population areas: {} catalog, {} extra)",
                 sport_grounds_.size(), salt, fresh, observed, areas.size(), catalog_areas, extra_areas);
    sport_mark_grounds_dirty();
}

void GameServer::sport_reindex_grounds(const std::vector<aoc::world::fishing::SportGround>& built) {
    namespace sf = aoc::world::fishing;
    if (sport_grounds_.empty()) return;
    std::map<sf::SportGuid, size_t> now_at;
    for (size_t i = 0; i < built.size(); ++i) now_at.emplace(built[i].tracking_guid, i);
    const auto follow = [&](size_t old) -> size_t {
        if (old >= sport_grounds_.size()) return SIZE_MAX;
        const auto it = now_at.find(sport_grounds_[old].tracking_guid);
        return it == now_at.end() ? SIZE_MAX : it->second;
    };
    size_t moved = 0;
    for (auto& [key, session] : sport_sessions_) {
        const auto before = session.ground;
        session.ground = follow(session.ground);
        moved += before != session.ground && before != SIZE_MAX ? 1 : 0;
    }
    for (auto& chum : sport_chum_throws_) chum.ground = follow(chum.ground);
    for (auto& [key, cs] : clients_) {
        auto& conn = cs.sport_fishing;
        std::map<size_t, uint32_t> tracked;
        std::map<size_t, double> chum;
        size_t gone = SIZE_MAX;
        for (const auto& [old, item] : conn.tracked) {
            size_t now = follow(old);
            if (now == SIZE_MAX) now = gone--;   // listed, but no longer a ground: deleted at the next listing
            tracked[now] = item;
            if (const auto sent = conn.tracked_chum.find(old); sent != conn.tracked_chum.end()) chum[now] = sent->second;
        }
        conn.tracked = std::move(tracked);
        conn.tracked_chum = std::move(chum);
    }
    if (moved) spdlog::info("[SportFishing] The grounds were rebuilt: {} session(s) follow theirs", moved);
}

double GameServer::sport_now() const { return synchronized_seconds(); }

double GameServer::sport_uniform() { return std::uniform_real_distribution<double>(0.0, 1.0)(sport_dice_); }

double GameServer::sport_normal() { return std::normal_distribution<double>(0.0, 1.0)(sport_dice_); }

float GameServer::sport_timestamp() const { return static_cast<float>(elapsed_seconds()); }

std::optional<size_t> GameServer::sport_ground_at(const std::array<double, 3>& at,
                                      std::optional<aoc::world::fishing::SportWater> water,
                                      double slack_cm) {
    sport_build_grounds();
    const auto& settings = sport_settings();
    const double now = sport_now();
    std::optional<size_t> best;
    double nearest = 0;
    for (size_t i = 0; i < sport_grounds_.size(); ++i) {
        const auto& ground = sport_grounds_[i];
        if (ground.expired(now)) continue;
        if (water && ground.definition.water != *water) continue;
        const double radius = settings.radius_for(ground.definition.water) + slack_cm;
        const double distance = aoc::world::fishing::sport_distance_2d(ground.definition.center, at);
        if (distance > radius || (best && distance >= nearest)) continue;
        best = i;
        nearest = distance;
    }
    return best;
}

std::string GameServer::sport_ground_label(size_t index) const {
    if (index >= sport_grounds_.size()) return "no ground";
    const auto& g = sport_grounds_[index];
    return fmt::format("{:08x}-{:08x} ({:.0f}, {:.0f}, {}{})", g.tracking_guid[0], g.tracking_guid[1],
                       g.definition.center[0], g.definition.center[1],
                       aoc::world::fishing::sport_water_name(g.definition.water),
                       g.definition.set.empty() ? std::string{} : ", " + g.definition.set);
}

bool GameServer::sport_fishing_owns(uint64_t ability_id) {
    const auto* catalog = sport_catalog();
    return catalog && catalog->owns(ability_id);
}

std::vector<uint64_t> GameServer::sport_fishing_records_to_load() {
    std::vector<uint64_t> out;
    const auto* catalog = sport_catalog();
    if (!catalog || !sport_settings().enabled || !sport_settings().grant_records_to_load) return out;
    for (const auto& name : catalog->player_records_to_load())
        if (const auto* definition = ability_catalog().find_by_name(name)) out.push_back(definition->id);
    return out;
}

std::vector<uint64_t> GameServer::with_sport_fishing_known(std::vector<uint64_t> known) {
    const auto* catalog = sport_catalog();
    if (!catalog || !sport_settings().enabled || !sport_settings().counters_known) return known;
    return aoc::world::fishing::sport_known_abilities(std::move(known), *catalog);
}

bool GameServer::sport_fishing_in_combat(const std::string& client_key) {
    const auto it = sport_sessions_.find(client_key);
    if (it == sport_sessions_.end() || !sport_settings().player_in_combat) return false;
    const auto& s = it->second;
    return s.fought && (s.fish_on_line() || sport_now() < s.fight_over_at);
}

std::optional<bool> GameServer::sport_fishing_requirement(const std::string& client_key, const aoc::world::CharacterSnapshot& state,
                                              const aoc::abilities::AbilityDefinition& definition,
                                              uint64_t item_id) {
    const auto* catalog = sport_catalog();
    if (!catalog || definition.id != catalog->chum_ability().id) return std::nullopt;
    const auto refuse = [&](const std::string& why) {
        spdlog::info("[SportFishing] {} cannot throw chum: {}", state.identity.name, why);
        return std::optional<bool>(false);
    };
    const auto& settings = sport_settings();
    if (!settings.enabled) return refuse("sport fishing is switched off (config/sport-fishing.json enabled)");
    if (const auto it = sport_sessions_.find(client_key); it != sport_sessions_.end() && it->second.fish_on_line())
        return refuse("a fish is on the line");
    const auto client = clients_.find(client_key);
    if (!client || !client->position_current) return refuse("where the player stands is not known");
    sport_build_grounds();
    const double now = sport_now();
    const auto& pos = *client->position_current;
    // Retail !IsWithinActiveFishingGround (protocol-ref) checks every overlapping ground, not only the nearest one.
    for (size_t i = 0; i < sport_grounds_.size(); ++i) {
        const auto& g = sport_grounds_[i];
        if (g.expired(now)) continue;
        if (aoc::world::fishing::sport_distance_2d(g.definition.center, pos) <= settings.radius_for(g.definition.water) &&
            g.active(now))
            return refuse("the ground " + sport_ground_label(i) + " is chummed already");
    }
    std::optional<aoc::world::fishing::SportWater> water;
    if (item_id)
        if (const auto* chum = catalog->chum(item_id)) water = chum->water;
    const auto ground = sport_ground_at(pos, water);
    if (!ground)
        return refuse(water ? std::string("not within a ") + std::string(aoc::world::fishing::sport_water_name(*water)) +
                                  " fishing ground"
                            : std::string("not within a fishing ground"));
    if (sport_grounds_[*ground].active(now))
        return refuse("the ground " + sport_ground_label(*ground) + " is chummed already");
    if (sport_ground_in_flight(*ground))
        return refuse("chum is already in flight to " + sport_ground_label(*ground));
    return true;
}

void GameServer::sport_fishing_chum_thrown(ClientState& cs, const std::string& client_key, const aoc::world::CharacterSnapshot& state,
                               uint64_t ability_id, uint64_t item_id) {
    const auto* catalog = sport_catalog();
    if (!catalog || ability_id != catalog->chum_ability().id || !cs.position_current) return;
    const auto* chum = catalog->chum(item_id);
    const auto water = chum ? std::optional<aoc::world::fishing::SportWater>(chum->water) : std::nullopt;
    const auto ground = sport_ground_at(*cs.position_current, water);
    const double now = sport_now();
    if (!ground || sport_grounds_[*ground].active(now) || sport_grounds_[*ground].expired(now) ||
        sport_ground_in_flight(*ground)) {
        spdlog::info("[SportFishing] {}'s {} lands in no unchummed {} ground; nothing is chummed",
                     state.identity.name, item_display_name(item_id),
                     water ? aoc::world::fishing::sport_water_name(*water) : std::string_view("fishing"));
        return;
    }
    sport_chum_throws_.push_back({now + catalog->timing().chum_cast, *ground, state.identity.name, client_key});
    spdlog::info("[SportFishing] {} throws {} into {}; it is chummed in {:.1f} s ({})", state.identity.name,
                 item_display_name(item_id), sport_ground_label(*ground), catalog->timing().chum_cast, client_key);
}

void GameServer::sport_fishing_hit_request(ClientState& cs, const std::string& client_key, uint64_t hit_guid) {
    const auto* catalog = sport_catalog();
    const auto it = sport_sessions_.find(client_key);
    if (!catalog || it == sport_sessions_.end() || !sport_settings().client_ticks()) return;
    auto& s = it->second;
    if (!s.fish_on_line() || !s.counter_active()) return;
    if (hit_guid == catalog->hit("FISH_Hit_ProblemFailed") || hit_guid == catalog->hit("FISH_Hit_IsFishing")) return;
    const auto state = character_states_.snapshot(client_key);
    if (!state) return;
    ++s.ticks_done;
    sport_counter_tick(cs, client_key, *state, s);
}

void GameServer::sport_fishing_held_cancel(ClientState& cs, const std::string& client_key,
                               std::optional<int32_t> instance) {
    (void)cs;
    const auto it = sport_sessions_.find(client_key);
    if (it == sport_sessions_.end() || !it->second.counter_id) return;
    auto& s = it->second;
    if (instance && *instance != s.counter_instance) {
        spdlog::debug("[SportFishing] {}: a held cancel of instance {} is not the counter's ({}); it runs on", s.who,
                      *instance, s.counter_instance);
        return;
    }
    spdlog::debug("[SportFishing] {} lets go of the counter after {} tick(s)", s.who, s.ticks_done);
    ++s.counter_serial;   // its scheduled ticks find a newer serial and do nothing
    s.counter_problem = -1;
}

void GameServer::sport_fishing_disconnect(const std::string& client_key) {
    const auto it = sport_sessions_.find(client_key);
    if (it != sport_sessions_.end()) {
        auto& s = it->second;
        if (s.fish) {
            const auto client = clients_.find(client_key);
            sport_release_fish(client, client_key, *s.fish, "disconnect");
        }
        // The lure of a hooked fish was taken and stored at the hook (sport_take_lure): nothing here gives it back.
        spdlog::info("[SportFishing] {}'s session ends with the connection ({}){}", s.who, client_key,
                     s.fish && !s.lure_said.empty() ? "; " + s.lure_said : std::string{});
        sport_sessions_.erase(it);
    }
    std::erase_if(sport_chum_throws_, [&](const SportChumThrow& t) { return t.client_key == client_key; });
    sport_crate_sales_.erase(client_key);
    sport_callout_removals_.erase(client_key);
    sport_deliveries_.erase(client_key);
    for (auto it = sport_ground_deliveries_.begin(); it != sport_ground_deliveries_.end();)
        it = it->first.first == client_key ? sport_ground_deliveries_.erase(it) : std::next(it);
    for (auto& [actor, corpse] : sport_corpses_)
        if (corpse.client_key == client_key) corpse.close_at = sport_now();
}

std::vector<aoc::protocol::emit::ActionbarSlot> GameServer::sport_fishing_bar_default(ClientState& cs,
                                                                          std::vector<aoc::protocol::emit::ActionbarSlot> bar) {
    namespace sf = aoc::world::fishing;
    const auto* catalog = sport_catalog();
    if (!catalog) return bar;
    const auto fishing = sf::sport_fishing_bar(*catalog);
    if (!sport_settings().enabled || !sport_settings().fishing_bar) return sf::sport_without_fishing_bar(std::move(bar), fishing);
    if (sport_settings().fishing_bar_on_hook()) {
        cs.sport_fishing.fishing_bar_sent = sf::sport_fishing_bar_missing(bar, fishing).empty();
        return bar;
    }
    cs.sport_fishing.fishing_bar_sent = true;
    return sf::sport_with_fishing_bar(std::move(bar), fishing);
}

void GameServer::sport_fishing_hook_bar(ClientState& cs, const std::string& client_key, const aoc::world::CharacterSnapshot& state) {
    namespace sf = aoc::world::fishing;
    namespace emit = aoc::protocol::emit;
    const auto* catalog = sport_catalog();
    const auto& settings = sport_settings();
    if (!catalog || !settings.enabled || !settings.fishing_bar || !settings.fishing_bar_on_hook()) return;
    const auto fishing = sf::sport_fishing_bar(*catalog);
    auto& bar = stored_.bar(state.identity.id);
    const auto missing = sf::sport_fishing_bar_missing(bar, fishing);
    if (!missing.empty()) {
        auto filled = sf::sport_with_fishing_bar(bar, fishing);
        if (filled.size() > emit::ActionbarCodec::kMaxSlots) {
            spdlog::warn("[SportFishing] The bar of {} holds {} slots; bank {}'s counters are sent, not kept", state.identity.name,
                         bar.size(), static_cast<unsigned>(emit::ActionbarCodec::kFishingBar));
        } else {
            bar = std::move(filled);
            stored_.save_actionbar(state.identity.id);
            spdlog::info("[SportFishing] {} keeps the fishing bar from the hook on (bank {}, {} counter slot(s) stored)",
                         state.identity.name, static_cast<unsigned>(emit::ActionbarCodec::kFishingBar), missing.size());
        }
    }
    if (missing.empty() && cs.sport_fishing.fishing_bar_sent) return;
    sport_fishing_send_bar(cs, client_key, "the hook");
}

bool GameServer::sport_fishing_send_bar(ClientState& cs, const std::string& client_key, const char* why) {
    namespace emit = aoc::protocol::emit;
    const auto* catalog = sport_catalog();
    if (!catalog || !sport_settings().enabled || !sport_settings().fishing_bar) return false;
    std::vector<emit::ActionbarSlot> stored;
    if (const auto state = character_states_.snapshot(client_key)) stored = stored_.bar(state->identity.id);
    const auto slots = aoc::world::fishing::sport_fishing_bar_free(stored, aoc::world::fishing::sport_fishing_bar(*catalog));
    cs.sport_fishing.fishing_bar_sent = true;
    if (slots.empty()) return true;
    if (!send_controller_rpc(cs, cs.addr, client_key, kClientReceiveActionbar, emit::ActionbarCodec::slot_payload(slots))) {
        spdlog::warn("[SportFishing] The fishing bar could not be sent to {} ({})", client_key, why);
        cs.sport_fishing.fishing_bar_sent = false;
        return false;
    }
    spdlog::info("[SportFishing] The fishing bar (bank {}, {} counter slot(s)) sent to {} ({})",
                 static_cast<unsigned>(emit::ActionbarCodec::kFishingBar), slots.size(), client_key, why);
    return true;
}

std::optional<std::string> GameServer::sport_fishing_afk_press(ClientState& cs, const std::string& client_key) {
    namespace sf = aoc::world::fishing;
    const auto it = sport_sessions_.find(client_key);
    if (it == sport_sessions_.end() || !sport_catalog()) return std::nullopt;
    auto& s = it->second;
    switch (sf::sport_afk_press(sport_settings(), s.phase)) {
    case sf::SportAfkPress::Allow: return std::nullopt;
    case sf::SportAfkPress::EndCast:
        // Replaced: its item deleted, as retail deletes a DefaultGroup use the next one replaces (pkt19666).
        end_ability(cs, cs.addr, client_key, sport_catalog()->cast().id);
        s.cast_item.reset();
        s.cast_item_id = 0;
        sport_end_cast(cs, client_key, s, "Cast Fishing Pole replaces it", /*cancel=*/true);
        return std::nullopt;
    case sf::SportAfkPress::Refuse:
        return std::string("a sport fish is on the line (") + sf::sport_phase_name(s.phase) + ")";
    }
    return std::nullopt;
}

void GameServer::sport_fishing_gear_changed(ClientState& cs, const std::string& client_key, const aoc::items::InventorySnapshot& before,
                                const aoc::items::InventorySnapshot& after) {
    namespace sf = aoc::world::fishing;
    using aoc::items::EquipSlot;
    const auto it = sport_sessions_.find(client_key);
    if (it == sport_sessions_.end() || !it->second.active() || !sport_catalog()) return;
    auto& s = it->second;
    const auto worn = [](const aoc::items::InventorySnapshot& inventory, EquipSlot slot) {
        const auto found = inventory.equipment.find(slot);
        return found == inventory.equipment.end() ? std::string{} : found->second.id;
    };
    // Only a change this move made: a session whose gear was already off (the hook roll's to end) is not new news.
    const bool rod_moved = worn(before, EquipSlot::FishingRod) != worn(after, EquipSlot::FishingRod);
    const bool lure_moved = worn(before, EquipSlot::FishingLure) != worn(after, EquipSlot::FishingLure);
    if (!rod_moved && !lure_moved) return;
    const auto rod_after = after.equipment.find(EquipSlot::FishingRod);
    const auto rod_change = sf::sport_rod_change(
        s.rod_instance, worn(after, EquipSlot::FishingRod),
        rod_after != after.equipment.end() && rod_after->second.creation ? std::optional<float>(rod_after->second.creation->durability)
                                                                         : std::nullopt);
    if (rod_moved && rod_change == sf::SportRodChange::Swapped) {
        // Another whole rod: retail reads only the slot's durability (sport_rod_change), so the session fishes on and takes it
        // as its own -- the hook roll's check and the catch's wear follow it. Power stays the cast's (INFERRED: when retail
        // reads the rod's Sport Power is not known).
        spdlog::info("[SportFishing] {}: the rod was changed while {} ({:#x} -> {:#x}); the session fishes on with it", s.who,
                     sf::sport_phase_name(s.phase), s.rod_item, rod_after->second.variant.item_id);
        s.rod_instance = rod_after->second.id;
        s.rod_item = rod_after->second.variant.item_id;
    }
    const bool rod_gone = rod_moved && rod_change == sf::SportRodChange::Gone;
    const bool lure_gone = lure_moved && worn(after, EquipSlot::FishingLure) != s.lure_instance;
    const std::string why = rod_gone ? (worn(after, EquipSlot::FishingRod).empty() ? "the rod was taken off" : "the rod was changed for a broken one")
                                     : (worn(after, EquipSlot::FishingLure).empty() ? "the lure was taken off" : "the lure was changed");
    switch (sf::sport_unequip(sport_settings(), s.phase, rod_gone, lure_gone)) {
    case sf::SportUnequip::None:
        if (rod_gone || lure_gone)
            spdlog::info("[SportFishing] {}: {} while {} (end_on_unequip {}): the session runs on", s.who, why,
                         sf::sport_phase_name(s.phase), sport_settings().end_on_unequip);
        return;
    case sf::SportUnequip::EndCast: return sport_end_cast(cs, client_key, s, why, /*cancel=*/true);
    case sf::SportUnequip::Escape: return sport_escape(cs, client_key, s, why);
    }
}

aoc::world::fishing::SportNetRef GameServer::sport_pawn_ref(const std::string& client_key) {
    const auto pawn = pawn_reference(client_key);
    return {pawn.object_id, pawn.server_id, pawn.randomizer};
}

bool GameServer::sport_pawn_rep(ClientState& cs, const std::string& client_key, uint64_t component,
                    const aoc::protocol::emit::BunchWriter& stream, const char* what) {
    const auto block = aoc::world::fishing::SportWire::rep_block({component, 0, 0}, stream);
    if (send_pawn_blocks(cs, cs.addr, client_key, block)) return true;
    spdlog::warn("[SportFishing] {} could not be sent to {}", what, client_key);
    return false;
}

bool GameServer::sport_player_info(ClientState& cs, const std::string& client_key, const aoc::protocol::emit::BunchWriter& stream,
                       const char* what) {
    return sport_pawn_rep(cs, client_key, allocate_player_block(client_key).base + 21, stream, what);
}

bool GameServer::sport_player_combat(ClientState& cs, const std::string& client_key, const aoc::protocol::emit::BunchWriter& stream,
                         const char* what) {
    return sport_pawn_rep(cs, client_key, allocate_player_block(client_key).base + 22, stream, what);
}

bool GameServer::sport_owner_info(ClientState& cs, const std::string& client_key, const aoc::protocol::emit::BunchWriter& stream,
                      const char* what) {
    return sport_pawn_rep(cs, client_key, owner_info_guid(client_key), stream, what);
}

bool GameServer::sport_callout(ClientState& cs, const std::string& client_key, const aoc::world::fishing::SportCallout& callout) {
    const auto* catalog = sport_catalog();
    if (!catalog || callout.key.empty()) return false;
    const auto parameters = aoc::world::fishing::SportWire::localized_callout(
        catalog->callout_table(), callout.key, callout.category, callout.type, catalog->point_size());
    const bool sent = send_controller_rpc(cs, cs.addr, client_key, aoc::world::fishing::SportWire::kAddLocalizedCallout,
                                          parameters).has_value();
    if (!sent) spdlog::warn("[SportFishing] The callout {} could not be sent to {}", callout.key, client_key);
    return sent;
}

aoc::protocol::emit::ObjectReference GameServer::sport_montage(ClientState& cs, const std::string& client_key,
                                                   const aoc::world::fishing::SportMontage& montage) {
    if (!montage.exportable()) return {};
    return montage_reference(cs, cs.addr, client_key, aoc::abilities::CastSectionCatalog::Montage{montage.name, montage.path});
}

aoc::world::fishing::SportNetRef GameServer::sport_montage_ref(ClientState& cs, const std::string& client_key,
                                                   const aoc::world::fishing::SportMontage& montage) {
    const auto reference = sport_montage(cs, client_key, montage);
    return {reference.object_id, reference.server_id, reference.randomizer};
}

uint32_t GameServer::sport_confirm_player(ClientState& cs, const std::string& client_key, aoc::protocol::emit::ActiveAbility& ability,
                                          const std::string& name, const aoc::world::fishing::SportMontage& shown) {
    namespace emit = aoc::protocol::emit;
    if (!cs.ability_sync) return 0;
    end_ability(cs, cs.addr, client_key, ability.ability_id);
    ability.server_instance_id = ++cs.ability_item_id;
    ability.animation_counter = ++cs.animation_counter;
    ability.instigator = pawn_reference(client_key);
    const uint32_t item = cs.ability_item_id;
    const uint32_t key = ++cs.ability_array_key;
    try {
        const auto block = emit::ActiveAbilityCodec::active_ability(ability_component_guid(client_key), key, item, ability);
        if (!send_reliable_blocks(cs, cs.addr, client_key, kPawnChannel, block)) {
            spdlog::warn("[SportFishing] The confirmation of {:#x} could not be sent to {}", ability.ability_id, client_key);
            return 0;
        }
    } catch (const std::exception& ex) {
        spdlog::warn("[SportFishing] The confirmation of {:#x} was not built: {}", ability.ability_id, ex.what());
        return 0;
    }
    cs.active_ability_items[ability.ability_id] = item;
    // The players watching the angler see the cast and the counters as any ability use (docs/remote-players.md
    // "Casts"; Cast Fishing Pole's start, fishing.cpp). Without it they saw no animation and no line (#1775).
    if (!ability.montage.empty()) {
        const aoc::abilities::CastSectionCatalog::Montage montage{shown.name, shown.path};
        remote_players_.cast_started(clients_, cs.char_id, name, 0, ability, 0, &montage);
    }
    return item;
}

void GameServer::sport_update_player_item(ClientState& cs, const std::string& client_key, uint32_t item,
                              aoc::protocol::emit::ActiveAbility& ability, const char* what) {
    namespace emit = aoc::protocol::emit;
    if (!cs.ability_sync || !item) return;
    const auto entry = cs.active_ability_items.find(ability.ability_id);
    if (entry == cs.active_ability_items.end() || entry->second != item) return;   // replaced since
    ability.animation_counter = ++cs.animation_counter;
    try {
        const auto block = emit::ActiveAbilityCodec::active_ability(ability_component_guid(client_key),
                                                                    ++cs.ability_array_key, item, ability);
        if (!send_reliable_blocks(cs, cs.addr, client_key, kPawnChannel, block))
            spdlog::warn("[SportFishing] {} could not be sent to {}", what, client_key);
    } catch (const std::exception& ex) {
        spdlog::warn("[SportFishing] {} was not built: {}", what, ex.what());
    }
    if (ability.montage.empty()) remote_players_.cast_ended(clients_, cs.char_id, ability.ability_id, item);
}

bool GameServer::sport_fish_blocks(ClientState& cs, const std::string& client_key, const aoc::world::fishing::SportFish& fish,
                       const aoc::protocol::emit::BunchWriter& blocks, const char* what) {
    if (!fish.opened || !fish.channel) return false;
    sport_watchers_send(fish, blocks, /*reliable=*/true, what);
    if (send_reliable_blocks(cs, cs.addr, client_key, fish.channel, blocks)) return true;
    spdlog::warn("[SportFishing] {} could not be sent to {} on ch {}", what, client_key, fish.channel);
    return false;
}

bool GameServer::sport_fish_actor(ClientState& cs, const std::string& client_key, const aoc::world::fishing::SportFish& fish,
                      const aoc::protocol::emit::BunchWriter& stream, const char* what, bool reliable) {
    namespace sf = aoc::world::fishing;
    if (!fish.opened || !fish.channel) return false;
    const auto block = sf::SportWire::actor_block(stream);
    if (!reliable) {
        sport_watchers_send(fish, block, /*reliable=*/false, what);
        return send_unreliable_block(cs, cs.addr, client_key, fish.channel, block);
    }
    return sport_fish_blocks(cs, client_key, fish, block, what);
}

aoc::protocol::emit::ActorMovement GameServer::sport_movement(const aoc::world::fishing::SportFish& fish,
                                                  const std::array<double, 3>& velocity) const {
    aoc::protocol::emit::ActorMovement movement;
    movement.x = fish.position[0];
    movement.y = fish.position[1];
    movement.z = fish.position[2];
    movement.yaw = fish.yaw;
    movement.vx = velocity[0];
    movement.vy = velocity[1];
    movement.vz = velocity[2];
    return movement;
}

bool GameServer::sport_fish_ability(ClientState& cs, const std::string& client_key, aoc::world::fishing::SportFish& fish,
                        aoc::protocol::emit::ActiveAbility item, bool replace, const char* what) {
    namespace sf = aoc::world::fishing;
    // Not open yet: nothing is sent and no key moves, so the client's count stays the open's.
    if (!fish.opened) return false;
    sf::SportWire::Delta delta;
    delta.key = ++fish.ability_key;
    delta.base = fish.ability_key - 1;
    if (replace || !fish.ability_item) {
        if (fish.ability_item) delta.deleted.push_back(fish.ability_item);
        ++fish.ability_item;
        item.server_instance_id = ++fish.ability_instance;
    } else if (fish.ability_last) {
        item.server_instance_id = fish.ability_last->server_instance_id;
    }
    item.animation_counter = ++fish.ability_counter;
    item.instigator = sf::SportWire::object(fish.actor);
    try {
        delta.changed.emplace_back(fish.ability_item, sf::SportWire::ability_item(item));
        fish.ability_last = item;
        return sport_fish_blocks(cs, client_key, fish,
                                 sf::SportWire::fields_block(sf::SportWire::at(fish.actor, sf::SportWire::kFishAbility),
                                                             sf::SportWire::ability_fields(nullptr, &delta)),
                                 what);
    } catch (const std::exception& ex) {
        spdlog::warn("[SportFishing] {} was not built: {}", what, ex.what());
        return false;
    }
}

bool GameServer::sport_fish_change(ClientState& cs, const std::string& client_key, aoc::world::fishing::SportFish& fish,
                       const SportFishChange& change, const char* what) {
    namespace sf = aoc::world::fishing;
    if (!fish.opened) return false;   // as sport_fish_ability: the open's state is what the client gets
    std::optional<sf::SportWire::Delta> stats, effects;
    if (change.health || change.gravity) {
        stats.emplace();
        stats->key = ++fish.stats_key;
        stats->base = fish.stats_key - 1;
        const auto* catalog = sport_catalog();
        if (change.health) stats->changed.emplace_back(4, sf::SportWire::stat_item(catalog->stat("Health"), *change.health));
        if (change.gravity)
            stats->changed.emplace_back(6, sf::SportWire::stat_item(catalog->stat("GravityScale"), *change.gravity));
    }
    sf::SportWire::Delta effect_delta;
    for (const auto& name : change.remove) {
        const auto it = fish.effects.find(name);
        if (it == fish.effects.end()) continue;
        effect_delta.deleted.push_back(it->second.item);
        fish.effects.erase(it);
    }
    for (const auto& [name, instance] : change.put) {
        auto standing = fish.effects.find(name);
        sf::SportFishEffect entry;
        if (standing != fish.effects.end() && instance.instance_id == standing->second.id) {
            entry = standing->second;   // stacked in place: the same item, the same EffectId
        } else {
            if (standing != fish.effects.end()) effect_delta.deleted.push_back(standing->second.item);
            entry.item = ++fish.next_effect_item;
            entry.id = instance.instance_id;
        }
        entry.instance = instance;
        fish.effects[name] = entry;
        effect_delta.changed.emplace_back(entry.item, sf::SportWire::effect_item(instance));
    }
    if (!effect_delta.deleted.empty() || !effect_delta.changed.empty()) {
        effect_delta.key = ++fish.effects_key;
        effect_delta.base = fish.effects_key - 1;
        effects = std::move(effect_delta);
    }
    if (!stats && !effects) return true;
    try {
        return sport_fish_blocks(cs, client_key, fish,
                                 sf::SportWire::fields_block(sf::SportWire::at(fish.actor, sf::SportWire::kFishStats),
                                                             sf::SportWire::stats_fields(stats ? &*stats : nullptr,
                                                                                         effects ? &*effects : nullptr)),
                                 what);
    } catch (const std::exception& ex) {
        spdlog::warn("[SportFishing] {} was not built: {}", what, ex.what());
        return false;
    }
}

aoc::protocol::emit::EffectInstance GameServer::sport_fish_effect(aoc::world::fishing::SportFish& fish, std::string_view name,
                                                      const aoc::world::fishing::SportGuid& instigator,
                                                      std::optional<float> duration, int32_t stacks) {
    aoc::protocol::emit::EffectInstance instance;
    const auto* effect = sport_catalog()->effect(name);
    instance.instance_id = fish.next_effect_id++;
    instance.record_id = effect ? effect->id : 0;
    instance.start_time = sport_now();
    instance.duration = duration ? *duration
                        : effect && !effect->infinite && effect->duration > 0 ? static_cast<float>(effect->duration)
                                                                              : aoc::protocol::emit::EffectInstanceCodec::kEndless;
    // Its end a whole second at or after the real one, as every other effect entry's
    // (EffectInstanceCodec::wire_start_time, fix/effect-expiry): the client's float end
    // would otherwise land early and hold the countdown at 1 s. Here and not in
    // SportWire::effect_item, which writes retail's captured starts as they are.
    instance.start_time =
        aoc::protocol::emit::EffectInstanceCodec::wire_start_time(instance.start_time, instance.duration);
    instance.tick_time = effect ? static_cast<float>(effect->tick) : 0.0f;
    instance.stacks = stacks;
    instance.instigator = instigator;
    instance.source = instigator;
    return instance;
}

void GameServer::sport_strain_change(aoc::world::fishing::SportFish& fish, SportFishChange& change) {
    const auto standing = fish.effects.find("FISH_Strain");
    if (fish.strain <= 0) {
        if (standing != fish.effects.end()) change.remove.push_back("FISH_Strain");
        return;
    }
    if (standing != fish.effects.end()) {
        auto instance = standing->second.instance;
        instance.stacks = fish.strain;
        change.put.emplace_back("FISH_Strain", instance);
    } else {
        change.put.emplace_back("FISH_Strain", sport_fish_effect(fish, "FISH_Strain", fish.character, std::nullopt, fish.strain));
    }
}

bool GameServer::sport_deliver_fish(ClientState& cs, const std::string& client_key, aoc::world::fishing::SportFish& fish,
                        aoc::net::PopulationDelivery& delivery) {
    if (fish.opened) return true;
    if (!deliver_open(cs, client_key, fish.channel, delivery)) return false;
    fish.opened = true;
    return true;
}

void GameServer::sport_open_fish_to_watchers(const ClientState& fisher, const aoc::world::fishing::SportFish& fish,
                                             aoc::world::fishing::SportWire::FishOpen open) {
    namespace sf = aoc::world::fishing;
    namespace emit = aoc::protocol::emit;
    if (!sport_settings().fish_to_watchers || fisher.char_id.empty()) return;
    // The fisher as the watchers know it: its body, one NetGUID on every view (RemotePlayers::body_of).
    const auto* body = remote_players_.body_of(fisher.char_id);
    const auto* catalog = sport_catalog();
    if (!body || !catalog) return;
    auto& watchers = sport_watchers_[fish.actor.ObjectId];
    for (auto& [key, cs] : clients_) {
        if (&cs == &fisher || cs.phase < ClientState::CONNECTED || cs.bot_blind() || cs.char_id == fisher.char_id) continue;
        // Only a connection whose open of the fisher is complete (RemotePlayers' own rule for a cast, send_cast).
        const auto view = cs.remote_player_views.find(body->ObjectId);
        if (view == cs.remote_player_views.end() || !view->second.opened) continue;
        // The fish's ability items name their montages by the server-wide ids montage_reference mints; this
        // connection is told them first, so every later block of the fish is the fisher's, bit for bit.
        for (const auto& ability : catalog->fish_abilities()) sport_montage(cs, key, ability.montage);
        for (const auto& problem : catalog->problems()) {
            sport_montage(cs, key, problem.montage);
            if (problem.slow_montage) sport_montage(cs, key, *problem.slow_montage);
        }
        const auto channel = acquire_channel(cs, fish.actor.ObjectId);
        if (!channel) continue;
        open.actor.fisher = *body;   // ActiveFisher and the CombatInfo's ActiveTargets
        SportWatcher watcher;
        watcher.channel = channel;
        try {
            emit::BunchWriter payload;
            const auto exports_end = sf::SportWire::fish_open_payload(open, payload);
            bool reopen = false;
            const auto sequence = next_open_sequence(cs, channel, reopen);
            watcher.delivery.fragments = aoc::net::NpcEmitter::open_fragments(payload, exports_end, channel, sequence);
            watcher.delivery.reopen = reopen;
        } catch (const std::exception& ex) {
            spdlog::warn("[SportFishing] The fish (actor {:#x}) could not be opened for watcher {}: {}",
                         fish.actor.ObjectId, key, ex.what());
            release_channel(cs, fish.actor.ObjectId);
            continue;
        }
        watcher.opened = deliver_open(cs, key, channel, watcher.delivery);
        spdlog::info("[SportFishing] The {} on {}'s line opens for watcher {} on ch {}{}",
                     fish.species ? fish.species->name : std::string("fish"), fisher.char_id, key, channel,
                     watcher.opened ? "" : " (the rest next tick)");
        watchers[key] = std::move(watcher);
    }
    if (watchers.empty()) sport_watchers_.erase(fish.actor.ObjectId);
}

void GameServer::sport_watchers_send(const aoc::world::fishing::SportFish& fish,
                                     const aoc::protocol::emit::BunchWriter& block, bool reliable, const char* what) {
    const auto found = sport_watchers_.find(fish.actor.ObjectId);
    if (found == sport_watchers_.end()) return;
    std::vector<std::string> lost;
    for (auto& [key, watcher] : found->second) {
        auto* cs = clients_.find(key);
        const bool same = cs && cs->population_channels.channel_of(fish.actor.ObjectId) == watcher.channel;
        if (!reliable) {   // a movement update missed is no harm: the next one says where the fish is
            if (same && watcher.opened) send_unreliable_block(*cs, cs->addr, key, watcher.channel, block);
            continue;
        }
        if (same && watcher.opened && send_reliable_blocks(*cs, cs->addr, key, watcher.channel, block)) continue;
        lost.push_back(key);
    }
    for (const auto& key : lost) sport_watchers_close(fish.actor.ObjectId, key, what);
}

void GameServer::sport_watchers_deliver(uint64_t fish_actor) {
    const auto found = sport_watchers_.find(fish_actor);
    if (found == sport_watchers_.end()) return;
    std::vector<std::string> gone;
    for (auto& [key, watcher] : found->second) {
        if (watcher.opened) continue;
        auto* cs = clients_.find(key);
        if (!cs || cs->population_channels.channel_of(fish_actor) != watcher.channel) { gone.push_back(key); continue; }
        watcher.opened = deliver_open(*cs, key, watcher.channel, watcher.delivery);
    }
    for (const auto& key : gone) sport_watchers_close(fish_actor, key, "the watcher is gone");
}

void GameServer::sport_watchers_close(uint64_t fish_actor, const std::string& key, const char* why) {
    const auto found = sport_watchers_.find(fish_actor);
    if (found == sport_watchers_.end()) return;
    auto& watchers = found->second;
    for (auto it = watchers.begin(); it != watchers.end();) {
        if (!key.empty() && it->first != key) { ++it; continue; }
        if (auto* cs = clients_.find(it->first); cs && cs->population_channels.channel_of(fish_actor) == it->second.channel) {
            send_channel_close(*cs, cs->addr, it->first, it->second.channel, CloseKept::Kept);
            release_channel(*cs, fish_actor);
        }
        spdlog::info("[SportFishing] The fish (actor {:#x}) closes for watcher {} ({})", fish_actor, it->first, why);
        it = watchers.erase(it);
    }
    if (watchers.empty()) sport_watchers_.erase(found);
}

void GameServer::sport_release_fish(ClientState* cs, const std::string& client_key, aoc::world::fishing::SportFish& fish,
                        const char* why) {
    sport_watchers_close(fish.actor.ObjectId, "", why);
    // Every window open on this fish's corpse -- the fisher's, or another's on a public crate -- is shut before the actor goes.
    if (const auto corpse = mob_corpses_.find(fish.actor.ObjectId); corpse != mob_corpses_.end())
        close_corpse_windows_on(corpse->second, why);
    if (cs && fish.channel) {
        if (fish.opened || cs->population_channels.channel_of(fish.actor.ObjectId))
            send_channel_close(*cs, cs->addr, client_key, fish.channel, CloseKept::Kept);
        release_channel(*cs, fish.actor.ObjectId);
        cs->corpse_loot_sent.erase(fish.actor.ObjectId);
    }
    npc_combat().forget(fish.actor.ObjectId);
    mob_corpses_.erase(fish.actor.ObjectId);
    sport_deliveries_.erase(client_key);
    if (!fish.block_key.empty()) native_pc_allocator_.release_player_block(fish.block_key);
    spdlog::info("[SportFishing] The {} {} (actor {:#x}) is gone for {} ({})",
                 fish.species ? fish.species->name : std::string("fish"), aoc::world::fishing::sport_size_name(fish.size),
                 fish.actor.ObjectId, client_key, why);
    fish.channel = 0;
    fish.opened = false;
    fish.block_key.clear();
}

std::optional<GameServer::SportGear> GameServer::sport_gear(const aoc::world::CharacterSnapshot& state, std::string& why) {
    const auto* catalog = sport_catalog();
    std::optional<aoc::items::InventorySnapshot> inventory;
    try {
        inventory = inventory_repository().load(state.identity.id);
    } catch (const std::exception& ex) {
        why = std::string("the inventory could not be read: ") + ex.what();
        return std::nullopt;
    }
    if (!inventory) { why = "no inventory is stored"; return std::nullopt; }
    const auto rod = inventory->equipment.find(aoc::items::EquipSlot::FishingRod);
    const auto lure = inventory->equipment.find(aoc::items::EquipSlot::FishingLure);
    if (rod == inventory->equipment.end()) { why = "no fishing rod in slot 35"; return std::nullopt; }
    if (lure == inventory->equipment.end()) { why = "no lure in slot 74"; return std::nullopt; }
    SportGear gear{rod->second, lure->second, catalog->rod(rod->second.variant.item_id),
                   catalog->lure(lure->second.variant.item_id)};
    if (!gear.lure_record) { why = item_display_name(lure->second.variant.item_id) + " is no sport-fishing lure"; return std::nullopt; }
    if (rod->second.creation && rod->second.creation->durability <= 0.0f) {
        why = "the rod is broken (durability 0)";
        return std::nullopt;
    }
    return gear;
}

int GameServer::sport_fishing_level(const aoc::world::CharacterSnapshot& state) {
    const auto type = sport_catalog()->leveling_type();
    const auto* leveling = leveling_catalog().find(type);
    if (!leveling) return 0;
    const auto it = state.leveling_experience.find(type);
    return static_cast<int>(leveling->level_for(it == state.leveling_experience.end() ? 0 : std::max<int64_t>(0, it->second)));
}

void GameServer::sport_fishing_trigger(ClientState& cs, const sockaddr_in& addr, const std::string& client_key,
                           const aoc::world::CharacterSnapshot& state, const aoc::protocol::emit::AbilityTrigger& trigger) {
    (void)addr;
    const auto* catalog = sport_catalog();
    if (!catalog) return;
    if (trigger.ability_id == catalog->cast().id) return sport_cast(cs, client_key, state, trigger);
    if (trigger.ability_id == catalog->release().id) {
        sport_fishing_held_cancel(cs, client_key);
        end_ability(cs, cs.addr, client_key, trigger.ability_id);
        return;
    }
    sport_counter(cs, client_key, state, trigger);
}

void GameServer::sport_cast(ClientState& cs, const std::string& client_key, const aoc::world::CharacterSnapshot& state,
                const aoc::protocol::emit::AbilityTrigger& trigger) {
    namespace sf = aoc::world::fishing;
    namespace emit = aoc::protocol::emit;
    const auto* catalog = sport_catalog();
    const auto& settings = sport_settings();
    const std::string& who = state.identity.name;
    const auto refuse = [&](const std::string& why) {
        spdlog::info("[SportFishing] {} cannot cast: {}", who, why);
        end_refused_trigger(cs, cs.addr, client_key, trigger.client_instance_id);
    };
    if (!settings.enabled) return refuse("sport fishing is switched off (config/sport-fishing.json enabled)");
    if (state.dead) return refuse("the character is dead");
    // Cast Fishing Pole running: the sport cast's one montage variant needs Fishing_Buff == 0 (INFERRED,
    // exclusive_with_afk).
    if (settings.exclusive_with_afk)
        if (const auto afk = fishing_runs_.find(client_key);
            afk != fishing_runs_.end() && afk->second.session.phase != aoc::world::fishing::Phase::Ending)
            return refuse("Cast Fishing Pole is running (press it again to stop, then cast)");
    auto& s = sport_sessions_[client_key];
    switch (sf::sport_press(settings, s.phase)) {
    case sf::SportPress::Start: break;
    case sf::SportPress::Replace:
        // Pressed again while it waits: a fresh cast, the old one ended first -- the client already played the
        // new one over it. Its item is deleted, as retail deletes a DefaultGroup use the next one replaces
        // (234713 pkt19666); a new cast refused below leaves neither, as the client has neither.
        end_ability(cs, cs.addr, client_key, catalog->cast().id);
        s.cast_item.reset();
        s.cast_item_id = 0;
        sport_end_cast(cs, client_key, s, "cast again");
        break;
    case sf::SportPress::Refuse:
        return refuse(std::string("a cast is ") + sf::sport_phase_name(s.phase) + " already");
    }
    if (!cs.position_current) return refuse("where the player stands is not known");
    if (!trigger.has_location) return refuse("the trigger carries no point to cast at");
    std::string why;
    const auto gear = sport_gear(state, why);
    if (!gear) return refuse(why);
    const std::array<double, 3> bobber{trigger.x, trigger.y, trigger.z};
    const double now = sport_now();
    // The ground fished: the one the line lands in; or, when that is none or not chummed, the chummed one the
    // player stands in -- all the client itself asked before it played the cast (IsWithinActiveFishingGround
    // reads the player's CurrentFishingGrounds, section 7.1), so a cast from near a ground's edge outward is
    // not refused here after the client played it.
    const uint32_t max_hooked = static_cast<uint32_t>(std::max(0, settings.max_fish_hooked));
    const auto usable = [&](size_t i) {
        const auto& g = sport_grounds_[i];
        return !g.expired(now) && !g.depleted(max_hooked) && (!settings.require_chum || g.active(now));
    };
    auto ground = sport_ground_at(bobber);
    bool standing = false;
    if (!ground || !usable(*ground)) {
        std::optional<size_t> stood;
        double nearest = 0;
        for (size_t i = 0; i < sport_grounds_.size(); ++i) {
            const auto& candidate = sport_grounds_[i];
            if (candidate.expired(now)) continue;
            const double radius = settings.radius_for(candidate.definition.water);
            const double distance = sf::sport_distance_2d(candidate.definition.center, *cs.position_current);
            if (distance > radius || !usable(i) || (stood && distance >= nearest)) continue;
            stood = i;
            nearest = distance;
        }
        if (stood) {
            ground = stood;
            standing = true;
        }
    }
    if (!ground)
        return refuse(fmt::format("the line lands at ({:.0f}, {:.0f}) in no fishing ground, and the player stands in "
                                  "no chummed one", bobber[0], bobber[1]));
    auto& g = sport_grounds_[*ground];
    if (g.expired(now) || g.depleted(max_hooked))
        return refuse("the ground " + sport_ground_label(*ground) + " has run out of fish");
    if (settings.require_chum && !g.active(now))
        return refuse("the ground " + sport_ground_label(*ground) + " is not chummed (Saltwater or Freshwater Chum)");
    const double ground_radius = settings.radius_for(g.definition.water);
    const double from = sf::sport_distance_2d(*cs.position_current, g.definition.center);
    if (from > ground_radius + 1000)
        return refuse(fmt::format("{:.0f} cm from the ground's centre, past its {:.0f} + 1000", from, ground_radius));

    const int level = sport_fishing_level(state);
    double rod_power = gear->rod_record ? gear->rod_record->power : 0.0;
    if (!gear->rod_record) {
        if (const uint64_t power_stat = catalog->stat("Artisan_Gathering_Fishing_Sport_Power")) {
            try {
                const uint32_t quality = gear->rod.creation ? gear->rod.creation->quality : 1u;
                if (const auto val = design_catalogs().definitions.stat_value(gear->rod.variant.item_id, power_stat, quality))
                    rod_power = static_cast<double>(*val);
            } catch (const std::exception&) {
            }
        }
    }
    s = sf::SportSession{};
    s.phase = sf::SportPhase::Casting;
    s.who = who;
    s.character_id = state.identity.id;
    s.player = character_guid_words(state.identity.id);
    s.ground = *ground;
    s.bobber = bobber;
    s.cast_from = *cs.position_current;
    s.cast_at = now;
    s.cast_pressed = std::chrono::steady_clock::now();
    s.cast_client_instance = trigger.client_instance_id;
    s.rod_instance = gear->rod.id;
    s.lure_instance = gear->lure.id;
    s.rod_item = gear->rod.variant.item_id;
    s.lure_item = gear->lure.variant.item_id;
    s.fishing_level = level;
    s.power = sf::sport_power(rod_power, gear->lure_record->power, level);

    // The confirmation: the cast's placement, its montage, predicted (sf02).
    emit::ActiveAbility cast;
    cast.ability_id = catalog->cast().id;
    cast.has_placement = true;
    cast.place_x = bobber[0];
    cast.place_y = bobber[1];
    cast.place_z = bobber[2];
    cast.montage = sport_montage(cs, client_key, catalog->cast().montage);
    s.cast_item_id = sport_confirm_player(cs, client_key, cast, catalog->cast().name, catalog->cast().montage);
    s.cast_item = cast;
    cs.last_trigger_has_location = true;
    cs.last_trigger_x = bobber[0];
    cs.last_trigger_y = bobber[1];
    cs.last_trigger_z = bobber[2];
    // The 1 s cooldown with it (sf02 carries both).
    replicate_cooldown(cs, cs.addr, client_key, state, catalog->cast().id);
    if (const auto owed = cs.cooldowns.find(catalog->cast().id); owed != cs.cooldowns.end() && owed->second.due_at > 0.0)
        start_cooldown(cs, cs.addr, client_key, catalog->cast().id, catalog->cast().name);
    sport_player_info(cs, client_key, sf::SportWire::player_info_sport_fishing(true), "bIsSportFishing");
    // fishing_bar_at "every_bar": the counters' bar, if this connection's bar went out without it (a character with
    // no stored bar). "hook" hands it over at the bite, as retail's HookFish (`sport_fishing_hook_bar`).
    if (!settings.fishing_bar_on_hook() && !cs.sport_fishing.fishing_bar_sent)
        sport_fishing_send_bar(cs, client_key, "the first cast");

    const auto& t = catalog->timing();
    s.at(now + t.cast_hit, sf::SportEvent::IsFishing);
    s.at(now + settings.hook_first_roll_s, sf::SportEvent::HookRoll);
    s.at(now + t.cast_max, sf::SportEvent::CastTimeout);
    spdlog::info("[SportFishing] {} casts at ({:.0f}, {:.0f}, {:.0f}) in ground {}{} (rod {} power {:.0f}, lure {} power "
                 "{:.0f}, Fishing level {} -> Power {:.0f}; item {}, hook rolls from +{:.1f} s every {:.1f} s at {:.3f})",
                 who, bobber[0], bobber[1], bobber[2], sport_ground_label(*ground),
                 standing ? " (the line lands outside it: the ground the player stands in)" : "",
                 item_display_name(gear->rod.variant.item_id), rod_power, gear->lure_record->display,
                 gear->lure_record->power, level, s.power, s.cast_item_id, settings.hook_first_roll_s,
                 settings.hook_roll_interval_s, sf::sport_hook_chance(*gear->lure_record, settings.hook_chance_scale));
}

void GameServer::sport_end_cast(ClientState& cs, const std::string& client_key, aoc::world::fishing::SportSession& s,
                    const std::string& why, bool cancel) {
    namespace sf = aoc::world::fishing;
    const auto* catalog = sport_catalog();
    if (s.cast_item) {
        auto item = *s.cast_item;
        item.montage = {};
        if (cancel) item.branch_predicted = false;
        item.may_jump = !cancel;
        sport_update_player_item(cs, client_key, s.cast_item_id, item, "the cast's end");   // ends it for the watchers too
    }
    end_ability(cs, cs.addr, client_key, catalog->cast().id);
    if (s.cast_client_instance && why != "cast again")
        send_client_end_ability(cs, cs.addr, client_key, *s.cast_client_instance);
    sport_player_info(cs, client_key, sf::SportWire::player_info_sport_fishing(false), "bIsSportFishing off");
    hide_effect(cs, cs.addr, client_key, catalog->effect_id("FISH_Player_IsFishing"));
    if (why == "no bite" && sport_settings().no_bite_callout)
        sport_callout(cs, client_key, sf::SportCallout{catalog->no_bite_key(), 124, 1});
    spdlog::info("[SportFishing] {}'s cast ends after {:.1f} s and {} roll(s): {}", s.who, sport_now() - s.cast_at,
                 s.rolls, why);
    s = sf::SportSession{};
}

void GameServer::sport_hook_roll(ClientState& cs, const std::string& client_key, const aoc::world::CharacterSnapshot& state,
                     aoc::world::fishing::SportSession& s) {
    namespace sf = aoc::world::fishing;
    const auto& settings = sport_settings();
    const double now = sport_now();
    ++s.rolls;
    std::string why;
    const auto gear = sport_gear(state, why);
    if (!gear) return sport_end_cast(cs, client_key, s, why);
    if (gear->rod.id != s.rod_instance || gear->lure.id != s.lure_instance)
        return sport_end_cast(cs, client_key, s, "the rod or the lure was changed");
    if (s.ground >= sport_grounds_.size()) return sport_end_cast(cs, client_key, s, "the ground is gone");
    const auto& g = sport_grounds_[s.ground];
    const uint32_t max_hooked = static_cast<uint32_t>(std::max(0, settings.max_fish_hooked));
    if (g.expired(now) || g.depleted(max_hooked))
        return sport_end_cast(cs, client_key, s, g.depleted(max_hooked) ? "the ground ran out of fish" : "the chum ran out");
    if (settings.require_chum && !g.active(now))
        return sport_end_cast(cs, client_key, s, "the chum ran out");
    const double chance = sf::sport_hook_chance(*gear->lure_record, settings.hook_chance_scale);
    const double roll = sport_uniform();
    if (s.forced_bite || roll < chance) {
        sport_bite(cs, client_key, state, s, *gear->lure_record, roll, chance);
        return;
    }
    spdlog::debug("[SportFishing] {}: roll {} at +{:.1f} s, {:.3f} against {:.3f}: nothing", s.who, s.rolls,
                  now - s.cast_at, roll, chance);
    s.at(now + settings.hook_roll_interval_s, sf::SportEvent::HookRoll);
}

void GameServer::sport_bite(ClientState& cs, const std::string& client_key, const aoc::world::CharacterSnapshot& state,
                aoc::world::fishing::SportSession& s, const aoc::world::fishing::SportLure& lure, double roll, double chance) {
    namespace sf = aoc::world::fishing;
    namespace emit = aoc::protocol::emit;
    const auto* catalog = sport_catalog();
    const auto& settings = sport_settings();
    const double now = sport_now();
    auto& ground = sport_grounds_[s.ground];
    auto bite = sf::sport_roll_bite(*catalog, lure, ground.definition.water, sport_uniform(), sport_uniform(), sport_uniform());
    if (s.forced_bite) {
        if (const auto* forced = catalog->species_named(s.forced_bite->first)) {
            if (!bite) bite.emplace();
            bite->species = forced;
        }
        if (bite && s.forced_bite->second) bite->size = *s.forced_bite->second;
        s.forced_bite.reset();
    }
    if (!bite || !bite->species) return sport_end_cast(cs, client_key, s, "the ground's water has no species");
    const auto& species = *bite->species;
    const auto& size = catalog->size(bite->size);

    // The fish's NetGUIDs, a block of its own: actor, its AI controller (+2, never opened), its capsule (+4)
    // and components (+6 .. +16), the corpse's loot (+32 on).
    sf::SportFish fish;
    fish.block_key = fmt::format("sportfish:{}:{}", client_key, ++sport_fish_serial_);
    const auto block = allocate_player_block(fish.block_key);
    if (!block.is_valid()) return sport_end_cast(cs, client_key, s, "no NetGUID block for the fish");
    fish.actor = {block.base, 60u, aoc::protocol::randomizer_for(block.base)};
    for (auto& word : fish.character) word = static_cast<uint32_t>(sport_dice_());
    fish.character[0] |= 1u;
    fish.species = &species;
    fish.size = bite->size;
    const auto info = settings.info_range(size.name, size.info_range);
    fish.info_weight = static_cast<float>(info[0] + (info[1] - info[0]) * sport_uniform());
    fish.info_length = static_cast<float>(info[0] + (info[1] - info[0]) * sport_uniform());
    const auto measures = sf::sport_roll_crate(species.crate(bite->size), settings.crate_roll != "independent",
                                               settings.crate_weight_noise, sport_uniform(), sport_normal(), sport_uniform());
    fish.crate_length = measures.length_cm;
    fish.crate_weight = measures.weight_kg;
    fish.max_health = fish.health = size.max_health;
    fish.regen_per_s = size.regen_per_s;
    double surface_z = s.bobber[2];
    if (ground.definition.water == sf::SportWater::Fresh) {
        if (const auto* wv = water_volumes(); wv && !wv->empty()) {
            if (const auto hit = wv->surface_at(s.bobber[0], s.bobber[1], ground.definition.center[2], {600.0, 600.0});
                hit && hit->box && hit->box->kind == aoc::world::WaterBox::Kind::Swim)
                surface_z = hit->surface_z;
        }
    }
    fish.position = {s.bobber[0], s.bobber[1], surface_z + catalog->rules().fish_spawn_z_offset};
    fish.surface_z = fish.position[2];
    fish.yaw = 360.0 * sport_uniform();
    fish.channel = acquire_channel(cs, fish.actor.ObjectId);
    if (!fish.channel) {
        native_pc_allocator_.release_player_block(fish.block_key);
        return sport_end_cast(cs, client_key, s, "no free actor channel for the fish");
    }

    // An untouchable combatant, so the loot plumbing (mob_loot.inl) finds the corpse and its F's reach.
    {
        aoc::world::NpcPlacement placement;
        placement.id = fmt::format("sportfish-{}", sport_fish_serial_);
        placement.archetype = species.cdo;
        placement.display_name = species.name;
        placement.health = static_cast<int32_t>(std::lround(fish.max_health));
        placement.level = size.level;
        placement.respawn_seconds = 0;
        placement.x_cm = fish.position[0];
        placement.y_cm = fish.position[1];
        placement.z_cm = fish.position[2];
        npc_combat().add(placement, fish.actor.ObjectId);
        npc_combat().bind(fish.actor.ObjectId, fish.actor.ObjectId + sf::SportWire::kFishStats,
                          fish.actor.ObjectId + sf::SportWire::kFishCombat, 0,
                          fish.actor.ObjectId + sf::SportWire::kFishCapsule, fish.actor.ServerId, fish.actor.Randomizer,
                          0, fish.actor.ObjectId + sf::SportWire::kFishAbility);
        if (auto* npc = npc_combat().mutable_find(fish.actor.ObjectId)) {
            npc->untouchable = true;
            npc->respawn_seconds = 0;
        }
    }

    // The open, retail's (sf07): the class, five components, the actor, the stats with MaxHealth, Health and
    // GravityScale, the effects with Lawless_Buff and FISH_BrinyBattle.
    sf::SportWire::FishOpen open;
    open.actor.actor = fish.actor;
    open.actor.movement = sport_movement(fish);
    open.actor.size = static_cast<uint8_t>(fish.size);
    open.actor.weight = fish.info_weight;
    open.actor.length = fish.info_length;
    open.actor.fisher = sport_pawn_ref(client_key);
    open.class_guid = species.class_guid ? species.class_guid
                                         : aoc::net::NpcEmitter::asset_object_id(species.cdo + "@" + species.package);
    open.package_guid = species.package_guid ? species.package_guid : aoc::net::NpcEmitter::asset_object_id(species.package);
    open.cdo = species.cdo;
    open.package = species.package;
    open.class_checksum = species.class_checksum;
    // open.level_guid: SportWire's default, PersistentLevel as the world bootstrap names it
    // (net/bootstrap/netguid_allocator.h kPersistentLevel, 16442478405498561049).
    open.spawn_yaw = fish.yaw;
    open.alignments = {{catalog->instigator_alignment(), {fish.character}}, {catalog->sport_fish_alignment(), {s.player}}};
    open.character = fish.character;
    open.server_id = static_cast<int32_t>(fish.actor.ServerId);
    open.abilities = catalog->fish_records_to_load();
    open.stats.key = 6;
    open.stats.base = 0;
    open.stats.changed.emplace_back(2, sf::SportWire::stat_item(catalog->stat("MaxHealth"), static_cast<float>(fish.max_health)));
    open.stats.changed.emplace_back(4, sf::SportWire::stat_item(catalog->stat("Health"), static_cast<float>(fish.health)));
    open.stats.changed.emplace_back(6, sf::SportWire::stat_item(catalog->stat("GravityScale"), 1.0f));
    open.effects.key = 2;
    open.effects.base = 0;
    if (settings.fish_lawless_buff && ground.definition.water == sf::SportWater::Salt) {
        const auto lawless = sport_fish_effect(fish, "Lawless_Buff", fish.character, emit::EffectInstanceCodec::kEndless);
        fish.effects["Lawless_Buff"] = sf::SportFishEffect{++fish.next_effect_item, lawless.instance_id, lawless};
        open.effects.changed.emplace_back(fish.next_effect_item, sf::SportWire::effect_item(lawless));
    }
    const auto briny = sport_fish_effect(fish, "FISH_BrinyBattle", fish.character);
    fish.effects["FISH_BrinyBattle"] = sf::SportFishEffect{++fish.next_effect_item, briny.instance_id, briny};
    open.effects.changed.emplace_back(fish.next_effect_item, sf::SportWire::effect_item(briny));
    aoc::net::PopulationDelivery delivery;
    try {
        emit::BunchWriter payload;
        const auto exports_end = sf::SportWire::fish_open_payload(open, payload);
        bool reopen = false;
        const auto sequence = next_open_sequence(cs, fish.channel, reopen);
        delivery.fragments = aoc::net::NpcEmitter::open_fragments(payload, exports_end, fish.channel, sequence);
        delivery.reopen = reopen;
    } catch (const std::exception& ex) {
        spdlog::error("[SportFishing] The {} for {} could not be opened: {}", species.name, s.who, ex.what());
        release_channel(cs, fish.actor.ObjectId);
        npc_combat().forget(fish.actor.ObjectId);
        native_pc_allocator_.release_player_block(fish.block_key);
        return sport_end_cast(cs, client_key, s, "the fish's open was not built");
    }
    // The lure, before the fish reaches the client and before the hook's XP or anything the catch grants: a relog,
    // death or unequip from here on finds it taken (sport_take_lure).
    if (!sport_take_lure(cs, state, s)) {
        release_channel(cs, fish.actor.ObjectId);
        npc_combat().forget(fish.actor.ObjectId);
        native_pc_allocator_.release_player_block(fish.block_key);
        const std::string why = s.lure_said;
        return sport_end_cast(cs, client_key, s, why);
    }
    if (!sport_deliver_fish(cs, client_key, fish, delivery)) {
        spdlog::info("[SportFishing] {}'s fish open paused after {} fragment(s); the rest next tick", s.who, delivery.next);
        sport_deliveries_[client_key] = std::move(delivery);
    }
    // The same open for the players watching the fisher now (#1775): a later arrival is not shown this fish.
    sport_open_fish_to_watchers(cs, fish, open);
    // The line: as long again as max_line_cm past where the fish came up (INFERRED; retail's never parted).
    s.line_limit = sf::sport_distance(sport_player_at(cs, s), fish.position) + settings.max_line_cm;
    s.fish = std::move(fish);
    s.phase = sf::SportPhase::Hooked;
    s.hooked_at = now;
    // AFishingGround::RollForFish (protocol-ref): FishHooked increments monotonically on spawn and never decrements;
    // reaching MaxFishHookedCount (200) retires the ground immediately while the hooked fish finishes its fight.
    ++ground.hooked;
    if (const uint32_t max_hooked = static_cast<uint32_t>(std::max(0, settings.max_fish_hooked));
        max_hooked > 0 && ground.hooked >= max_hooked && ground.retired_at == 0.0) {
        ground.retired_at = now;
        spdlog::info("[SportFishing] Ground {} ran out of fish ({}/{} hooked) and retires",
                     sport_ground_label(s.ground), ground.hooked, max_hooked);
        sport_mark_grounds_dirty();
    }
    s.clear_due(sf::SportEvent::HookRoll);
    s.clear_due(sf::SportEvent::CastTimeout);
    auto& f = *s.fish;

    // The fisher's side, in retail's order (Bucktail pkt1587-1650).
    sport_player_info(cs, client_key, sf::SportWire::player_info_hooked_fish(f.actor), "HookedFish");
    sport_owner_info(cs, client_key, sf::SportWire::owner_info_npc_attackers({f.character}), "NpcAttackers");
    if (!cs.sport_fishing.fisher_alignment_sent) {
        // From here on the pawn's list carries SportFisher (pawn_alignments), so a later resend keeps it. Sent as
        // every resend is (pvp_send_own): the guild's list when guilds are on, so a member keeps GuildMember.
        cs.sport_fishing.fisher_alignment_sent = true;
        if (!pvp_send_own(client_key)) cs.sport_fishing.fisher_alignment_sent = false;
    }
    // HookFish's third step: bar bank 19, the five counters, kept from here on (fishing_bar_at "hook").
    sport_fishing_hook_bar(cs, client_key, state);
    // A constant, as the catch's below: retail's Sport_Fishing_Fish_HookXp_* reward tables are
    // RCCE_Constant "75" with no Artisan_Gathering_Fishing_XP in them, so no XP scroll raises it
    // (docs/crafting.md "XP scrolls and the artisan rating factor").
    const auto xp = grant_artisan_xp(state, catalog->leveling_type(), catalog->hook_xp(), 0, aoc::telemetry::XpSource::Fish);
    const auto& t = catalog->timing();
    s.at(now + t.hooked_montage_after, sf::SportEvent::HookedMontage);
    s.at(now + 0.13, sf::SportEvent::TargetFish);
    s.at(now + t.hook_callout_after, sf::SportEvent::HookCallout);
    s.at(now + t.face_player_after_hook, sf::SportEvent::FacePlayer);
    s.at(now + t.cast_end_after_hook, sf::SportEvent::CastEnd);
    s.at(now + t.first_problem_after_hook, sf::SportEvent::Decision, s.problem_serial);
    s.at(now + t.regen_interval, sf::SportEvent::Regen);
    if (settings.fight_timer) s.at(now + t.fight_timer[sf::sport_size_index(f.size)], sf::SportEvent::FightTimer);
    spdlog::info("[SportFishing] Bite for {}: {} {} after {:.1f} s (roll {} at {:.3f} < {:.3f}{}) -> actor {:#x} ch {}, "
                 "health {:.0f}, crate {:.2f} cm {:.3f} kg; {}", s.who, species.name, size.name, now - s.cast_at, s.rolls,
                 roll, chance, bite->rare ? ", rare (no rare table: logged only)" : "", f.actor.ObjectId, f.channel,
                 f.health, f.crate_length, f.crate_weight, xp);
}

std::array<double, 3> GameServer::sport_player_at(const ClientState& cs, const aoc::world::fishing::SportSession& s) const {
    return cs.position_current ? *cs.position_current : s.cast_from;
}

void GameServer::sport_decision(ClientState& cs, const std::string& client_key, aoc::world::fishing::SportSession& s, uint32_t serial) {
    namespace sf = aoc::world::fishing;
    namespace emit = aoc::protocol::emit;
    const auto* catalog = sport_catalog();
    const auto& settings = sport_settings();
    if (serial != s.problem_serial || !s.fish || (s.phase != sf::SportPhase::Hooked && s.phase != sf::SportPhase::Fighting))
        return;
    auto& f = *s.fish;
    const double now = sport_now();
    s.phase = sf::SportPhase::Fighting;
    if (settings.execute && !s.forced_problem) {
        if (sf::sport_execute(f.health, f.max_health, settings.execute_threshold, settings.execute_after_turns,
                              f.execution_turns))
            return sport_execute(cs, client_key, s);
    }
    const sf::SportProblem* problem = nullptr;
    if (s.forced_problem) {
        if (*s.forced_problem == "Execute") { s.forced_problem.reset(); return sport_execute(cs, client_key, s); }
        if (*s.forced_problem == "Escape") { s.forced_problem.reset(); return sport_escape(cs, client_key, s, "a game master"); }
        problem = catalog->problem_by_name(*s.forced_problem);
        s.forced_problem.reset();
    }
    const auto player = sport_player_at(cs, s);
    if (!problem) {
        const double distance_2d = sf::sport_distance_2d(f.position, player);
        const bool block_run = settings.max_runs_without_reel > 0 && s.runs_since_reel >= settings.max_runs_without_reel;
        problem = &catalog->problems()[sf::sport_pick_problem(catalog->problems(), s.last_problem,
                                                              settings.repeat_weight_factor,
                                                              settings.problem_weights == "uniform", sport_uniform(),
                                                              distance_2d, settings.breach_return_distance_cm, block_run)];
    }
    const uint32_t this_serial = ++s.problem_serial;
    s.problem = static_cast<int>(problem->index);
    s.last_problem = s.problem;
    if (problem->reel()) s.runs_since_reel = 0;
    else if (problem->fish_ability == sf::kSportRunProblem) ++s.runs_since_reel;
    s.problem_started = now;
    s.slowed = false;
    f.yaw = sf::sport_yaw_towards(f.position, player);
    // The fish's ability: the previous item out, this one in (sf19).
    emit::ActiveAbility item;
    item.ability_id = problem->fish_ability_id;
    item.targets.push_back(sf::SportWire::object(sf::SportWire::at(f.actor, sf::SportWire::kFishCapsule)));
    item.has_placement = true;
    item.place_x = player[0];
    item.place_y = player[1];
    item.place_z = player[2];
    item.montage = sport_montage(cs, client_key, problem->montage);
    sport_fish_ability(cs, client_key, f, item, true, "the fish's problem");
    // Its root motion (sf18): the montage, its start, where and which way.
    f.montage = sf::SportNetRef{item.montage.object_id, item.montage.server_id, item.montage.randomizer};
    f.montage_started = now;
    f.velocity = problem->velocity;
    f.moving = settings.velocity_table();
    f.resurfacing = false;
    // A Breach brings the fish back at the fisher from ~1.25 s on (sport_move) and rises back to surface_z.
    f.returning = false;
    f.return_at = f.moving && problem->fish_ability == sf::kSportReturningProblem ? now + sf::kSportBreachReturn.delay_s : 0;
    if (f.return_at > 0) f.resurface_step = 0;
    sport_fish_actor(cs, client_key, f,
                     sf::SportWire::fish_root_motion_start(*f.montage, !f.root_motion_sent, f.position[0], f.position[1],
                                                           f.position[2], f.yaw),
                     "the fish's root motion");
    f.root_motion_sent = true;
    // Its effects (sf20): the old DebugTimer and any problem still standing out, the problem's effect (5 s,
    // ticking 0.5 s) and a new DebugTimer in.
    SportFishChange change;
    change.remove.push_back("Economy_SportFish_DebugTimer");
    for (const auto& other : catalog->problems()) change.remove.push_back(other.effect);
    change.remove.push_back("FISH_Cautious");
    change.put.emplace_back(problem->effect, sport_fish_effect(f, problem->effect, f.character,
                                                               static_cast<float>(catalog->timing().problem_effect)));
    change.put.emplace_back("Economy_SportFish_DebugTimer",
                            sport_fish_effect(f, "Economy_SportFish_DebugTimer", f.character,
                                              static_cast<float>(catalog->timing().debug_timer)));
    sport_fish_change(cs, client_key, f, change, "the problem's effects");
    // Its clock.
    s.at(now + problem->montage_seconds, sf::SportEvent::ProblemEnd, this_serial);
    s.at(now + catalog->timing().problem_effect, sf::SportEvent::ProblemEffectEnd, this_serial);
    for (int k = 1; k * catalog->timing().counter_tick < catalog->timing().problem_effect - 1e-6; ++k)
        s.at(now + k * catalog->timing().counter_tick, sf::SportEvent::PassiveStrain, this_serial);
    s.at(now + sf::sport_next_gap(*problem, sport_uniform()), sf::SportEvent::Decision, this_serial);
    if (f.moving) {
        f.last_move_at = now;
        s.at(now + 1.0 / settings.movement_hz, sf::SportEvent::Move, this_serial);
    }
    if (settings.debug_timer_despawn) {
        s.clear_due(sf::SportEvent::DebugTimer);
        s.at(now + catalog->timing().debug_timer, sf::SportEvent::DebugTimer);
    }
    spdlog::info("[SportFishing] Problem {} for {}'s {} (health {:.1f}/{:.0f}, strain {}, turns {}): answer with {}",
                 problem->fish_ability, s.who, f.species->name, f.health, f.max_health, f.strain, f.execution_turns,
                 problem->counter);
}

void GameServer::sport_problem_end(ClientState& cs, const std::string& client_key, aoc::world::fishing::SportSession& s, uint32_t serial) {
    namespace sf = aoc::world::fishing;
    if (serial != s.problem_serial || !s.fish || s.phase != sf::SportPhase::Fighting) return;
    auto& f = *s.fish;
    f.moving = false;
    if (f.returning)
        spdlog::info("[SportFishing] {}'s {} ends its swim back with the Breach, {:.0f} cm from the fisher", s.who,
                     f.species->name, sf::sport_distance_2d(f.position, sport_player_at(cs, s)));
    f.returning = false;
    f.return_at = 0;
    // The last of its movement, then the item with no montage (sf32, sf33).
    sport_fish_actor(cs, client_key, f, sf::SportWire::fish_movement(sport_movement(f), sport_timestamp()), "the problem's end");
    if (f.ability_last) {
        auto item = *f.ability_last;
        item.montage = {};
        item.may_jump = true;
        sport_fish_ability(cs, client_key, f, item, false, "the problem's end");
    }
    if (f.position[2] < f.surface_z - 1.0 && sport_settings().velocity_table()) {
        f.resurfacing = true;
        f.resurface_step = 0;
        f.last_move_at = sport_now();
        s.at(sport_now() + 1.0 / sport_settings().movement_hz, sf::SportEvent::Move, 0);
    }
}

void GameServer::sport_problem_effect_end(ClientState& cs, const std::string& client_key, aoc::world::fishing::SportSession& s,
                              uint32_t serial) {
    namespace sf = aoc::world::fishing;
    if (serial != s.problem_serial || !s.fish || s.problem < 0) return;
    const auto& problem = sport_catalog()->problems()[static_cast<size_t>(s.problem)];
    SportFishChange change;
    change.remove = {problem.effect, "FISH_Cautious"};   // sf34
    sport_fish_change(cs, client_key, *s.fish, change, "the problem's effect off");
    s.problem = -1;
}

void GameServer::sport_passive_strain(ClientState& cs, const std::string& client_key, aoc::world::fishing::SportSession& s,
                          uint32_t serial) {
    namespace sf = aoc::world::fishing;
    if (serial != s.problem_serial || !s.fish || s.problem < 0 || s.phase != sf::SportPhase::Fighting
        || s.counter_active()) return;
    auto& f = *s.fish;
    const int limit = sport_settings().escape_strain_limit;
    f.strain = sf::sport_strain_after_passive(f.strain, sport_catalog()->rules().passive_strain_stacks, limit);
    SportFishChange change;
    sport_strain_change(f, change);
    sport_fish_change(cs, client_key, f, change, "the passive strain");
    if (sport_settings().passive_strain_confirmation) {
        // INFERRED: retail never confirmed FISH_Hit_Passive_Strain; on, it is the fish's own hit on itself.
        namespace emit = aoc::protocol::emit;
        emit::HitInstance hit;
        hit.instance = emit::HitConfirmationCodec::instance_id(static_cast<uint32_t>(++hit_instance_counter_));
        hit.hit_record = sport_catalog()->hit("FISH_Hit_Passive_Strain");
        hit.source_type = 0x198cb7f1dd552cb7ULL;
        hit.source_record = sport_catalog()->problems()[static_cast<size_t>(s.problem)].fish_ability_id;
        hit.instigator = f.actor;
        hit.source = f.actor;
        hit.target.component = f.actor;
        hit.target.x_cm = f.position[0];
        hit.target.y_cm = f.position[1];
        hit.target.z_cm = f.position[2];
        hit.target.normal = std::array<double, 3>{0, 0, 1};
        hit.unnamed_first = false;
        try {
            send_controller_rpc(cs, cs.addr, client_key, emit::HitConfirmationCodec::kFieldIndex,
                                emit::HitConfirmationCodec::batch({hit}));
        } catch (const std::exception& ex) {
            spdlog::warn("[SportFishing] The passive strain's hit was not built: {}", ex.what());
        }
    }
    if (sf::sport_escapes(f.strain, limit)) sport_escape(cs, client_key, s, "strain 30");
}

void GameServer::sport_move(ClientState& cs, const std::string& client_key, aoc::world::fishing::SportSession& s, uint32_t serial) {
    namespace sf = aoc::world::fishing;
    if (!s.fish) return;
    auto& f = *s.fish;
    const auto& settings = sport_settings();
    const double now = sport_now();
    const double dt = std::clamp(now - f.last_move_at, 0.0, 0.5);
    f.last_move_at = now;
    if (f.moving && serial == s.problem_serial) {
        // A Breach's swim back: plain movement straight at the fisher, as retail's (no root-motion step
        // meanwhile), until 2.6 m off or the Breach's end (sport_problem_end).
        if (f.return_at > 0 && now >= f.return_at) {
            const auto& back = sf::kSportBreachReturn;
            const auto player = sport_player_at(cs, s);
            const double off = sf::sport_distance_2d(f.position, player);
            const bool submerged = f.position[2] < f.surface_z - 0.01;
            if (!f.returning) {
                f.returning = off > back.stop_cm || submerged;
                if (f.returning)
                    spdlog::info("[SportFishing] {}'s {} swims back from {:.0f} cm (the Breach)", s.who, f.species->name, off);
                else
                    f.return_at = 0;   // close enough and surfaced already
            }
            if (f.returning) {
                f.yaw = sf::sport_yaw_towards(f.position, player);
                const auto prev = f.position;
                auto v = sf::sport_return_step(f.position, player, sf::sport_return_speed(back, now - f.return_at), dt,
                                               back.stop_cm);
                const double rise_speed = sf::sport_resurface_speed(sport_catalog()->timing(), f.resurface_step++);
                v[2] = sf::sport_resurface_step(f.position[2], f.surface_z, rise_speed, dt);
                if (s.ground < sport_grounds_.size()) {
                    f.position = keep_fish_in_water(water_volumes(), terrain(), node_platforms(),
                                                    sport_grounds_[s.ground].definition.water, *sport_catalog(), f, prev,
                                                    f.position, settings.max_dive_depth_cm);
                    if (sf::sport_distance_2d(prev, f.position) < 0.5) { v[0] = 0.0; v[1] = 0.0; }
                }
                const bool home = !(sf::sport_distance_2d(f.position, player) > back.stop_cm + 1.0) &&
                                  !(f.position[2] < f.surface_z - 0.01);
                if (home) {
                    v = {0.0, 0.0, 0.0};
                    f.returning = false;
                    f.return_at = 0;
                    spdlog::info("[SportFishing] {}'s {} is back, {:.0f} cm from the fisher, {:.1f} s into the Breach",
                                 s.who, f.species->name, sf::sport_distance_2d(f.position, player), now - f.montage_started);
                }
                sport_fish_actor(cs, client_key, f, sf::SportWire::fish_movement(sport_movement(f, v), sport_timestamp()),
                                 "the swim back", false);
                s.at(now + 1.0 / settings.movement_hz, sf::SportEvent::Move, serial);
                return;
            }
        }
        const auto prev = f.position;
        auto v = sf::sport_world_velocity(f.velocity, f.yaw);
        for (int axis = 0; axis < 3; ++axis) f.position[axis] += v[axis] * dt;
        // A dive or a swim takes the fish down and on along its own frame; the shore, the floor, the depth clamp
        // (#1875) and the height it surfaced at stop it (#1693), and what it was stopped on it no longer moves along.
        if (s.ground < sport_grounds_.size()) {
            const auto wanted = f.position;
            f.position = keep_fish_in_water(water_volumes(), terrain(), node_platforms(),
                                            sport_grounds_[s.ground].definition.water, *sport_catalog(), f, prev, wanted,
                                            settings.max_dive_depth_cm);
            if (dt > 0)
                for (int axis = 0; axis < 3; ++axis)
                    if (f.position[axis] != wanted[axis]) v[axis] = (f.position[axis] - prev[axis]) / dt;
        }
        sf::SportWire::RootMotionStep step;
        step.movement = sport_movement(f, v);
        step.timestamp = sport_timestamp();
        step.position = static_cast<float>(now - f.montage_started);
        step.rotation_yaw = f.yaw;
        step.vx = v[0];
        step.vy = v[1];
        step.vz = v[2];
        sport_fish_actor(cs, client_key, f, sf::SportWire::fish_root_motion_step(step), "a root-motion step", false);
        s.at(now + 1.0 / settings.movement_hz, sf::SportEvent::Move, serial);
        return;
    }
    if (serial == 0 && f.resurfacing && !f.moving) {
        const double speed = sf::sport_resurface_speed(sport_catalog()->timing(), f.resurface_step++);
        const double vz = sf::sport_resurface_step(f.position[2], f.surface_z, speed, dt);
        const bool surfaced = !(f.position[2] < f.surface_z - 0.01);
        sport_fish_actor(cs, client_key, f,
                         sf::SportWire::fish_movement(sport_movement(f, {0, 0, vz}), sport_timestamp()),
                         "resurfacing", false);
        if (surfaced) f.resurfacing = false;
        else s.at(now + 1.0 / settings.movement_hz, sf::SportEvent::Move, 0);
    }
}

void GameServer::sport_regen(ClientState& cs, const std::string& client_key, aoc::world::fishing::SportSession& s) {
    namespace sf = aoc::world::fishing;
    if (!s.fish || !s.fish_on_line()) return;
    auto& f = *s.fish;
    const double step = sport_catalog()->timing().regen_interval;
    if (f.health < f.max_health && f.health > 0) {
        f.health = std::min(f.max_health, f.health + f.regen_per_s * step);
        SportFishChange change;
        change.health = static_cast<float>(f.health);
        sport_fish_change(cs, client_key, f, change, "the fish's regeneration");   // sf31
    }
    if (sport_settings().send_idle_movement && !f.moving && !f.resurfacing)
        sport_fish_actor(cs, client_key, f, sf::SportWire::fish_movement(sport_movement(f), sport_timestamp()),
                         "the idle fish", false);
    s.at(sport_now() + step, sf::SportEvent::Regen);
}

void GameServer::sport_counter(ClientState& cs, const std::string& client_key, const aoc::world::CharacterSnapshot& state,
                   const aoc::protocol::emit::AbilityTrigger& trigger) {
    namespace sf = aoc::world::fishing;
    namespace emit = aoc::protocol::emit;
    const auto* catalog = sport_catalog();
    const auto* counter = catalog->counter(trigger.ability_id);
    const auto* answers = catalog->problem_by_counter(trigger.ability_id);
    const auto it = sport_sessions_.find(client_key);
    if (!counter || !answers || it == sport_sessions_.end() || !it->second.fish ||
        (it->second.phase != sf::SportPhase::Hooked && it->second.phase != sf::SportPhase::Fighting)) {
        spdlog::info("[SportFishing] {} presses {} with no fish on the line; refused", state.identity.name,
                     counter ? counter->name : fmt::format("{:#x}", trigger.ability_id));
        end_refused_trigger(cs, cs.addr, client_key, trigger.client_instance_id);
        return;
    }
    auto& s = it->second;
    auto& f = *s.fish;
    // The previous item (the cast, or the counter before) out, this one in, aimed at the fish's capsule (sf24).
    if (s.cast_item) {
        end_ability(cs, cs.addr, client_key, catalog->cast().id);
        s.cast_item.reset();
        s.cast_item_id = 0;
    }
    if (s.counter_id && s.counter_id != trigger.ability_id) end_ability(cs, cs.addr, client_key, s.counter_id);
    emit::ActiveAbility item;
    item.ability_id = counter->id;
    item.targets.push_back(sf::SportWire::object(sf::SportWire::at(f.actor, sf::SportWire::kFishCapsule)));
    item.montage = sport_montage(cs, client_key, answers->counter_montage);
    s.counter_item_id = sport_confirm_player(cs, client_key, item, counter->name, answers->counter_montage);
    s.counter_item = item;
    s.counter_id = counter->id;
    s.counter_instance = trigger.client_instance_id;
    s.counter_problem = static_cast<int>(answers->index);
    s.ticks_done = 0;
    s.counter_logged = -1;
    const uint32_t serial = ++s.counter_serial;
    const auto& t = catalog->timing();
    const double now = sport_now();
    if (!sport_settings().client_ticks())
        for (int k = 1; k <= t.counter_ticks; ++k) s.at(now + k * t.counter_tick, sf::SportEvent::CounterTick, serial);
    spdlog::info("[SportFishing] {} counters with {} (answers {}; the fish is on {}), item {}", s.who, counter->name,
                 answers->fish_ability,
                 s.problem >= 0 ? catalog->problems()[static_cast<size_t>(s.problem)].fish_ability : std::string("nothing"),
                 s.counter_item_id);
}

void GameServer::sport_counter_tick(ClientState& cs, const std::string& client_key, const aoc::world::CharacterSnapshot& state,
                        aoc::world::fishing::SportSession& s) {
    namespace sf = aoc::world::fishing;
    namespace emit = aoc::protocol::emit;
    const auto* catalog = sport_catalog();
    if (!s.fish || s.phase != sf::SportPhase::Fighting || !s.counter_active()) return;
    // The last tick ends the hold (the counters' max_hold_seconds 6, design/ability-definitions.json): no counter
    // stands after it, as after a held cancel, which the client does not send when a hold runs out. Without this the
    // passive strain stayed off for the rest of the fight (#1832: a fish past the counters' 80 m reach,
    // design/ability-targeting.json valid_distance 8000, held its strain for minutes). The tick itself still counts.
    if (s.ticks_done >= catalog->timing().counter_ticks) s.counter_problem = -1;
    auto& f = *s.fish;
    const int limit = sport_settings().escape_strain_limit;
    const auto outcome = sf::sport_tick_outcome(*catalog, s.counter_id, s.problem);
    if (outcome == sf::SportTick::Idle) {
        spdlog::debug("[SportFishing] tick {} for {}: idle (no problem standing)", s.ticks_done, s.who);
        return;
    }
    const auto player = sport_player_at(cs, s);
    sf::SportWire::CounterTick tick;
    tick.counter = s.counter_id;
    tick.pawn = sport_pawn_ref(client_key);
    tick.fish = f.actor;
    tick.fish_at = f.position;
    tick.player_at = player;
    const auto instance = [&] { return emit::HitConfirmationCodec::instance_id(static_cast<uint32_t>(++hit_instance_counter_)); };
    const auto& problem = catalog->problems()[static_cast<size_t>(s.problem)];
    SportFishChange change;
    double damage = 0;
    bool caught = false;
    if (outcome == sf::SportTick::Solved) {
        damage = sf::sport_solved_damage(problem, s.power);
        const double before = f.health;
        f.health = std::max(0.0, f.health - damage);
        caught = f.health <= 0.0;
        sf::SportWire::CounterTick::Main main;
        main.instance = instance();
        main.hit = problem.solved_hit_id;
        const auto record = catalog->damage(problem.solved_hit == "FISH_Hit_ReelIn_Damage" ? "FISH_ReelIn_Damage"
                                            : problem.solved_hit == "FISH_Hit_ReelIn_Big_Damage" ? "FISH_ReelIn_Big_Damage"
                                                                                                 : "FISH_SolvedProblem_Damage");
        main.damage = emit::HitStatMod{record, static_cast<float>(-damage),
                                       static_cast<float>(caught ? -before : -damage)};
        main.flags = caught ? emit::kHitLethal : 0;
        tick.main = main;
        tick.player_instance = instance();
        tick.player_hit = catalog->hit("FISH_Hit_ProblemSolved_Player");
        f.strain = sf::sport_strain_after_solved(f.strain, f.size, catalog->rules());
        change.health = static_cast<float>(f.health);
        change.put.emplace_back("FISH_BrinyBattle", sport_fish_effect(f, "FISH_BrinyBattle", s.player));
        if (sf::sport_solved_cautious(problem))
            change.put.emplace_back("FISH_Cautious", sport_fish_effect(f, "FISH_Cautious", s.player));
        sport_strain_change(f, change);
        s.fought = true;
    } else {
        tick.player_instance = instance();
        tick.player_hit = catalog->hit("FISH_Hit_ProblemFailed_Player");
        f.strain = sf::sport_strain_after_failed(f.strain, f.size, limit);
        sport_strain_change(f, change);
    }
    try {
        if (!send_controller_rpc(cs, cs.addr, client_key, emit::HitConfirmationCodec::kFieldIndex,
                                 emit::HitConfirmationCodec::batch(sf::SportWire::counter_hits(tick))))
            spdlog::warn("[SportFishing] The tick's hits could not be sent to {}", client_key);
    } catch (const std::exception& ex) {
        spdlog::warn("[SportFishing] The tick's hits were not built: {}", ex.what());
    }
    sport_fish_change(cs, client_key, f, change, "a counter tick");
    // The first solved tick of a swim or a run slows the fish (sf29, sf30).
    if (outcome == sf::SportTick::Solved && !s.slowed && problem.slow_montage && f.moving) {
        s.slowed = true;
        f.velocity = problem.slow_velocity ? *problem.slow_velocity : f.velocity;
        f.montage = sport_montage_ref(cs, client_key, *problem.slow_montage);
        const double now = sport_now();
        const auto v = sf::sport_world_velocity(f.velocity, f.yaw);
        sf::SportWire::RootMotionStep step;
        step.movement = sport_movement(f, v);
        step.timestamp = sport_timestamp();
        step.montage = f.montage;
        step.position = static_cast<float>(now - f.montage_started);
        step.vx = v[0];
        step.vy = v[1];
        step.vz = v[2];
        sport_fish_actor(cs, client_key, f, sf::SportWire::fish_root_motion_step(step), "the slow montage");
        if (f.ability_last) {
            auto item = *f.ability_last;
            item.montage = sf::SportWire::object(*f.montage);
            item.branch_predicted = false;
            item.may_jump = true;
            sport_fish_ability(cs, client_key, f, item, false, "the slow montage");
        }
    }
    // At info the first tick of a press and each change of its outcome (one line a press, not eleven); the rest
    // at debug.
    if (s.counter_logged != static_cast<int>(outcome)) {
        s.counter_logged = static_cast<int>(outcome);
        spdlog::info("[SportFishing] {}'s {} against {}: tick {} {}, damage {:.1f}, health {:.1f}/{:.0f}, strain {}",
                     s.who, catalog->counter(s.counter_id)->name, problem.fish_ability, s.ticks_done,
                     sf::sport_tick_name(outcome), damage, f.health, f.max_health, f.strain);
    } else {
        spdlog::debug("[SportFishing] tick {} {} vs {}: {}, damage {:.1f}, health {:.1f}, strain {}", s.ticks_done,
                      catalog->counter(s.counter_id)->name, problem.fish_ability, sf::sport_tick_name(outcome), damage,
                      f.health, f.strain);
    }
    if (caught) return sport_catch(cs, client_key, state, s, false);
    if (sf::sport_escapes(f.strain, limit)) sport_escape(cs, client_key, s, "strain 30");
}

void GameServer::sport_execute(ClientState& cs, const std::string& client_key, aoc::world::fishing::SportSession& s) {
    namespace sf = aoc::world::fishing;
    namespace emit = aoc::protocol::emit;
    const auto* catalog = sport_catalog();
    auto& f = *s.fish;
    const double now = sport_now();
    s.phase = sf::SportPhase::Executing;
    s.critical = true;
    ++s.problem_serial;   // nothing of the last problem runs on
    f.moving = false;
    f.resurfacing = false;
    f.returning = false;
    f.return_at = 0;
    sport_callout(cs, client_key, catalog->critical_callout());   // sf60
    const auto player = sport_player_at(cs, s);
    const auto* execute = catalog->fish_ability("FISHING_Fish_Execute");
    emit::ActiveAbility item;
    item.ability_id = execute->id;
    item.has_placement = true;
    item.place_x = player[0];
    item.place_y = player[1];
    item.place_z = player[2];
    item.montage = sport_montage(cs, client_key, execute->montage);
    sport_fish_ability(cs, client_key, f, item, true, "the execute");   // sf61
    sport_fish_actor(cs, client_key, f, sf::SportWire::fish_movement(sport_movement(f), sport_timestamp(), sf::SportWire::kMoveCustom),
                     "the execute's movement mode");   // sf62
    s.at(now + 0.07, sf::SportEvent::ExecuteFly);
    s.at(now + 0.8, sf::SportEvent::ExecuteGravity);
    s.at(now + 1.0, sf::SportEvent::ExecuteLand);
    s.at(now + catalog->timing().execute_end, sf::SportEvent::ExecuteCatch);
    spdlog::info("[SportFishing] Critical catch for {}: the {} leaps (health {:.1f}/{:.0f}, {} turn(s) below {:.1f} %)",
                 s.who, f.species->name, f.health, f.max_health, f.execution_turns, 100 * sport_settings().execute_threshold);
}

void GameServer::sport_execute_step(ClientState& cs, const std::string& client_key, aoc::world::fishing::SportSession& s,
                        aoc::world::fishing::SportEvent event) {
    namespace sf = aoc::world::fishing;
    if (!s.fish || s.phase != sf::SportPhase::Executing) return;
    auto& f = *s.fish;
    if (event == sf::SportEvent::ExecuteFly) {
        // INFERRED (execute_flight "teleport"): onto the deck 150 cm behind the player, falling.
        const auto player = sport_player_at(cs, s);
        const double facing = cs.facing_deg * 3.14159265358979323846 / 180.0;
        f.position = {player[0] - 150.0 * std::cos(facing), player[1] - 150.0 * std::sin(facing), player[2]};
        sport_fish_actor(cs, client_key, f, sf::SportWire::fish_movement(sport_movement(f), sport_timestamp(), sf::SportWire::kMoveFalling),
                         "the execute's flight");
    } else if (event == sf::SportEvent::ExecuteGravity) {
        SportFishChange change;
        change.gravity = 10000.0f;
        change.put.emplace_back("Economy_SportFish_Execute_GravityBoost",
                                sport_fish_effect(f, "Economy_SportFish_Execute_GravityBoost", f.character,
                                                  aoc::protocol::emit::EffectInstanceCodec::kEndless));
        sport_fish_change(cs, client_key, f, change, "the execute's gravity");   // sf63
    } else if (event == sf::SportEvent::ExecuteLand) {
        sport_fish_actor(cs, client_key, f, sf::SportWire::fish_movement(sport_movement(f), sport_timestamp(), sf::SportWire::kMoveNone),
                         "the execute's landing");
    }
}

bool GameServer::sport_take_lure(ClientState& cs, const aoc::world::CharacterSnapshot& state,
                                 aoc::world::fishing::SportSession& s) {
    const auto* catalog = sport_catalog();
    const auto& settings = sport_settings();
    const auto* lure = catalog->lure(s.lure_item);
    const std::string name = lure ? lure->display : item_display_name(s.lure_item);
    if (settings.keep_lure &&
        aoc::world::fishing::sport_keep_lure(s.fishing_level, catalog->rules().keep_lure_per_level, sport_uniform())) {
        s.lure_kept = true;
        s.lure_said = name + " kept";
        return true;
    }
    try {
        const auto inventory = inventory_repository().load(state.identity.id);
        const auto worn = inventory ? inventory->equipment.find(aoc::items::EquipSlot::FishingLure)
                                    : std::map<aoc::items::EquipSlot, aoc::items::ItemInstance>::const_iterator{};
        if (!inventory || worn == inventory->equipment.end() || worn->second.id != s.lure_instance) {
            s.lure_said = name + " not taken: it is no longer in slot 74";
            return false;
        }
        const auto before = worn->second;
        // One off the worn stack, stored in ONE step on the instance this cast holds: the stack is never off the slot
        // between two writes, so a failed second write cannot lose the whole of it.
        const auto after = equipment_service().take_equipped(state.identity.id, state.identity.class_name,
                                                             kBackpackStorage.capacity, aoc::items::EquipSlot::FishingLure,
                                                             before.id, 1);
        aoc::net::world_state::CharacterEquipmentSync{character_states_, &equipment_service()}.apply(state.identity.id, after);
        s.lure_taken = before;
        s.lure_said = fmt::format("{} lost ({} left)", name, before.quantity - 1);
        return true;
    } catch (const std::exception& ex) {
        s.lure_said = name + " could not be taken: " + ex.what();
        postgres_inventory().resync(state.identity.id);   // the lure may have been taken: the cache is read again
        cs.equipment_restore_sent = false;
        return false;
    }
}

void GameServer::sport_tell_lure(ClientState& cs, const std::string& client_key, aoc::world::fishing::SportSession& s) {
    namespace emit = aoc::protocol::emit;
    const auto* catalog = sport_catalog();
    if (s.lure_kept) {
        s.lure_kept = false;
        if (sport_settings().lure_kept_callout) sport_queue_lure_callout(cs, client_key, catalog->lure_kept_key(), {});
        return;
    }
    if (!s.lure_taken) return;
    const auto before = std::move(*s.lure_taken);
    s.lure_taken.reset();
    // The client still shows the stack as it was at the hook. Still worn (or used up): slot 74 loses one. Moved since
    // (end_on_unequip's escape): the containers go again instead of a Remove on a slot that no longer holds it.
    bool in_slot = before.quantity <= 1;
    if (!in_slot) {
        try {
            const auto inventory = inventory_repository().load(s.character_id);
            const auto worn = inventory ? inventory->equipment.find(aoc::items::EquipSlot::FishingLure)
                                        : std::map<aoc::items::EquipSlot, aoc::items::ItemInstance>::const_iterator{};
            in_slot = inventory && worn != inventory->equipment.end() && worn->second.id == before.id;
        } catch (const std::exception&) {}
    }
    if (in_slot) {
        emit::ItemStorageEventWire remove;
        remove.event_type = static_cast<uint8_t>(emit::ItemStorageEventCodec::EventType::Remove);
        remove.item = emit::ItemInstanceCodec::from_owned(before);
        remove.instigating_client = emit::CharacterGuidCodec::parse(s.character_id) ? s.character_id : "";
        emit::StorageEventContainerWire target;
        target.storage = {allocate_player_block(client_key).pawn + kEquipmentStorage.index + 1, 0, 0};
        target.slots.push_back({static_cast<uint32_t>(aoc::items::EquipSlot::FishingLure), 1, before.id});
        remove.targets.push_back(std::move(target));
        if (!send_controller_rpc(cs, cs.addr, client_key, kClientReceiveStorageEvent, emit::ItemStorageEventCodec::encode(remove)))
            cs.equipment_restore_sent = false;
    } else {
        cs.equipment_restore_sent = false;
    }
    const auto* lure = catalog->lure(before.variant.item_id);
    const std::string name = lure ? lure->display : item_display_name(before.variant.item_id);
    const auto quality = before.creation ? before.creation->quality : 1u;
    const uint8_t tier = aoc::items::rarity_tier_of_quality(quality);
    const auto link = fmt::format("<a id=\"Item\" style=\"{}\" metaType=\"ItemLink\" metaGUID=\"{}\" metaItemQuality=\"{}\" "
                                  "metaEnchantLevel=\"0\" metaTemperingPercent=\"0\" metaDurability=\"1\" "
                                  "metaSockets=\"\">{}</>", emit::ItemStorageEventCodec::rarity_style(tier),
                                  before.variant.item_id, quality, name);
    sport_queue_lure_callout(cs, client_key, catalog->lure_lost_key(), {{"ItemName", link}});
}

void GameServer::sport_queue_lure_callout(ClientState& cs, const std::string& client_key, const std::string& key,
                              const std::vector<std::pair<std::string, std::string>>& arguments) {
    namespace emit = aoc::protocol::emit;
    const auto* catalog = sport_catalog();
    if (cs.callouts.full() || key.empty()) return;
    emit::Callout callout;
    callout.localized_table = catalog->lure_lost_namespace();
    callout.localized_key = key;
    callout.format_args = arguments;
    callout.type = 0;
    callout.chat_category = 4;
    callout.point_size = 32;
    callout.creation_ticks = emit::CalloutCodec::ticks_of(std::chrono::system_clock::now());
    for (auto& word : callout.key) word = static_cast<uint32_t>(sport_dice_());
    const auto next = cs.callouts.next();
    try {
        const auto payload = emit::CalloutCodec::added(next.array_key, next.base_key, next.item_id, callout);
        if (!send_reliable_blocks(cs, cs.addr, client_key, kControllerChannel,
                                  controller_rpc_block(emit::CalloutCodec::kCalloutQueueReplicationField, payload)))
            return;
    } catch (const std::exception& ex) {
        spdlog::warn("[SportFishing] The {} callout was not built: {}", key, ex.what());
        return;
    }
    cs.callouts.added();
    sport_callout_removals_[client_key].emplace_back(sport_now() + catalog->timing().lure_callout_lifetime, next.item_id);
}

std::string GameServer::sport_wear_rod(ClientState& cs, const std::string& client_key, const aoc::world::CharacterSnapshot& state,
                           const aoc::world::fishing::SportSession& s) {
    namespace sf = aoc::world::fishing;
    const double loss = sport_settings().rod_durability_loss;
    if (!(loss > 0)) return "the rod is not worn (rod_durability_loss 0)";
    try {
        const auto inventory = inventory_repository().load(state.identity.id);
        if (!inventory) return "the rod: no inventory";
        const auto worn = inventory->equipment.find(aoc::items::EquipSlot::FishingRod);
        if (worn == inventory->equipment.end() || worn->second.id != s.rod_instance) return "the rod is no longer in slot 35";
        if (!worn->second.creation) return "the rod has no durability";
        // The durability set in ONE step on the instance this cast holds: the rod is never off the slot between two
        // writes, so a failed second write cannot lose it.
        const auto wear = equipment_service().wear_equipped(state.identity.id, state.identity.class_name,
                                                            kBackpackStorage.capacity, aoc::items::EquipSlot::FishingRod,
                                                            static_cast<float>(loss), s.rod_instance);
        aoc::net::world_state::CharacterEquipmentSync{character_states_, &equipment_service()}.apply(state.identity.id,
                                                                                                    wear.inventory);
        std::vector<std::string> unshown;   // an id that is no FGuid is stored, not shown, and said nothing of here
        if (!durability().send_worn_durability(cs, client_key,
                                               {{aoc::items::EquipSlot::FishingRod, wear.item.id, wear.before, wear.after}},
                                               &unshown) &&
            unshown.empty())
            spdlog::warn("[SportFishing] The rod's durability could not be sent to {}", client_key);
        return fmt::format("rod {:.0f} -> {:.0f}{}", wear.before, wear.after, wear.after <= 0 ? " (broken)" : "");
    } catch (const std::exception& ex) {
        postgres_inventory().resync(state.identity.id);   // the wear may have been stored: the cache is read again
        cs.equipment_restore_sent = false;
        return std::string("the rod could not be worn: ") + ex.what();
    }
}

void GameServer::sport_set_measures(aoc::items::ItemInstance& item, double length, double weight) {
    item.custom_data.clear();
    item.custom_data.push_back({aoc::world::fishing::kSportFishLengthData, aoc::world::fishing::sport_measure_text(length)});
    item.custom_data.push_back({aoc::world::fishing::kSportFishWeightData, aoc::world::fishing::sport_measure_text(weight)});
}

std::optional<double> GameServer::sport_weight_of(const aoc::items::ItemInstance& item) {
    for (const auto& entry : item.custom_data)
        if (entry.first == aoc::world::fishing::kSportFishWeightData)
            return aoc::world::fishing::sport_parse_measure(entry.second);
    return std::nullopt;
}

std::optional<double> GameServer::sport_crate_weight(const aoc::items::ItemInstance& crate) {
    if (const auto weight = sport_weight_of(crate)) return weight;
    const auto known = sport_crate_measures_.find(crate.id);
    if (known != sport_crate_measures_.end()) return known->second.second;
    return std::nullopt;
}

void GameServer::sport_catch(ClientState& cs, const std::string& client_key, const aoc::world::CharacterSnapshot& state,
                 aoc::world::fishing::SportSession& s, bool critical) {
    namespace sf = aoc::world::fishing;
    namespace emit = aoc::protocol::emit;
    const auto* catalog = sport_catalog();
    const auto& settings = sport_settings();
    if (!s.fish) return;
    auto& f = *s.fish;
    const double now = sport_now();
    s.phase = sf::SportPhase::Caught;
    ++s.problem_serial;
    ++s.counter_serial;
    f.dead = true;
    f.moving = false;
    f.resurfacing = false;
    f.returning = false;
    f.return_at = 0;
    f.health = 0;
    npc_combat().kill(f.actor.ObjectId);
    // The fish: bIsDead, Health 0 (GravityScale back to 1 after an execute) and every effect off (sf40, sf41).
    sport_fish_blocks(cs, client_key, f,
                      sf::SportWire::rep_block(sf::SportWire::at(f.actor, sf::SportWire::kFishCombat),
                                               sf::SportWire::combat_flag(sf::SportWire::kIsDead, true)),
                      "the fish's death");
    SportFishChange death;
    death.health = 0.0f;
    if (critical) death.gravity = 1.0f;
    for (const auto& [name, effect] : f.effects) death.remove.push_back(name);
    sport_fish_change(cs, client_key, f, death, "the fish's death stats");
    // The fisher (+0.036 s in retail, here at once).
    sport_callout(cs, client_key, catalog->catch_callout());   // sf42
    const std::string lure_said = s.lure_said;   // taken and stored at the hook (sport_take_lure)
    sport_tell_lure(cs, client_key, s);
    const auto rod_said = sport_wear_rod(cs, client_key, state, s);
    sport_player_info(cs, client_key, sf::SportWire::player_info_sport_fishing_over(), "the encounter's end");
    hide_effect(cs, cs.addr, client_key, catalog->effect_id("FISH_Player_IsFishing"));
    sport_owner_info(cs, client_key, sf::SportWire::owner_info_npc_attackers({}), "NpcAttackers []");
    const auto xp = grant_artisan_xp(state, catalog->leveling_type(), catalog->catch_xp(), 0, aoc::telemetry::XpSource::Fish);

    // The corpse: one slot, the crate of this species and size with its FishLength and FishWeight, the
    // fisher's alone; the bunch retail sends (sf48), its loot sub-objects at actor + 32.
    const auto& crate = f.species->crate(f.size);
    std::string crate_said = "no crate";
    try {
        const auto& definitions = design_catalogs().definitions;
        const aoc::items::ItemCreationRules rules(definitions);
        const auto creation = rules.create(crate.item_id, fdatetime_now_ticks(), 1);
        if (!creation) throw std::runtime_error("no creation policy for " + crate.item);
        MobCorpse corpse;
        corpse.actor = f.actor.ObjectId;
        corpse.creature = fmt::format("{} ({})", f.species->name, sf::sport_size_name(f.size));
        corpse.killer_id = state.identity.id;
        corpse.killer_name = state.identity.name;
        corpse.died_at = std::chrono::steady_clock::now();
        corpse.dropped = true;
        corpse.population = false;
        // The fisher's own F is not measured: the client offers it on a fish's corpse from farther than a creature's
        // 8 m (the live round of 2026-10-08: six presses from 20.6 to 22.2 m, each refused; world/corpse_reach.h).
        corpse.killer_reaches_anywhere = true;
        MobCorpse::Slot slot;
        slot.item = aoc::items::ItemInstance{random_item_instance_id(), {crate.item_id, 0}, creation, 1};
        if (settings.crate_custom_data) sport_set_measures(slot.item, f.crate_length, f.crate_weight);
        sport_crate_measures_[slot.item.id] = {f.crate_length, f.crate_weight};
        if (drop_log_.running()) drop_log_.record(aoc::drop_log::Kind::SportFish, state.identity.id, f.species->name, corpse.creature, aoc::drop_log::items_of(slot.item));
        slot.killer_only = true;
        corpse.slots.emplace(0, std::move(slot));
        corpse.capacity = 1;
        auto& wire = corpse.wire;
        wire.interact_info = sf::SportWire::at(f.actor, sf::SportWire::kFishInteractInfo);
        wire.guids = emit::MobCorpseGuids::at(f.actor.ObjectId + sf::SportWire::kFishLoot, f.actor.ServerId, f.actor.Randomizer);
        wire.owner = f.character;
        wire.killer = s.player;
        wire.top_rarity = 0;          // retail's fish corpse (sf48d)
        wire.has_equipment = true;
        mob_corpses_[f.actor.ObjectId] = std::move(corpse);
        // Where it lies: where the fish died -- retail's ten catches died 1.5-20.6 m from the fisher (2D) and were
        // all taken -- unless that is past corpse_bring_in_cm: then 2.6 m from the fisher, where a Breach's swim back
        // leaves a fish (the client's own F reach is not known). Either way at the height it surfaced at, in its
        // water and over the floor: a fish caught in a dive was metres down, under the floor of a shallow lake, and
        // its crate out of reach (#1693). A critical catch lies on the deck it leapt onto.
        if (!critical && s.ground < sport_grounds_.size()) {
            const auto player = sport_player_at(cs, s);
            const auto prev = f.position;
            std::array<double, 3> lies{f.position[0], f.position[1], f.surface_z};
            const double off = sf::sport_distance_2d(f.position, player);
            const bool brought_in = settings.corpse_bring_in_cm > 0 && off > settings.corpse_bring_in_cm;
            if (brought_in) {
                const double k = sf::kSportBreachReturn.stop_cm / off;
                lies[0] = player[0] + (f.position[0] - player[0]) * k;
                lies[1] = player[1] + (f.position[1] - player[1]) * k;
            }
            f.position = keep_fish_in_water(water_volumes(), terrain(), node_platforms(),
                                            sport_grounds_[s.ground].definition.water, *catalog, f, prev, lies);
            if (brought_in) {
                f.yaw = sf::sport_yaw_towards(f.position, player);
                spdlog::info("[SportFishing] {}'s {} died {:.0f} cm out, past corpse_bring_in_cm {:.0f}: its corpse "
                             "lies {:.0f} cm from the fisher", s.who, f.species->name, off, settings.corpse_bring_in_cm,
                             sf::sport_distance_2d(f.position, player));
            }
            if (f.position[2] > prev[2])
                spdlog::info("[SportFishing] {}'s {} died {:.0f} cm down: its corpse lies at ({:.0f}, {:.0f}, {:.0f})",
                             s.who, f.species->name, f.position[2] - prev[2], f.position[0], f.position[1], f.position[2]);
        }
        if (auto* npc = npc_combat().mutable_find(f.actor.ObjectId)) {
            // The combatant's place for the loot plumbing is where the fisher stands. It no longer decides the
            // fisher's own F (killer_reaches_anywhere above): a fisher who had walked on was out of this reach.
            const auto player = sport_player_at(cs, s);
            npc->x = player[0];
            npc->y = player[1];
            npc->z = player[2];
            npc_combat_.moved(npc->actor_guid);
        }
        if (f.opened) {
            const bool classes = !cs.mob_loot_classes_exported;
            emit::BunchWriter payload;
            const auto exports_end = sf::SportWire::fish_corpse_payload(f.actor, mob_corpses_[f.actor.ObjectId].wire,
                                                                        sport_movement(f), sport_timestamp(), classes,
                                                                        classes, payload);
            if (send_reliable_blocks_with_exports(cs, cs.addr, client_key, f.channel, payload, exports_end)) {
                if (classes) cs.mob_loot_classes_exported = true;
                cs.corpse_loot_sent.insert(f.actor.ObjectId);
                mob_corpses_[f.actor.ObjectId].top_rarity_sent[client_key] = mob_corpses_[f.actor.ObjectId].wire.top_rarity;
                send_reliable_blocks(cs, cs.addr, client_key, f.channel,
                                     emit::MobLootCodec::interactable_maps(mob_corpses_[f.actor.ObjectId].wire.guids, s.player));
            } else {
                spdlog::warn("[SportFishing] The corpse of {}'s {} could not be sent", s.who, f.species->name);
            }
        }
        crate_said = fmt::format("crate {} {:.2f} cm {:.3f} kg", crate.display, f.crate_length, f.crate_weight);
    } catch (const std::exception& ex) {
        crate_said = std::string("no crate: ") + ex.what();
    }
    sport_corpses_[f.actor.ObjectId] = SportCorpse{client_key, f.block_key, f.channel, f.species->name, now, 0};
    if (settings.encounter_ending_callout) sport_callout(cs, client_key, catalog->ending_callout());
    s.fight_over_at = now + 5.1;
    s.at(now + 0.06, sf::SportEvent::CatchFollowUp);
    spdlog::info("[SportFishing] {} lands a {} {} ({}) after {:.1f} s: {}; {}; {}; {}", s.who, f.species->name,
                 sf::sport_size_name(f.size), critical ? "critical" : "normal", now - s.hooked_at, crate_said, lure_said,
                 rod_said, xp);
}

void GameServer::sport_catch_follow_up(ClientState& cs, const std::string& client_key, aoc::world::fishing::SportSession& s) {
    namespace sf = aoc::world::fishing;
    if (s.counter_item && s.counter_item_id) {
        auto item = *s.counter_item;
        item.montage = {};
        sport_update_player_item(cs, client_key, s.counter_item_id, item, "the counter's end");
    }
    sport_player_combat(cs, client_key, sf::SportWire::active_target({}), "ActiveTargets [null]");
    const bool fought = s.fought;
    const double over = s.fight_over_at;
    const auto who = s.who;
    s = sf::SportSession{};
    s.fought = fought;
    s.fight_over_at = over;
    s.who = who;
}

void GameServer::sport_escape(ClientState& cs, const std::string& client_key, aoc::world::fishing::SportSession& s, const std::string& why) {
    namespace sf = aoc::world::fishing;
    if (!s.fish || (s.phase != sf::SportPhase::Hooked && s.phase != sf::SportPhase::Fighting)) return;
    const auto* catalog = sport_catalog();
    const double now = sport_now();
    s.phase = sf::SportPhase::Escaping;
    s.end_reason = why;
    ++s.problem_serial;
    ++s.counter_serial;
    s.problem = -1;
    s.clear_due(sf::SportEvent::Decision);
    s.clear_due(sf::SportEvent::Regen);
    s.fish->returning = false;   // PreDespawn's root motion, not a Breach's swim back, moves it now
    s.fish->return_at = 0;
    sport_callout(cs, client_key, catalog->escaped_callout());   // sf70
    if (sport_settings().encounter_ending_callout) sport_callout(cs, client_key, catalog->ending_callout());
    hide_effect(cs, cs.addr, client_key, catalog->effect_id("FISH_Player_IsFishing"));
    s.at(now + 0.031, sf::SportEvent::EscapeFish);
    s.at(now + 0.131, sf::SportEvent::EscapeTarget);
    s.at(now + 0.031 + catalog->timing().escape_close_after, sf::SportEvent::EscapeClose);
    spdlog::info("[SportFishing] {}'s {} {} escapes ({}) after {:.1f} s, health {:.1f}/{:.0f}", s.who, s.fish->species->name,
                 sf::sport_size_name(s.fish->size), why, now - s.hooked_at, s.fish->health, s.fish->max_health);
}

void GameServer::sport_escape_step(ClientState& cs, const std::string& client_key, const aoc::world::CharacterSnapshot& state,
                       aoc::world::fishing::SportSession& s, aoc::world::fishing::SportEvent event) {
    namespace sf = aoc::world::fishing;
    namespace emit = aoc::protocol::emit;
    if (!s.fish || s.phase != sf::SportPhase::Escaping) return;
    const auto* catalog = sport_catalog();
    auto& f = *s.fish;
    if (event == sf::SportEvent::EscapeFish) {
        // No nameplate, not targetable, the Escape ability with PreDespawn (sf71-sf73), the DebugTimer off.
        sport_fish_blocks(cs, client_key, f,
                          sf::SportWire::rep_block(sf::SportWire::at(f.actor, sf::SportWire::kFishNpcInfo),
                                                   sf::SportWire::combat_flag(sf::SportWire::kHideNameplate, true)),
                          "the fish's nameplate");
        sport_fish_blocks(cs, client_key, f,
                          sf::SportWire::rep_block(sf::SportWire::at(f.actor, sf::SportWire::kFishCombat),
                                                   sf::SportWire::combat_flag(sf::SportWire::kNotTargetable, true)),
                          "the fish untargetable");
        const auto* escape = catalog->fish_ability("FISHING_Fish_Escape");
        const auto player = sport_player_at(cs, s);
        emit::ActiveAbility item;
        item.ability_id = escape->id;
        item.targets.push_back(sf::SportWire::object(sf::SportWire::at(f.actor, sf::SportWire::kFishCapsule)));
        item.has_placement = true;
        item.place_x = player[0];
        item.place_y = player[1];
        item.place_z = player[2];
        item.montage = sport_montage(cs, client_key, escape->montage);
        sport_fish_ability(cs, client_key, f, item, true, "the escape");
        f.montage = sf::SportNetRef{item.montage.object_id, item.montage.server_id, item.montage.randomizer};
        f.montage_started = sport_now();
        // Facing the player, as every problem: PreDespawn's root motion runs backwards (-x), so it carries the
        // fish away (retail's escape: yaw 97.0, the bearing to the fisher 96.6, heading 276.7).
        f.yaw = sf::sport_yaw_towards(f.position, player);
        sport_fish_actor(cs, client_key, f,
                         sf::SportWire::fish_root_motion_start(*f.montage, !f.root_motion_sent, f.position[0], f.position[1],
                                                               f.position[2], f.yaw),
                         "the escape's root motion");
        f.root_motion_sent = true;
        SportFishChange change;
        change.remove.push_back("Economy_SportFish_DebugTimer");
        sport_fish_change(cs, client_key, f, change, "the escape's effects");
        if (sport_settings().velocity_table()) {
            f.velocity = {-404.7, 0.0, -45.0};   // SportFish_PreDespawn_Montage (fish_root_motion.json)
            f.moving = true;
            f.last_move_at = sport_now();
            s.at(sport_now() + 1.0 / sport_settings().movement_hz, sf::SportEvent::Move, s.problem_serial);
        }
    } else if (event == sf::SportEvent::EscapeTarget) {
        sport_player_combat(cs, client_key, sf::SportWire::active_target({}), "ActiveTargets [null]");
        if (s.counter_item && s.counter_item_id) {
            auto item = *s.counter_item;
            item.montage = {};
            sport_update_player_item(cs, client_key, s.counter_item_id, item, "the counter's end");
        }
    } else if (event == sf::SportEvent::EscapeClose) {
        const std::string lure_said = s.lure_said;   // taken and stored at the hook (sport_take_lure)
        sport_tell_lure(cs, client_key, s);
        sport_player_info(cs, client_key, sf::SportWire::player_info_sport_fishing_over(), "the encounter's end");
        if (sport_settings().clear_npc_attackers_on_escape)
            sport_owner_info(cs, client_key, sf::SportWire::owner_info_npc_attackers({}), "NpcAttackers []");
        sport_release_fish(&cs, client_key, f, "escaped");
        spdlog::info("[SportFishing] {}'s fish is gone ({}); {}; no XP, no rod wear, no crate", s.who, s.end_reason,
                     lure_said);
        const bool fought = s.fought;
        const auto who = s.who;
        s = sf::SportSession{};
        s.fought = fought;
        s.fight_over_at = sport_now() + 5.1;
        s.who = who;
    }
}

void GameServer::sport_abandon(ClientState& cs, const std::string& client_key, aoc::world::fishing::SportSession& s, const std::string& why) {
    namespace sf = aoc::world::fishing;
    if (s.phase == sf::SportPhase::Casting) return sport_end_cast(cs, client_key, s, why);
    if (s.fish) {
        sport_player_info(cs, client_key, sf::SportWire::player_info_sport_fishing_over(), "the encounter's end");
        sport_owner_info(cs, client_key, sf::SportWire::owner_info_npc_attackers({}), "NpcAttackers []");
        sport_player_combat(cs, client_key, sf::SportWire::active_target({}), "ActiveTargets [null]");
        hide_effect(cs, cs.addr, client_key, sport_catalog()->effect_id("FISH_Player_IsFishing"));
        if (!s.fish->dead) sport_release_fish(&cs, client_key, *s.fish, why.c_str());
        sport_tell_lure(cs, client_key, s);   // taken at the hook: a death does not give it back
    }
    spdlog::info("[SportFishing] {}'s encounter is abandoned: {}{}", s.who, why,
                 s.lure_said.empty() ? std::string{} : "; " + s.lure_said);
    s = sf::SportSession{};
}

bool GameServer::sport_fishing_corpse_take(ClientState& cs, const std::string& client_key, const uint8_t* data, size_t data_len,
                               size_t pos, uint64_t payload_bits, bool single) {
    namespace emit = aoc::protocol::emit;
    if (sport_corpses_.empty()) return false;
    const size_t end = std::min(data_len * 8, pos + static_cast<size_t>(payload_bits));
    MobCorpse* corpse = nullptr;
    try {
        std::vector<emit::ItemStorageEventWire> events;
        if (single) events.push_back(emit::ItemStorageEventCodec::decode(data, end, pos));
        else events = emit::ItemStorageEventCodec::decode_loot_request(data, end, pos);
        if (!events.empty()) corpse = corpse_by_container(events.front().source.storage.ObjectId);
    } catch (const std::exception&) {
    }
    if (!corpse && cs.corpse_window) {
        const auto it = mob_corpses_.find(*cs.corpse_window);
        if (it != mob_corpses_.end()) corpse = &it->second;
    }
    if (!corpse || !sport_corpses_.count(corpse->actor)) return false;
    const auto state = character_states_.snapshot(client_key);
    if (!state) return true;
    const std::string& who = state->identity.name;
    if (!may_loot(*corpse, *state)) {
        spdlog::info("[SportFishing] {} takes from {}'s catch, which is {}'s; refused", who, corpse->creature, corpse->killer_name);
        return true;
    }
    if (refused_while_dead(cs, client_key, "loot")) return true;
    if (corpse_take_refused(cs, client_key, *state, *corpse)) return true;
    if (corpse->slots.empty()) return true;
    auto crate = corpse->slots.begin()->second.item;
    std::optional<aoc::items::InventorySnapshot> inventory;
    try {
        inventory = inventory_repository().load(state->identity.id);
    } catch (const std::exception& ex) {
        spdlog::warn("[SportFishing] Inventory of {} not read for the crate: {}", who, ex.what());
        return true;
    }
    if (!inventory) return true;
    if (inventory->equipment.contains(aoc::items::EquipSlot::CargoHold)) {
        send_trade_callout(cs, client_key, "Cannot pickup crate.  Only one crate may be carried.");
        spdlog::info("[SportFishing] {} cannot take {}: a crate is on the back already", who, item_display_name(crate.variant.item_id));
        return true;
    }
    aoc::items::EquipmentService::SlotGrant grant;
    try {
        postgres_inventory().with_reason({aoc::storage::pg::ItemReason::CorpseTake}, [&] {
            grant = equipment_service().place_equipped(state->identity.id, state->identity.class_name, kBackpackStorage.capacity,
                                                       crate, aoc::items::EquipSlot::CargoHold);
        });
    } catch (const std::exception& ex) {
        spdlog::warn("[SportFishing] {}'s crate could not go onto the back: {}", who, ex.what());
        return true;
    }
    aoc::net::world_state::CharacterEquipmentSync{character_states_, &equipment_service()}.apply(state->identity.id,
                                                                                                grant.inventory);
    const emit::FIntrepidNetworkGUID loot_actor{corpse->actor, corpse->wire.guids.loot.ServerId, corpse->wire.guids.loot.Randomizer};
    send_controller_rpc(cs, cs.addr, client_key, emit::ItemStorageEventCodec::kClientRemoveListenerFromStorage,
                        emit::ItemStorageEventCodec::encode_remove_listener(loot_actor));
    cs.corpse_window.reset();   // the 241 closed it
    // A crate taken out of a container sends no Drop Crate 213: KT pkt791 (probe P4, docs/trading.md "The Drop Crate button").
    if (!send_trade_storage_events(cs, cs.addr, client_key, *state, grant.before, grant.inventory))
        cs.equipment_restore_sent = false;
    if (drop_log_.running()) drop_log_.record(aoc::drop_log::Kind::CorpseTake, state->identity.id, corpse->creature, corpse->creature, aoc::drop_log::items_of(crate));
    corpse->slots.clear();
    corpse->emptied_at = std::chrono::steady_clock::now();
    auto& sport = sport_corpses_[corpse->actor];
    sport.close_at = sport_now() + sport_settings().corpse_close_after_take_ms / 1000.0;
    const auto measures = sport_crate_measures_.find(crate.id);
    spdlog::info("[SportFishing] {} takes {} onto the back from the {} ({}); the corpse goes in {:.0f} ms", who,
                 item_display_name(crate.variant.item_id), corpse->creature,
                 measures != sport_crate_measures_.end()
                     ? fmt::format("{:.6f} cm, {:.6f} kg", measures->second.first, measures->second.second)
                     : std::string("no measures"),
                 sport_settings().corpse_close_after_take_ms);
    refresh_item_casts(cs, cs.addr, client_key);
    return true;
}

bool GameServer::sport_fishing_open_crate_sale(ClientState& cs, const std::string& client_key, const std::string& who,
                                   const aoc::protocol::emit::FIntrepidNetworkGUID& vendor) {
    namespace emit = aoc::protocol::emit;
    const auto* catalog = sport_catalog();
    if (!catalog || !catalog->vendor_def()) return false;
    const auto state = character_states_.snapshot(client_key);
    if (!state) return true;
    std::optional<aoc::items::InventorySnapshot> inventory;
    try {
        inventory = inventory_repository().load(state->identity.id);
    } catch (const std::exception& ex) {
        spdlog::warn("[SportFishing] Inventory of {} not read for a crate sale: {}", who, ex.what());
        return true;
    }
    if (!inventory || !inventory->equipment.contains(aoc::items::EquipSlot::CargoHold)) {
        send_trade_callout(cs, client_key, "You carry no crate to sell.");
        spdlog::info("[SportFishing] {} asks the Sportfishing Vendor to buy a crate with nothing on the back", who);
        return true;
    }
    const auto& crate = inventory->equipment.at(aoc::items::EquipSlot::CargoHold);
    const auto fish = catalog->crate(crate.variant.item_id);
    if (!fish) {
        send_trade_callout(cs, client_key, "The Sportfishing Vendor buys fish crates only.");
        spdlog::info("[SportFishing] {} offers {} to the Sportfishing Vendor, which is no fish crate", who,
                     item_display_name(crate.variant.item_id));
        return true;
    }
    if (!sport_crate_weight(crate)) {
        send_trade_callout(cs, client_key, "The vendor cannot weigh this crate.");
        spdlog::info("[SportFishing] {}'s {} carries no FishWeight (custom data, request R10, or this run's record); "
                     "refused", who, item_display_name(crate.variant.item_id));
        return true;
    }
    emit::VendorCodec::CrateSellWindow window;
    window.vendor_def = catalog->vendor_def();
    window.vendor = vendor;
    window.counts = {{crate.variant.item_id, 0}};
    const auto parameters = emit::VendorCodec::crate_sell_window_parameters(window);
    if (!send_controller_rpc(cs, cs.addr, client_key, emit::VendorCodec::kClientOpenCrateSellWindow, parameters)) {
        spdlog::warn("[SportFishing] The fish crate sale could not be sent to {}", who);
        return true;
    }
    sport_crate_sales_[client_key] = SportCrateSale{window.vendor_def, vendor, crate.id, std::chrono::steady_clock::now()};
    spdlog::info("[SportFishing] {} opens the fish crate sale (ClientOpenCrateSellWindow, VendorDef {:#x}): {} weighing {:.6f} kg "
                 "pays {} copper", who, window.vendor_def, item_display_name(crate.variant.item_id), *sport_crate_weight(crate),
                 aoc::world::fishing::sport_crate_value(fish->species->value, *sport_crate_weight(crate)));
    return true;
}

bool GameServer::sport_fishing_vendor_transaction(ClientState& cs, const sockaddr_in& addr, const std::string& client_key,
                                      const aoc::world::CharacterSnapshot& state,
                                      const aoc::protocol::emit::VendorCodec::VendorTransaction& cart) {
    namespace emit = aoc::protocol::emit;
    const auto open = sport_crate_sales_.find(client_key);
    if (open == sport_crate_sales_.end() || open->second.vendor_def != cart.vendor_def) return false;
    const auto sale = open->second;
    sport_crate_sales_.erase(open);   // one 685 a window
    const auto* catalog = sport_catalog();
    const std::string& who = state.identity.name;
    const std::string& id = state.identity.id;
    const auto refuse = [&](const std::string& callout, const std::string& why) {
        send_trade_callout(cs, client_key, callout);
        spdlog::info("[SportFishing] {} is refused a fish crate sale: {}", who, why);
        return true;
    };
    if (!catalog) return true;
    if (cart.operation != emit::VendorCodec::kSell) return refuse("The sale window is closed.", "the cart is no sale");
    if (refused_while_dead(cs, client_key, "sell a crate")) return true;
    const auto distance = distance_to_trader(cs, sale.vendor.ObjectId);
    if (!distance || *distance > sport_settings().sale_reach_cm)
        return refuse("You are too far from the vendor.",
                      distance ? fmt::format("{:.0f} cm from the vendor", *distance) : std::string("where is not known"));
    std::optional<aoc::items::InventorySnapshot> inventory;
    try {
        inventory = inventory_repository().load(id);
    } catch (const std::exception& ex) {
        spdlog::warn("[SportFishing] Inventory of {} not read for a sale: {}", who, ex.what());
        return true;
    }
    if (!inventory || !inventory->equipment.contains(aoc::items::EquipSlot::CargoHold))
        return refuse("You carry no crate to sell.", "a 685 with nothing on the back");
    const auto crate = inventory->equipment.at(aoc::items::EquipSlot::CargoHold);
    const auto guid = emit::CharacterGuidCodec::parse(crate.id);
    if (cart.items.size() != 1 || !guid || cart.items[0] != *guid || crate.id != sale.crate)
        return refuse("Only the crate on your back can be sold.", "the cart names another crate");
    const auto fish = catalog->crate(crate.variant.item_id);
    const auto weight = sport_crate_weight(crate);
    if (!fish || !weight) return refuse("The vendor cannot weigh this crate.", "no fish crate, or no FishWeight");
    if (!stored_.wallet_restored(id))
        return refuse("Your purse could not be read; nothing was sold.", "the stored wallet was not read this session");
    const auto price = aoc::world::fishing::sport_crate_value(fish->species->value, *weight);
    // The crate and the payment in ONE transaction (docs/persistence.md "Database functions"): the crate's removal
    // saves the inventory with economy.adjust(+price) as its companion, so a sale that cannot be stored takes no crate
    // and pays no coin. The purse takes the stored balance after the commit.
    aoc::items::InventorySnapshot after;
    uint64_t purse = 0;
    try {
        purse = stored_.store_with_money(postgres_inventory(), id, copper_currency(), price, {aoc::storage::pg::MoneyReason::FishingSale}, [&] {
            postgres_inventory().with_reason({aoc::storage::pg::ItemReason::CrateSale}, [&] {
                after = equipment_service().remove_item(id, state.identity.class_name, kBackpackStorage.capacity, crate.id);
            });
        });
    } catch (const std::exception& ex) {
        // A verdict of the server stored nothing; a connection that died around the COMMIT may have stored the whole
        // sale and the exception cannot say which. The inventory's cache and the purse are read again and the containers
        // go out again, so a crate that was sold is not sold a second time from a stale cache.
        postgres_inventory().resync(id);
        reread_purse(cs, client_key, state);
        cs.equipment_restore_sent = false;
        return refuse("The vendor could not take the crate.",
                      std::string("the crate could not be taken or paid for: ") + ex.what());
    }
    aoc::net::world_state::CharacterEquipmentSync{character_states_, &equipment_service()}.apply(id, after);
    if (!send_trade_storage_events(cs, addr, client_key, state, *inventory, after)) cs.equipment_restore_sent = false;
    const bool called = send_controller_rpc(cs, addr, client_key, emit::VendorCodec::kClientShowCurrencyCallout,
                                            emit::VendorCodec::currency_callout_parameters(
                                                catalog->money_tier() ? catalog->money_tier() : emit::VendorCodec::kMoneyTier,
                                                price))
                            .has_value();
    if (const auto now = character_states_.snapshot(client_key)) replicate_wallet(cs, addr, client_key, *now);
    sport_crate_measures_.erase(crate.id);
    spdlog::info("[SportFishing] Crate sold by {}: {} {:.6f} kg -> {} copper (ceil({} + {} x {:.6f} x {})), {} in the purse{}",
                 who, item_display_name(crate.variant.item_id), *weight, price, fish->species->value.base,
                 fish->species->value.k, *weight, fish->species->value.weight_mult, purse,
                 called ? "" : " (the 266 callout could not be sent)");
    return true;
}

void GameServer::sport_install_hooks() {
    if (!sportfish_crate_sale_hook_)
        sportfish_crate_sale_hook_ = [this](ClientState& cs, const std::string& client_key, const std::string& who,
                                            const VendorSite& site, const aoc::world::VendorNpc&) -> bool {
            return sport_fishing_open_crate_sale(cs, client_key, who, site.actor);
        };
}

void GameServer::sport_track_grounds(ClientState& cs, const std::string& client_key) {
    namespace sf = aoc::world::fishing;
    namespace emit = aoc::protocol::emit;
    const auto& settings = sport_settings();
    auto& conn = cs.sport_fishing;
    const double now = sport_now();
    if (now < conn.next_tracking_at || !cs.position_current) return;
    conn.next_tracking_at = now + settings.ground_tracking_interval_s;
    sport_build_grounds();
    const auto* catalog = sport_catalog();
    std::set<size_t> in_range;
    if (settings.enabled && settings.tracking_on())
        for (size_t i = 0; i < sport_grounds_.size(); ++i)
            if (!sport_grounds_[i].expired(now) &&
                sf::sport_distance_2d(sport_grounds_[i].definition.center, *cs.position_current) <= settings.ground_tracking_range_cm)
                in_range.insert(i);
    sf::SportWire::Delta delta;
    // Keep the last accepted list until the delta goes out, so an expiry deletion can retry.
    auto tracked_items = conn.tracked;
    auto tracked_chum = conn.tracked_chum;
    std::vector<size_t> added, gone, changed;
    for (const auto& [index, item] : conn.tracked)
        if (!in_range.count(index)) { delta.deleted.push_back(item); gone.push_back(index); }
    for (const auto index : in_range) {
        const auto& ground = sport_grounds_[index];
        const auto known = conn.tracked.find(index);
        const auto sent = conn.tracked_chum.find(index);
        if (known != conn.tracked.end() && sent != conn.tracked_chum.end() && sent->second == ground.chummed_until) continue;
        uint32_t item = known != conn.tracked.end() ? known->second : conn.next_tracking_item++;
        (known != conn.tracked.end() ? changed : added).push_back(index);
        sf::SportWire::TrackedGround tracked;
        tracked.tracking_guid = ground.tracking_guid;
        tracked.x = ground.definition.center[0];
        tracked.y = ground.definition.center[1];
        tracked.z = ground.definition.center[2];
        tracked.variant = catalog->tracking_variant();
        tracked.map_icon = catalog->map_icon();
        tracked.map_icon_type = catalog->map_icon_type();
        tracked.chum_expiration = ground.chummed_until;
        delta.changed.emplace_back(item, sf::SportWire::tracking_item(tracked));
        tracked_items[index] = item;
        tracked_chum[index] = ground.chummed_until;
    }
    for (const auto index : gone) { tracked_items.erase(index); tracked_chum.erase(index); }
    if (settings.send_current_fishing_grounds && !settings.ground_actors) {
        const auto at = sport_ground_at(*cs.position_current);
        if (conn.in_ground && !at)
            sport_player_info(cs, client_key, sf::SportWire::player_info_fishing_grounds_empty(), "CurrentFishingGrounds []");
        conn.in_ground = at;
    }
    if (delta.deleted.empty() && delta.changed.empty()) return;
    const uint64_t component = allocate_player_block(client_key).base + kSportTrackingOffset;
    if (!conn.tracking_exported) {
        const auto pawn = pawn_reference(client_key);
        auto entry = emit::ExportEntry::asset(component, "ActorTrackingComponent");
        entry.outer = std::make_unique<emit::ExportEntry>();
        entry.outer->guid.ObjectId = pawn.object_id;
        entry.outer->guid.ServerId = pawn.server_id;
        entry.outer->guid.Randomizer = pawn.randomizer;
        std::vector<emit::ExportEntry> entries;
        entries.push_back(std::move(entry));
        emit::BunchWriter exports;
        emit::PackageMapExporter::write_export_section(exports, entries);
        if (!send_export_bunch(cs, cs.addr, client_key, kPawnChannel, exports)) {
            return;
        }
        conn.tracking_exported = true;
    }
    delta.key = conn.tracking_key + 1;
    delta.base = conn.tracking_key;
    if (!send_pawn_blocks(cs, cs.addr, client_key,
                          sf::SportWire::fields_block({component, 0, 0}, sf::SportWire::tracking_fields(delta)))) {
        spdlog::warn("[SportFishing] The fishing grounds could not be listed for {}", client_key);
        conn.next_tracking_at = now + 5.0;
        return;
    }
    conn.tracked = std::move(tracked_items);
    conn.tracked_chum = std::move(tracked_chum);
    conn.tracking_key = delta.key;
    spdlog::debug("[SportFishing] {}'s radar: {} ground(s) added, {} chummed anew, {} gone (key {}, {} listed)", client_key,
                  added.size(), changed.size(), gone.size(), delta.key, conn.tracked.size());
}

aoc::world::fishing::SportNetRef GameServer::sport_ground_actor(const aoc::world::fishing::SportGround& ground) {
    const auto known = sport_ground_actor_ids_.find(ground.tracking_guid);
    if (known != sport_ground_actor_ids_.end()) return known->second;
    const auto& g = ground.tracking_guid;
    const auto block = allocate_player_block(fmt::format("sportground:{:08x}{:08x}{:08x}{:08x}", g[0], g[1], g[2], g[3]));
    if (!block.is_valid()) return {};
    const aoc::world::fishing::SportNetRef actor{block.base, 60u, aoc::protocol::randomizer_for(block.base)};
    sport_ground_actor_ids_[ground.tracking_guid] = actor;
    return actor;
}

void GameServer::sport_ground_actors(ClientState& cs, const std::string& client_key) {
    namespace sf = aoc::world::fishing;
    namespace emit = aoc::protocol::emit;
    const auto& settings = sport_settings();
    auto& conn = cs.sport_fishing;
    if (!cs.position_current) return;
    const auto at = *cs.position_current;
    const double now = sport_now();
    bool has_pending_open = false;
    for (const auto& [guid, view] : conn.ground_views)
        if (!view.opened) { has_pending_open = true; break; }
    if (!has_pending_open && conn.ground_actors_version == sport_grounds_version_ && now < conn.ground_actors_next_at &&
        conn.ground_actors_at && sf::sport_distance_2d(*conn.ground_actors_at, at) < 250.0)
        return;
    bool retry_next_tick = false;
    double soonest_expiry = now + 0.25;
    std::map<sf::SportGuid, size_t> want;
    if (settings.enabled && settings.ground_actors)
        for (size_t i = 0; i < sport_grounds_.size(); ++i) {
            const auto& g = sport_grounds_[i];
            if (g.expired(now)) continue;
            if (sf::sport_distance_2d(g.definition.center, at) <= settings.ground_actor_range_cm) {
                want.emplace(g.tracking_guid, i);
                if (g.chummed_until > now && g.chummed_until < soonest_expiry) soonest_expiry = g.chummed_until;
                if (g.retired_at > now && g.retired_at < soonest_expiry) soonest_expiry = g.retired_at;
            }
        }

    // Expired (retail's lifespan or MaxFishHookedCount), out of range or gone: close and release.
    for (auto it = conn.ground_views.begin(); it != conn.ground_views.end();) {
        if (want.count(it->first)) { ++it; continue; }
        auto& view = it->second;
        const auto pending = sport_ground_deliveries_.find({client_key, view.actor});
        // Finish a started partial chain before closing it, as close_ship_parts does. An unsent open is cancelled.
        if (!view.opened && pending != sport_ground_deliveries_.end() && pending->second.next > 0) {
            if (!deliver_open(cs, client_key, view.channel, pending->second)) { retry_next_tick = true; ++it; continue; }
            view.opened = true;
            sport_ground_deliveries_.erase(pending);
        }
        if (view.opened && view.channel &&
            !send_channel_close(cs, cs.addr, client_key, view.channel, CloseKept::Kept)) {
            retry_next_tick = true;
            ++it;
            continue;
        }
        sport_ground_deliveries_.erase({client_key, view.actor});
        release_channel(cs, view.actor);
        spdlog::debug("[SportFishing] Ground actor {:#x} closes for {} (ch {}, {:08x}-{:08x})", view.actor, client_key,
                      view.channel, it->first[0], it->first[1]);
        it = conn.ground_views.erase(it);
    }

    // In range: opened, two a tick, delivered as the cargo crates are.
    int started = 0;
    for (const auto& [guid, index] : want) {
        const auto& ground = sport_grounds_[index];
        auto view = conn.ground_views.find(guid);
        if (view != conn.ground_views.end() && view->second.opened) continue;
        auto pending = view != conn.ground_views.end() ? sport_ground_deliveries_.find({client_key, view->second.actor})
                                                       : sport_ground_deliveries_.end();
        if (pending == sport_ground_deliveries_.end()) {
            if (started >= 2) { retry_next_tick = true; continue; }
            const auto actor = sport_ground_actor(ground);
            if (!actor.ObjectId || !cs.population_channels.may_open(actor.ObjectId)) { retry_next_tick = true; continue; }
            const auto channel = acquire_channel(cs, actor.ObjectId);
            if (!channel) {
                if (!conn.ground_channel_refused)
                    spdlog::warn("[SportFishing] No channel for a ground actor for {} (open {}, closing {})", client_key,
                                 cs.population_channels.open(), cs.population_channels.closing());
                conn.ground_channel_refused = true;
                retry_next_tick = true;
                break;
            }
            conn.ground_channel_refused = false;
            const auto& path = ground.definition.water == sf::SportWater::Fresh ? settings.ground_actor_class_fresh
                                                                                : settings.ground_actor_class_salt;
            const auto dot = path.rfind('.');
            sf::SportWire::GroundOpen open;
            open.actor = actor;
            open.package = path.substr(0, dot);
            open.cdo = "Default__" + path.substr(dot + 1);
            open.class_guid = aoc::net::NpcEmitter::asset_object_id(open.cdo + "@" + open.package);
            open.package_guid = aoc::net::NpcEmitter::asset_object_id(open.package);
            open.x = ground.definition.center[0];
            open.y = ground.definition.center[1];
            open.z = ground.definition.center[2];
            open.tracking_guid = ground.tracking_guid;
            open.chummed = ground.active(now);
            aoc::net::PopulationDelivery delivery;
            try {
                emit::BunchWriter payload;
                const auto exports_end = sf::SportWire::ground_open_payload(open, payload);
                bool reopen = false;
                const auto sequence = next_open_sequence(cs, channel, reopen);
                delivery.fragments = aoc::net::NpcEmitter::open_fragments(payload, exports_end, channel, sequence);
                delivery.reopen = reopen;
            } catch (const std::exception& ex) {
                spdlog::error("[SportFishing] The ground actor {} for {} could not be built: {}", sport_ground_label(index),
                              client_key, ex.what());
                release_channel(cs, actor.ObjectId);
                continue;
            }
            ++started;
            conn.ground_views[guid] = sf::SportConnection::GroundView{actor.ObjectId, channel, false, open.chummed};
            view = conn.ground_views.find(guid);
            pending = sport_ground_deliveries_.insert_or_assign({client_key, actor.ObjectId}, std::move(delivery)).first;
        }
        if (!deliver_open(cs, client_key, view->second.channel, pending->second)) {
            retry_next_tick = true;
            continue;   // the rest next tick
        }
        view->second.opened = true;
        sport_ground_deliveries_.erase(pending);
        spdlog::debug("[SportFishing] Ground actor {:#x} opens for {} on ch {}: {}{}", view->second.actor, client_key,
                      view->second.channel, sport_ground_label(index), view->second.chummed ? ", chummed" : "");
    }

    // bIsChummed when chum lands; expiration retires the actor above.
    for (auto& [guid, view] : conn.ground_views) {
        if (!view.opened) continue;
        const auto index = want.find(guid);
        if (index == want.end()) continue;
        const bool chummed = sport_grounds_[index->second].active(now);
        if (chummed == view.chummed) continue;
        if (!send_reliable_blocks(cs, cs.addr, client_key, view.channel,
                                  sf::SportWire::actor_block(sf::SportWire::ground_chummed(chummed)))) {
            retry_next_tick = true;
            continue;
        }
        view.chummed = chummed;
        spdlog::debug("[SportFishing] Ground actor {:#x} for {}: bIsChummed {}", view.actor, client_key, chummed);
    }

    // CurrentFishingGrounds: the open grounds the player stands in, nearest first.
    std::vector<std::pair<double, sf::SportNetRef>> inside;
    for (const auto& [guid, view] : conn.ground_views) {
        if (!view.opened) continue;
        const auto index = want.find(guid);
        if (index == want.end()) continue;
        const auto& g = sport_grounds_[index->second];
        const double distance = sf::sport_distance_2d(g.definition.center, at);
        if (distance <= settings.radius_for(g.definition.water))
            inside.emplace_back(distance, sf::SportNetRef{view.actor, 60u, aoc::protocol::randomizer_for(view.actor)});
    }
    std::sort(inside.begin(), inside.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    std::vector<sf::SportNetRef> grounds;
    std::vector<uint64_t> ids;
    for (const auto& [distance, ref] : inside) {
        grounds.push_back(ref);
        ids.push_back(ref.ObjectId);
    }
    if (ids != conn.current_grounds) {
        if (!sport_player_info(cs, client_key, sf::SportWire::player_info_fishing_grounds(grounds), "CurrentFishingGrounds")) {
            retry_next_tick = true;
        } else {
            spdlog::debug("[SportFishing] {}'s CurrentFishingGrounds: {} ground(s){}", client_key, ids.size(),
                          ids.empty() ? std::string{} : fmt::format(", first {:#x}", ids.front()));
            conn.current_grounds = std::move(ids);
        }
    }
    conn.ground_actors_version = sport_grounds_version_;
    conn.ground_actors_at = at;
    conn.ground_actors_next_at = retry_next_tick ? 0.0 : soonest_expiry;
}

void GameServer::tick_sport_fishing() {
    namespace sf = aoc::world::fishing;
    const auto* catalog = sport_catalog();
    if (!catalog) return;
    if (!sport_hooks_installed_) {
        sport_hooks_installed_ = true;
        sport_install_hooks();
    }
    const auto& settings = sport_settings();
    sport_build_grounds();
    const double now = sport_now();

    // Chum landing.
    for (auto it = sport_chum_throws_.begin(); it != sport_chum_throws_.end();) {
        if (it->due > now) { ++it; continue; }
        if (it->ground < sport_grounds_.size()) {
            auto& ground = sport_grounds_[it->ground];
            if (!ground.active(now) && !ground.expired(now)) {
                ground.chummed_until = it->due + settings.chum_duration_s;
                ground.chummed_by = it->who;
                spdlog::info("[SportFishing] Ground {} chummed by {} until {:.2f} ({:.0f} s, {})",
                             sport_ground_label(it->ground), it->who, ground.chummed_until, settings.chum_duration_s,
                             sf::sport_water_name(ground.definition.water));
                sport_mark_grounds_dirty();
            }
        }
        it = sport_chum_throws_.erase(it);
    }

    // Wake radar/actors as soon as a chummed ground transitions to expired.
    bool any_expired = false;
    bool newly_expired = false;
    for (auto& ground : sport_grounds_) {
        if (ground.expired(now)) {
            any_expired = true;
            if (ground.retired_at == 0.0) {
                ground.retired_at = ground.chummed_until;
                newly_expired = true;
            }
        }
    }
    if (newly_expired) sport_mark_grounds_dirty();

    // Retail Refill + ForceRespawnNumSpawns: expired or depleted area grounds relocate to a fresh non-overlapping
    // water cell after the area's RespawnTime (300 s salt / 150 s fresh); GM/observed grounds revive in place.
    if (any_expired) {
        const auto* water = water_volumes();
        const sf::SportNodeLookup sport_node_lookup = [this](std::string_view name) {
            return sport_lookup_city_node(city_node_catalog(), name);
        };
        const auto areas = sf::sport_effective_areas(*catalog, settings, nullptr, water, &sport_node_lookup);
        std::vector<int> live_per_area(areas.size(), 0);
        for (const auto& ground : sport_grounds_) {
            if (!ground.expired(now) && ground.area_index < live_per_area.size()) {
                ++live_per_area[ground.area_index];
            }
        }
        const auto water_ground = sport_water_ground(terrain(), node_platforms());
        const auto* ground_ptr = water_ground ? &*water_ground : nullptr;
        for (size_t i = 0; i < sport_grounds_.size(); ++i) {
            auto& ground = sport_grounds_[i];
            if (!ground.expired(now)) continue;
            const double respawn_s = settings.respawn_for(ground.definition.water, ground.area_respawn_s);
            const bool in_area = ground.area_index < areas.size();
            const bool force_refill = in_area && respawn_s > 0.0 && areas[ground.area_index].force_respawn > 0 &&
                                      live_per_area[ground.area_index] <= areas[ground.area_index].force_respawn;
            if (!ground.respawns(now, respawn_s) && !force_refill) continue;
            if (in_area) {
                const size_t ai = ground.area_index;
                const auto& area = areas[ai];
                auto replacement = sf::sport_spawn_in_area(area, ai, sport_grounds_, now, water,
                                                           sf::sport_min_separation_cm(area, settings), sport_dice_,
                                                           sport_ground_serial_, ground_ptr);
                if (replacement) {
                    const auto old_guid = ground.tracking_guid;
                    const std::string old_label = sport_ground_label(i);
                    ground = std::move(*replacement);
                    ++live_per_area[ai];
                    sport_release_ground_actor(old_guid);
                    spdlog::info("[SportFishing] Ground {} relocated to {} ({})", old_label, sport_ground_label(i),
                                 force_refill ? "force refill" : "respawn");
                    sport_mark_grounds_dirty();
                    continue;
                }
            }
            spdlog::info("[SportFishing] Ground {} stands again, {:.0f} s after retirement", sport_ground_label(i), respawn_s);
            ground.chummed_until = 0;
            ground.retired_at = 0;
            ground.hooked = 0;
            ground.chummed_by.clear();
            if (in_area) ++live_per_area[ground.area_index];
            sport_mark_grounds_dirty();
        }
    }

    // The sessions.
    std::vector<std::string> keys;
    for (const auto& [key, session] : sport_sessions_) keys.push_back(key);
    for (const auto& key : keys) {
        auto session = sport_sessions_.find(key);
        if (session == sport_sessions_.end()) continue;
        auto client = clients_.find(key);
        if (!client || client->phase < ClientState::CONNECTED) {
            sport_fishing_disconnect(key);
            continue;
        }
        auto& cs = *client;
        auto& s = session->second;
        if (!s.active()) {
            if (!s.fought || now >= s.fight_over_at) sport_sessions_.erase(session);
            continue;
        }
        std::optional<aoc::world::CharacterSnapshot> state;
        const auto ensure_state = [&]() -> bool {
            if (!state) state = character_states_.snapshot(key);
            return state.has_value();
        };
        std::optional<bool> is_dead;
        if (!s.character_id.empty()) is_dead = character_states_.dead(s.character_id);
        if (!is_dead) {
            if (!ensure_state()) { sport_fishing_disconnect(key); continue; }
            is_dead = state->dead;
        }
        if (*is_dead) {
            std::erase_if(sport_chum_throws_, [&](const SportChumThrow& t) { return t.client_key == key; });
            sport_abandon(cs, key, s, "the fisher died");
            continue;
        }
        // A cast the player stepped off (CancelOnMove: IsMoving, cast_cancel_on). A step on a deck counts too:
        // its based move stamps last_moved_at by its input (game_server_inbound.inl).
        if (s.phase == sf::SportPhase::Casting) {
            sf::SportMoveReading reading;
            const auto steady = std::chrono::steady_clock::now();
            reading.moving = aoc::abilities::moving(cs.last_moved_at, steady);
            if (cs.last_moved_at.time_since_epoch().count() != 0)
                reading.last_step_after_press_s = std::chrono::duration<double>(cs.last_moved_at - s.cast_pressed).count();
            if (cs.position_current) reading.moved_cm = sf::sport_distance_2d(*cs.position_current, s.cast_from);
            if (sf::sport_cast_moved(settings, reading)) {
                sport_end_cast(cs, key, s,
                               settings.cast_cancel_on == "distance"
                                   ? fmt::format("the fisher moved {:.0f} cm", reading.moved_cm.value_or(0))
                                   : fmt::format("the fisher moved ({:.2f} s after the press)",
                                                 reading.last_step_after_press_s),
                               /*cancel=*/true);
                continue;
            }
        }
        // The fish's open, if it did not all go out at once.
        if (s.fish && !s.fish->opened) {
            if (const auto pending = sport_deliveries_.find(key); pending != sport_deliveries_.end()) {
                if (sport_deliver_fish(cs, key, *s.fish, pending->second)) sport_deliveries_.erase(pending);
            }
        }
        if (s.fish) sport_watchers_deliver(s.fish->actor.ObjectId);
        // The line: too far from the fish, it escapes.
        if (s.fish && s.fish_on_line() && cs.position_current &&
            sf::sport_distance(*cs.position_current, s.fish->position) > s.line_limit) {
            sport_escape(cs, key, s, "the line");
        }
        size_t guard = 0;
        while (!s.due.empty() && s.due.begin()->first <= now && ++guard < 256) {
            const auto due = s.due.begin()->second;
            s.due.erase(s.due.begin());
            switch (due.event) {
            case sf::SportEvent::IsFishing:
                if (s.phase == sf::SportPhase::Casting && ensure_state()) {
                    aoc::abilities::AbilityEffect effect;
                    effect.id = catalog->effect_id("FISH_Player_IsFishing");
                    effect.name = "FISH_Player_IsFishing";
                    show_effect(cs, cs.addr, key, *state, effect, 0.0, /*endless=*/true);
                    if (const auto shown = cs.shown_buffs.find(effect.id); shown != cs.shown_buffs.end())
                        shown->second.follows = false;
                }
                break;
            case sf::SportEvent::HookRoll:
                if (s.phase == sf::SportPhase::Casting && ensure_state()) sport_hook_roll(cs, key, *state, s);
                break;
            case sf::SportEvent::CastTimeout:
                if (s.phase == sf::SportPhase::Casting) sport_end_cast(cs, key, s, "no bite");
                break;
            case sf::SportEvent::HookedMontage:
                if (s.cast_item && s.fish_on_line()) {
                    s.cast_item->montage = sport_montage(cs, key, catalog->hooked_montage());
                    s.cast_item->may_jump = true;
                    sport_update_player_item(cs, key, s.cast_item_id, *s.cast_item, "the hooked montage");   // sf12
                    // The angler's jump above is their connection only (#1746, #1775). Name the hooked montage
                    // explicitly: the catalog's step 0 is the cast, and a name lookup would put that pose back.
                    if (const auto& hooked = catalog->hooked_montage(); !s.cast_item->montage.empty() && hooked.exportable()) {
                        const aoc::abilities::CastSectionCatalog::Montage montage{hooked.name, hooked.path};
                        remote_players_.cast_jumped(clients_, cs.char_id, catalog->cast().name, 0, *s.cast_item, 0, &montage);
                    }
                }
                break;
            case sf::SportEvent::TargetFish:
                if (s.fish && s.fish_on_line())
                    sport_player_combat(cs, key, sf::SportWire::active_target(s.fish->actor), "ActiveTargets [fish]");
                break;
            case sf::SportEvent::HookCallout:
                if (s.fish && s.fish_on_line()) {
                    sport_callout(cs, key, catalog->hooked_callout(s.fish->size));   // sf14
                    SportFishChange change;
                    change.put.emplace_back("Economy_SportFish_DebugTimer",
                                            sport_fish_effect(*s.fish, "Economy_SportFish_DebugTimer", s.fish->character,
                                                              static_cast<float>(catalog->timing().debug_timer)));
                    sport_fish_change(cs, key, *s.fish, change, "the DebugTimer");   // sf15
                    if (settings.debug_timer_despawn) s.at(now + catalog->timing().debug_timer, sf::SportEvent::DebugTimer);
                }
                break;
            case sf::SportEvent::FacePlayer:
                if (s.fish && s.fish_on_line()) {
                    s.fish->yaw = sf::sport_yaw_towards(s.fish->position, sport_player_at(cs, s));
                    sport_fish_actor(cs, key, *s.fish, sf::SportWire::fish_movement(sport_movement(*s.fish), sport_timestamp()),
                                     "the fish turning");   // sf17
                }
                break;
            case sf::SportEvent::CastEnd:
                if (s.cast_item && s.fish_on_line()) {
                    s.cast_item->montage = {};
                    s.cast_item->may_jump = true;
                    sport_update_player_item(cs, key, s.cast_item_id, *s.cast_item, "the cast's end");   // sf16
                }
                break;
            case sf::SportEvent::Decision: sport_decision(cs, key, s, due.serial); break;
            case sf::SportEvent::ProblemEnd: sport_problem_end(cs, key, s, due.serial); break;
            case sf::SportEvent::ProblemEffectEnd: sport_problem_effect_end(cs, key, s, due.serial); break;
            case sf::SportEvent::PassiveStrain: sport_passive_strain(cs, key, s, due.serial); break;
            case sf::SportEvent::CounterTick:
                if (due.serial == s.counter_serial) {
                    if (ensure_state()) {
                        ++s.ticks_done;
                        sport_counter_tick(cs, key, *state, s);
                    }
                }
                break;
            case sf::SportEvent::Regen: sport_regen(cs, key, s); break;
            case sf::SportEvent::Move: sport_move(cs, key, s, due.serial); break;
            case sf::SportEvent::ExecuteFly:
            case sf::SportEvent::ExecuteGravity:
            case sf::SportEvent::ExecuteLand: sport_execute_step(cs, key, s, due.event); break;
            case sf::SportEvent::ExecuteCatch:
                if (s.phase == sf::SportPhase::Executing && ensure_state()) sport_catch(cs, key, *state, s, true);
                break;
            case sf::SportEvent::EscapeFish:
            case sf::SportEvent::EscapeTarget:
            case sf::SportEvent::EscapeClose:
                if (ensure_state()) sport_escape_step(cs, key, *state, s, due.event);
                break;
            case sf::SportEvent::CatchFollowUp:
                if (s.phase == sf::SportPhase::Caught) sport_catch_follow_up(cs, key, s);
                break;
            case sf::SportEvent::FightTimer:
                if (s.fish_on_line()) sport_escape(cs, key, s, "the fight timer");
                break;
            case sf::SportEvent::DebugTimer:
                if (s.fish_on_line()) {
                    sport_callout(cs, key, catalog->error_despawn_callout());
                    sport_abandon(cs, key, s, "the DebugTimer ran out with no problem");
                }
                break;
            case sf::SportEvent::LureCalloutGone:
            case sf::SportEvent::CorpseClose: break;
            }
            if (!s.active()) break;
        }
    }

    // The corpses: closed 30 ms after their crate is taken, or when mob_loot takes them away (unlooted).
    for (auto it = sport_corpses_.begin(); it != sport_corpses_.end();) {
        const bool lying = mob_corpses_.count(it->first) != 0;
        const bool due = it->second.close_at > 0 && now >= it->second.close_at;
        const bool expired = !lying || (settings.corpse_lifetime_s > 0 && now >= it->second.died_at + settings.corpse_lifetime_s);
        if (!due && !expired) { ++it; continue; }
        auto client = clients_.find(it->second.client_key);
        aoc::world::fishing::SportFish gone;
        gone.actor = {it->first, 60u, aoc::protocol::randomizer_for(it->first)};
        gone.channel = it->second.channel;
        gone.opened = true;
        gone.block_key = it->second.block_key;
        sport_release_fish(client, it->second.client_key, gone,
                           due ? "its crate taken" : "unlooted");
        it = sport_corpses_.erase(it);
    }

    // The lure callouts' 3 s.
    for (auto it = sport_callout_removals_.begin(); it != sport_callout_removals_.end();) {
        auto client = clients_.find(it->first);
        if (!client) { it = sport_callout_removals_.erase(it); continue; }
        auto& cs = *client;
        auto& pending = it->second;
        for (auto p = pending.begin(); p != pending.end();) {
            if (p->first > now) { ++p; continue; }
            const auto next = cs.callouts.next();
            const auto payload = aoc::protocol::emit::CalloutQueueCodec::remove_item(
                p->second, next.array_key, static_cast<uint32_t>(next.base_key));
            if (send_reliable_blocks(cs, cs.addr, it->first, kControllerChannel,
                                     controller_rpc_block(aoc::protocol::emit::CalloutCodec::kCalloutQueueReplicationField,
                                                          payload)))
                cs.callouts.added();
            p = pending.erase(p);
        }
        it = pending.empty() ? sport_callout_removals_.erase(it) : std::next(it);
    }

    // Every connection's radar, and its ground actors.
    if (settings.tracking_on() || !sport_grounds_.empty())
        for (auto& [key, cs] : clients_)
            if (cs.phase >= ClientState::CONNECTED && cs.world_bootstrap_complete) sport_track_grounds(cs, key);
    for (auto& [key, cs] : clients_)
        if (cs.phase >= ClientState::CONNECTED && cs.world_bootstrap_complete &&
            (!cs.sport_fishing.ground_views.empty() || !cs.sport_fishing.current_grounds.empty() ||
             (settings.enabled && settings.ground_actors && !sport_grounds_.empty())))
            sport_ground_actors(cs, key);
}

void GameServer::add_sport_fishing_commands(ChatCommandTable& table, ClientState& cs, const std::string& client_key) {
    (void)cs;
    table.add({"!sf", "<status|ground here [salt|fresh]|chum|hook [species] [small|medium|large]|problem <name>|strain <n>|bar|reload>",
               "sport fishing: grounds, chum, a forced bite or problem, the strain, the session",
               [this, client_key](const ChatCommandInvocation& in, const ChatCommandTable&) {
                   namespace sf = aoc::world::fishing;
                   const auto* catalog = sport_catalog();
                   if (!catalog) return in.reply("No sport fishing: design/sport-fishing.json was not read");
                   if (!sport_settings().gm_commands) return in.reply("!sf is switched off (config/sport-fishing.json gm_commands)");
                   const auto client = clients_.find(client_key);
                   if (!client) return in.reply("Not connected");
                   auto& me = *client;
                   const std::string verb = in.empty() ? "status" : in.arguments[0];
                   auto& s = sport_sessions_[client_key];
                   if (verb == "status") {
                       const auto at = me.position_current ? sport_ground_at(*me.position_current) : std::nullopt;
                       in.reply(fmt::format("{} grounds; you stand {}", sport_grounds_.size(),
                                            at ? "in " + sport_ground_label(*at) +
                                                     (sport_grounds_[*at].active(sport_now())
                                                          ? fmt::format(", chummed for {:.0f} s more",
                                                                        sport_grounds_[*at].chummed_until - sport_now())
                                                          : std::string(", not chummed"))
                                               : std::string("in no ground")));
                       if (!s.active()) return in.reply("No cast");
                       std::string fish = "no fish";
                       if (s.fish)
                           fish = fmt::format("{} {}: health {:.1f}/{:.0f}, strain {}, turns {}, problem {}",
                                              s.fish->species->name, sf::sport_size_name(s.fish->size), s.fish->health,
                                              s.fish->max_health, s.fish->strain, s.fish->execution_turns,
                                              s.problem >= 0 ? catalog->problems()[static_cast<size_t>(s.problem)].fish_ability
                                                             : std::string("none"));
                       return in.reply(fmt::format("{}, Power {:.0f}, {} roll(s); {}", sf::sport_phase_name(s.phase), s.power,
                                                   s.rolls, fish));
                   }
                   if (verb == "ground") {
                       if (!me.position_current) return in.reply("Where you stand is not known");
                       const bool fresh = in.size() > 2 && in.arguments[2] == "fresh";
                       sf::SportGround ground;
                       ground.definition.center = *me.position_current;
                       ground.definition.water = fresh ? sf::SportWater::Fresh : sf::SportWater::Salt;
                       ground.definition.set = "gm";
                       ground.definition.observed = false;
                       ground.area_respawn_s = fresh ? 150.0 : 300.0;
                       if (const auto* wv = water_volumes(); wv && !wv->empty()) {
                           if (const auto hit = wv->nearest(ground.definition.center[0], ground.definition.center[1],
                                                            ground.definition.center[2], 1500.0, {1000.0, 500.0});
                               hit && hit->box) {
                               ground.definition.center[2] = fresh ? hit->surface_z : hit->surface_z + 100.0;
                           }
                       }
                       ground.tracking_guid = sf::sport_ground_guid("", sport_dice_());
                       sport_build_grounds();
                       sport_grounds_.push_back(ground);
                       sport_mark_grounds_dirty();
                       spdlog::info("[SportFishing] A game master adds a {} ground at ({:.0f}, {:.0f}, {:.0f}) (!sf ground)",
                                    fresh ? "freshwater" : "saltwater", ground.definition.center[0], ground.definition.center[1],
                                    ground.definition.center[2]);
                       return in.reply(fmt::format("A {} fishing ground here, {:.0f} cm across; chum it (!sf chum)",
                                                   fresh ? "freshwater" : "saltwater",
                                                   2 * sport_settings().radius_for(ground.definition.water)));
                   }
                   if (verb == "chum") {
                       if (!me.position_current) return in.reply("Where you stand is not known");
                       const auto at = sport_ground_at(*me.position_current);
                       if (!at) return in.reply("You stand in no fishing ground (!sf ground here)");
                       auto& ground = sport_grounds_[*at];
                       ground.chummed_until = sport_now() + sport_settings().chum_duration_s;
                       ground.retired_at = 0;
                       ground.hooked = 0;
                       ground.chummed_by = "a game master";
                       sport_mark_grounds_dirty();
                       spdlog::info("[SportFishing] A game master chums {} (!sf chum)", sport_ground_label(*at));
                       return in.reply(fmt::format("Chummed for {:.0f} s: cast with a rod and a lure", sport_settings().chum_duration_s));
                   }
                   if (verb == "hook") {
                       // Only a running cast rolls: a forced bite set before it went with the cast's fresh
                       // session (or with the idle one the next tick).
                       if (s.phase != sf::SportPhase::Casting)
                           return in.reply(s.active() ? "A fish is on the line already"
                                                      : "Cast first: !sf hook forces the next hook roll of a cast");
                       std::string species = in.size() > 1 ? in.arguments[1] : std::string{};
                       std::optional<sf::SportFishSize> size;
                       for (size_t i = 1; i < in.size(); ++i)
                           for (const auto one : sf::kSportFishSizes) {
                               std::string word = std::string(sf::sport_size_name(one));
                               std::string arg = in.arguments[i];
                               for (auto& ch : word) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
                               for (auto& ch : arg) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
                               if (arg == word) { size = one; if (i == 1) species.clear(); }
                           }
                       if (!species.empty() && !catalog->species_named(species)) return in.reply("No species \"" + species + "\"");
                       s.forced_bite = std::make_pair(species, size);
                       return in.reply("The next hook roll bites" + (species.empty() ? std::string{} : ": " + species));
                   }
                   if (verb == "problem") {
                       if (in.size() < 2) return in.reply("!sf problem <SwimLeft|SwimRight|Run|Dive|Breach|Execute|Escape>");
                       const auto& name = in.arguments[1];
                       if (name != "Execute" && name != "Escape" && !catalog->problem_by_name(name))
                           return in.reply("No problem \"" + name + "\"");
                       if (s.phase != sf::SportPhase::Casting && s.phase != sf::SportPhase::Hooked &&
                           s.phase != sf::SportPhase::Fighting)
                           return in.reply(s.active() ? "The fish has no decision left to make"
                                                      : "Cast first: !sf problem sets a hooked fish's next decision");
                       s.forced_problem = name;
                       return in.reply("The fish's next decision: " + name);
                   }
                   if (verb == "strain") {
                       if (!s.fish || !s.fish_on_line()) return in.reply("No fish on the line");
                       const auto n = in.number(1);
                       if (!n) return in.reply("!sf strain <n>");
                       s.fish->strain = std::min<int>(static_cast<int>(*n), sport_settings().escape_strain_limit);
                       SportFishChange change;
                       sport_strain_change(*s.fish, change);
                       sport_fish_change(me, client_key, *s.fish, change, "a GM's strain");
                       if (sf::sport_escapes(s.fish->strain, sport_settings().escape_strain_limit))
                           sport_escape(me, client_key, s, "a game master");
                       return in.reply(fmt::format("Strain {}", s.fish->strain));
                   }
                   if (verb == "bar") {
                       if (!sport_settings().fishing_bar) return in.reply("The fishing bar is switched off (config/sport-fishing.json fishing_bar)");
                       return in.reply(sport_fishing_send_bar(me, client_key, "!sf bar")
                                           ? "The fishing bar's counters (bank 19, slots 0-4) sent"
                                           : "The fishing bar could not be sent");
                   }
                   if (verb == "reload") {
                       // The sessions and corpses point into the catalog: it is read again only when none is running.
                       bool running = !sport_corpses_.empty();
                       for (const auto& [key, session] : sport_sessions_) running = running || session.active();
                       if (running) {
                           sport_settings_written_.reset();
                           sport_settings();
                           return in.reply("config/sport-fishing.json read again; design/sport-fishing.json stays while a cast "
                                           "or a corpse is about");
                       }
                       sport_catalog_tried_ = false;
                       sport_catalog_.reset();
                       sport_settings_written_.reset();
                       sport_settings_.reset();
                       sport_grounds_built_ = false;
                       const bool read = sport_catalog() != nullptr;
                       sport_settings();
                       return in.reply(read ? "design/sport-fishing.json and config/sport-fishing.json read again"
                                            : "design/sport-fishing.json could not be read");
                   }
                   return in.reply("!sf status | ground here [salt|fresh] | chum | hook [species] [size] | problem <name> | "
                                   "strain <n> | bar | reload");
               }});
}

