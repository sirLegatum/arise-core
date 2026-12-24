// GameServer needs a live client, so these checks pin the two call sites the live round of 2026-10-08 found missing
// (docs/sport-fishing.md 11). Read from the source as test_class_pass_pins and test_atomic_call_sites do
// (AOC_REPO_ROOT); the rules themselves are held by test_sport_fishing_rules (sport_known_abilities) and
// test_corpse_reach (corpse_in_reach, corpse_window_closes).
//
//   * The counters' buttons were grey from the bite on: the five counters were in RecordsToLoad and on bar bank 19,
//     but not in KnownAbilities, and the client fails an ability it does not know (CanUseAbility protocol-ref,
//     AbilityInvalid). `loadout_for` now hands KnownAbilities through `with_sport_fishing_known`.
//   * A landed fish could not be taken: every F was refused "from 2057 cm, past 800" -- the client offers F on a
//     fish's corpse from farther than the 8 m a creature's is reached from. The fish's corpse now says its fisher
//     reaches it from anywhere, and the reach test asks.
//   * A loot window never closed when the player walked away or its corpse went (issue #207): the combat pass and the
//     places that end a corpse send the 241 (docs/mob-drops.md "Walked or taken away").
#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <string_view>

namespace {

std::string read_source(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        std::cerr << "test_sport_fishing_call_sites: cannot read " << path << "\n";
        std::exit(2);
    }
    std::ostringstream contents;
    contents << input.rdbuf();
    auto text = contents.str();
    text.erase(std::remove(text.begin(), text.end(), '\r'), text.end());   // a checkout with CRLF line ends reads the same: the "\n}\n" markers
    return text;
}

/// The source from `first` to the next `last`: one function, between the markers that open it and the next one.
std::string_view between(std::string_view source, std::string_view first, std::string_view last) {
    const auto begin = source.find(first);
    if (begin == std::string_view::npos) {
        std::cerr << "test_sport_fishing_call_sites: marker not found: " << first << "\n";
        std::exit(2);
    }
    const auto end = source.find(last, begin + first.size());
    if (end == std::string_view::npos) {
        std::cerr << "test_sport_fishing_call_sites: marker not found after it: " << last << "\n";
        std::exit(2);
    }
    return source.substr(begin, end - begin);
}

bool has(std::string_view where, std::string_view what) { return where.find(what) != std::string_view::npos; }

int failures = 0;

void pin(bool condition, const char* what) {
    if (condition) return;
    std::cerr << "test_sport_fishing_call_sites: FAILED: " << what << "\n";
    ++failures;
}

}  // namespace

int main() {
    const std::filesystem::path root = AOC_REPO_ROOT;
    const auto server = read_source(root / "src/net/game_server/game_server.cpp");
    const auto sport = read_source(root / "src/net/game_server/sport_fishing.cpp");
    const auto loot = read_source(root / "src/net/game_server/mob_loot.cpp");

    const auto passive = between(sport, "void GameServer::sport_passive_strain(", "void GameServer::sport_move(");
    pin(passive.find("s.counter_active()") < passive.find("f.strain ="),
        "passive strain refuses every running counter before any strain or confirmation");
    const auto counter_tick = between(sport, "void GameServer::sport_counter_tick(", "\n}\n");
    pin(counter_tick.find("!s.counter_active()") < counter_tick.find("sport_tick_outcome("),
        "counter ticks refuse a released hold even while its old wire ID remains");
    // #1832: a hold that runs out sends no held cancel; its last tick ends it, or the passive strain never comes back.
    pin(counter_tick.find("if (s.ticks_done >= catalog->timing().counter_ticks) s.counter_problem = -1;") <
            counter_tick.find("sport_tick_outcome("),
        "the counter's last tick ends the hold before the tick's own outcome");
    const auto requested_tick = between(sport, "void GameServer::sport_fishing_hit_request(", "void GameServer::sport_fishing_held_cancel(");
    pin(requested_tick.find("!s.counter_active()") < requested_tick.find("++s.ticks_done"),
        "client hit requests cannot continue a cancelled counter");
    const auto cancel_counter = between(sport, "void GameServer::sport_fishing_held_cancel(", "void GameServer::sport_fishing_disconnect(");
    pin(has(cancel_counter, "++s.counter_serial") && has(cancel_counter, "s.counter_problem = -1"),
        "held cancellation invalidates scheduled ticks and clears the active counter state");

    // What a character knows goes through the sport lane before it is sent: login, a skill, a weapon swap and every
    // other change all take it from loadout_for.
    const auto loadout = between(server, "GameServer::Loadout GameServer::loadout_for(", "GameServer::EquippedWeapons GameServer::weapons_of(");
    pin(has(loadout, "return {with_sport_fishing_known(loadout.abilities(character)),"),
        "loadout_for: KnownAbilities takes the counters with the sport cast");
    const auto known = between(sport, "std::vector<uint64_t> GameServer::with_sport_fishing_known(", "bool GameServer::sport_fishing_in_combat(");
    pin(has(known, "aoc::world::fishing::sport_known_abilities(std::move(known), *catalog)"),
        "with_sport_fishing_known: the rule is sport_rules.h's");
    pin(has(known, "!sport_settings().counters_known"), "with_sport_fishing_known: the switch turns it off");

    // The landed fish's corpse says its fisher reaches it from anywhere, and F on a corpse asks the corpse.
    const auto caught = between(sport, "MobCorpse corpse;", "mob_corpses_[f.actor.ObjectId] = std::move(corpse);");
    pin(has(caught, "corpse.killer_reaches_anywhere = true;"), "sport_catch: the fisher's own F is not measured");
    const auto interact = between(loot, "bool GameServer::handle_corpse_interact(", "emit::PlainStorageWireState storage{");
    pin(has(interact, "aoc::world::corpse_in_reach(distance, kCorpseReachCm, corpse->killer_id == state->identity.id,"),
        "handle_corpse_interact: the reach is corpse_reach.h's, for the killer by the corpse's own word");
    pin(has(interact, "corpse->killer_reaches_anywhere)"), "handle_corpse_interact: the corpse's flag is asked");
    pin(!has(interact, "if (distance > kCorpseReachCm)"), "handle_corpse_interact: no reach test beside the rule");
    // Anti-cheat (docs/anticheat.md "Reach"): the window is fail-closed -- a corpse with no body or a player with no place measures infinity,
    // which only a fisher who reaches from anywhere survives -- and a take is measured by the corpse's reach alone, as retail's (no "not open" answer).
    pin(has(interact, "corpse_distance(cs, npc)") && !has(interact, "if (npc && cs.position_current)"),
        "handle_corpse_interact: no body or no place is out of reach, not skipped");
    const auto take = between(loot, "void GameServer::handle_corpse_take(", "\n}\n");
    pin(has(take, "corpse_take_refused(cs, client_key, *state, *corpse)"), "handle_corpse_take: the player is within the corpse's reach");
    // The landed fish's crate is public after 60 s: its take asks the same rule (the fisher keeps the reach from anywhere the corpse says).
    const auto rule = between(loot, "bool GameServer::corpse_take_refused(", "\n}\n");
    pin(has(rule, "anticheat_tuning_.reach.enabled") && !has(rule, "corpse_window") &&
            has(rule, "aoc::world::corpse_in_reach(corpse_distance(cs, npc_combat().find(corpse.actor))") &&
            has(rule, "corpse.killer_reaches_anywhere"),
        "corpse_take_refused: the corpse's reach and the fisher's exception, not the window (retail has no \"not open\" answer), off with reach.enabled");
    pin(has(between(sport, "bool GameServer::sport_fishing_corpse_take(", "\n}\n"), "corpse_take_refused(cs, client_key, *state, *corpse)"),
        "sport_fishing_corpse_take: the fish's crate asks the same rule");
    pin(has(interact, "anticheat_tuning_.reach.enabled ||"), "handle_corpse_interact: the fail-closed reach is off with reach.enabled");

    // The loot window is shut by a 241 when the player left or the corpse went (issue #207), and forgotten wherever a 241 closed it already.
    pin(has(between(server, "interrupt_gathering_if_broken(cs, cs.addr, client_key);", "if (cooldown_probe_due)"),
            "close_corpse_window_if_left(cs, client_key);"),
        "the per-player combat pass: the loot window is looked at after the harvest check");
    const auto closer = between(loot, "void GameServer::close_corpse_window(", "\n}\n");
    pin(has(closer, "cs.corpse_window.reset();") && has(closer, "kClientRemoveListenerFromStorage"),
        "close_corpse_window: the 241, and the window forgotten whether or not it went");
    const auto left = between(loot, "void GameServer::close_corpse_window_if_left(", "\n}\n");
    pin(has(left, "aoc::world::corpse_window_closes(") && has(left, "close_corpse_window(cs, client_key, corpse,"),
        "close_corpse_window_if_left: corpse_reach.h's rule decides");
    const auto away = between(loot, "void GameServer::take_corpse_away(", "\n}\n");
    const auto closes = away.find("close_corpse_windows_on(");
    pin(closes != std::string_view::npos && closes < away.find("retire_population_corpse(") &&
            closes < away.find("let_go_of_population_view("),
        "take_corpse_away: the windows are shut before the actor is closed");
    pin(has(between(loot, "void GameServer::handle_close_loot(", "\n}\n"), "if (!container || (corpse && cs.corpse_window == corpse->actor)) cs.corpse_window.reset();") &&
            has(server, "handle_close_loot(cs, client_key,"),
        "handle_close_loot: a window the client shut is forgotten");
    const auto last = take.find("kClientRemoveListenerFromStorage");
    pin(last != std::string_view::npos && has(take, "cs.corpse_window.reset();") && last < take.find("cs.corpse_window.reset();"),
        "handle_corpse_take: the last item's 241 closed the window");
    const auto sport_take = between(sport, "bool GameServer::sport_fishing_corpse_take(", "\n}\n");
    pin(has(sport_take, "cs.corpse_window.reset();") &&
            sport_take.find("kClientRemoveListenerFromStorage") < sport_take.find("cs.corpse_window.reset();"),
        "sport_fishing_corpse_take: the crate's 241 closed the window");
    const auto released = between(sport, "void GameServer::sport_release_fish(", "\n}\n");
    pin(has(released, "close_corpse_windows_on(corpse->second, why);") &&
            released.find("close_corpse_windows_on(") < released.find("send_channel_close("),
        "sport_release_fish: the window shuts before the fish's channel does");

    pin(has(between(loot, "void GameServer::close_corpse_windows_on(", "\n}\n"), "cs.corpse_window == corpse.actor") &&
            has(between(loot, "void GameServer::close_corpse_windows_on(", "\n}\n"), "close_corpse_window(cs, key, corpse, why)"),
        "close_corpse_windows_on: every connection with the corpse's window open");
    pin(has(between(loot, "void GameServer::tick_mob_corpses()", "\n}\n"), "close_corpse_windows_on(corpse,"),
        "tick_mob_corpses: a corpse that stood up or went has its windows shut");
    pin(has(read_source(root / "src/net/game_server/loot_piles.cpp"), "else cs.corpse_window.reset();"),
        "loot_piles: a pile's 224 takes over the loot panel, so a corpse's window is forgotten");

    // Stage A: source-wiring pins only. They do not execute GameServer or prove client gameplay.
    const auto decision = between(sport, "void GameServer::sport_decision(", "\n}\n");
    pin(has(decision, "sf::sport_execute(f.health, f.max_health, settings.execute_threshold, settings.execute_after_turns,") &&
            has(decision, "f.execution_turns))") && has(decision, "return sport_execute(cs, client_key, s);"),
        "sport_decision: the production health rule and per-fish count decide execution");
    pin(decision.find("sf::sport_execute(") < decision.find("sport_uniform()"),
        "sport_decision: execution is decided before random problem selection");
    // Continuing attempts: source contracts ONLY, NOT runtime client proof.
    // Pressing another counter replaces its timer serial, not the session fish;
    // solved ticks subtract from that fish's current health and decisions use
    // its accumulated execution_turns (the rule above pins that final link).
    const auto counter = between(sport, "void GameServer::sport_counter(", "\n}\n");
    pin(has(counter, "const auto it = sport_sessions_.find(client_key);") &&
            has(counter, "auto& s = it->second;") && has(counter, "auto& f = *s.fish;"),
        "sport_counter: each press borrows the existing session and fish");
    pin(has(counter, "const uint32_t serial = ++s.counter_serial;") &&
            has(counter, "sf::SportEvent::CounterTick, serial)"),
        "sport_counter: a new counter attempt advances its own scheduled-tick serial");
    for (const auto reset : {"s = sf::SportSession", "s.fish.emplace(", "s.fish.reset(",
                              "f = sf::SportFish", "f.health =", "f.execution_turns ="})
        pin(!has(counter, reset), "sport_counter: no direct fish/session/health/critical-history reset on a press");
    const auto stage_a_counter_tick = between(sport, "void GameServer::sport_counter_tick(", "\n}\n");
    pin(has(stage_a_counter_tick, "auto& f = *s.fish;") && has(stage_a_counter_tick, "f.health = std::max(0.0, f.health - damage);"),
        "sport_counter_tick: solved damage continues from the existing fish health");
    const auto dispatch_tick = between(sport, "case sf::SportEvent::CounterTick:", "case sf::SportEvent::Regen:");
    pin(has(dispatch_tick, "if (due.serial == s.counter_serial)") &&
            has(dispatch_tick, "sport_counter_tick(cs, key, *state, s);"),
        "tick_sport_fishing: only the current counter's serial damages the same session fish");
    const auto player_at = between(sport, "std::array<double, 3> GameServer::sport_player_at(", "\n}\n");
    pin(has(player_at, "return cs.position_current ? *cs.position_current : s.cast_from;"),
        "sport_player_at: current position wins; cast origin is only a missing-position fallback");
    const auto execute = between(sport, "void GameServer::sport_execute(", "\n}\n");
    pin(has(execute, "const auto player = sport_player_at(cs, s);") && has(execute, "item.has_placement = true;") &&
            has(execute, "item.place_x = player[0];") && has(execute, "item.place_y = player[1];") &&
            has(execute, "item.place_z = player[2];"),
        "sport_execute: ability placement uses the fisher's current point, not the cast origin");
    const auto flight = between(sport, "void GameServer::sport_execute_step(", "\n}\n");
    pin(has(flight, "const auto player = sport_player_at(cs, s);") &&
            has(flight, "f.position = {player[0] - 150.0 * std::cos(facing), player[1] - 150.0 * std::sin(facing), player[2]};"),
        "sport_execute_step: the delayed flight samples current position again, 150 cm behind current facing");
    const auto cancel = between(sport, "void GameServer::sport_end_cast(", "\n}\n");
    pin(has(cancel, "item.montage = {};") && has(cancel, "item.may_jump = !cancel;") &&
            has(cancel, "if (cancel) item.branch_predicted = false;") &&
            has(cancel, "end_ability(cs, cs.addr, client_key, catalog->cast().id);") &&
            has(cancel, "send_client_end_ability(cs, cs.addr, client_key, *s.cast_client_instance);") &&
            cancel.find("item.may_jump = !cancel;") < cancel.find("sport_update_player_item("),
        "sport_end_cast: movement cancellation clears predicted flag, deletes cast item, and sends ClientEndAbility (#2014)");
    pin(has(cancel, "sf::SportWire::player_info_sport_fishing(false)") &&
            has(cancel, "hide_effect(cs, cs.addr, client_key, catalog->effect_id(\"FISH_Player_IsFishing\"))") &&
            has(cancel, "s = sf::SportSession{};"),
        "sport_end_cast: fishing info, effect and pending session timeline are cleared");
    pin(!has(cancel, "position_current =") && !has(cancel, "move_player(") && !has(cancel, "teleport("),
        "sport_end_cast: no direct pawn-position reset in the cancellation function");
    const auto movement = between(sport, "if (s.phase == sf::SportPhase::Casting) {\n            sf::SportMoveReading reading;",
                                  "// The fish's open, if it did not all go out at once.");
    pin(has(movement, "reading.moving = aoc::abilities::moving(cs.last_moved_at, steady);") &&
            has(movement, "sf::sport_cast_moved(settings, reading)") &&
            has(movement, "sport_end_cast(cs, key, s,") && has(movement, "/*cancel=*/true)"),
        "tick_sport_fishing: a movement cancellation explicitly selects the no-jump branch");

    // Death map marker only: no corpse/drop assertions or changes belong to this stage.
    const auto death = between(server, "void GameServer::settle_player_death(", "case Action::SendDead:");
    const auto marker = between(death, "case Action::SendLocation:", "        break;");
    pin(has(marker, "if (cs.position_current)") && has(marker, "const auto& at = *cs.position_current;"),
        "death marker: current known death position is read, not a login/spawn point");
    pin(has(marker, "send_pawn_rpc(cs, addr, client_key, kClientSetLastDeathLocation,") &&
            has(marker, "emit::LastDeathLocationCodec::parameters(at[0], at[1], at[2])"),
        "death marker: the existing ClientSetLastDeathLocation path sends all three coordinates");
    pin(death.find("desummon_mount(cs, client_key,") < death.find("case Action::SendLocation:"),
        "death marker: mount put-away precedes sampling the rider's death position");

    // Round 11 (reports 17 and 20): every character wearing the starter's rod saw the five counter keys, because
    // every full bar carried bank 19. Retail fills bank 19 at the hook (HookFish) and keeps it; the full bar goes
    // out as stored, the bite stores and hands over the counters, the cast no longer sends them.
    const auto bar_default = between(sport, "std::vector<aoc::protocol::emit::ActionbarSlot> GameServer::sport_fishing_bar_default(", "\n}\n");
    const auto on_hook = bar_default.find("if (sport_settings().fishing_bar_on_hook()) {");
    pin(on_hook != std::string_view::npos && bar_default.find("return bar;", on_hook) < bar_default.find("sport_with_fishing_bar("),
        "sport_fishing_bar_default: with fishing_bar_at \"hook\" the full bar goes out as stored, nothing added");
    // The switch off sends none, not the ones a hook stored either (they stay in the stored bar).
    const auto off = bar_default.find(
        "if (!sport_settings().enabled || !sport_settings().fishing_bar) return sf::sport_without_fishing_bar(std::move(bar), fishing);");
    pin(off != std::string_view::npos && off < on_hook,
        "sport_fishing_bar_default: fishing_bar false (or sport fishing off) takes the stored counters out of the bar");
    const auto hook_bar = between(sport, "void GameServer::sport_fishing_hook_bar(", "\n}\n");
    pin(has(hook_bar, "!settings.fishing_bar_on_hook()) return;") && has(hook_bar, "sf::sport_fishing_bar_missing(bar, fishing)") &&
            has(hook_bar, "bar = std::move(filled);") && has(hook_bar, "stored_.save_actionbar(state.identity.id);") &&
            has(hook_bar, "sport_fishing_send_bar(cs, client_key, \"the hook\");"),
        "sport_fishing_hook_bar: the counters kept in the stored bar and handed over, on with \"hook\" only");
    const auto bite = between(sport, "void GameServer::sport_bite(", "\n}\n");
    pin(has(bite, "sport_fishing_hook_bar(cs, client_key, state);") &&
            bite.find("player_info_hooked_fish(") < bite.find("sport_fishing_hook_bar("),
        "sport_bite: HookFish's bar step after HookedFish");
    const auto cast = between(sport, "void GameServer::sport_cast(", "\n}\n");
    pin(has(cast, "if (!settings.fishing_bar_on_hook() && !cs.sport_fishing.fishing_bar_sent)"),
        "sport_cast: the first cast sends the counters only with fishing_bar_at \"every_bar\"");
    // #1746 / #1775: the watchers' cast starts in sport_confirm_player and ends in sport_update_player_item on a null
    // montage (both pinned below), so the cast, its end and the CastEnd tick relay nothing a second time.
    pin(!has(cast, "remote_players_.cast_started("), "sport_cast: the watchers' cast starts once, in sport_confirm_player");
    pin(!has(cancel, "remote_players_.cast_ended(") && cancel.find("item.montage = {};") < cancel.find("sport_update_player_item("),
        "sport_end_cast: the nulled montage ends the watchers' cast, once");
    const auto hooked = between(sport, "case sf::SportEvent::HookedMontage:", "case sf::SportEvent::TargetFish:");
    pin(has(hooked, "remote_players_.cast_jumped(clients_, cs.char_id, catalog->cast().name, 0, *s.cast_item, 0,"),
        "HookedMontage: observers jump onto the hooked montage");
    const auto cast_end = between(sport, "case sf::SportEvent::CastEnd:", "case sf::SportEvent::Decision:");
    pin(!has(cast_end, "remote_players_.cast_ended(") && has(cast_end, "s.cast_item->montage = {};"),
        "CastEnd: the nulled montage ends the watchers' cast, once");
    pin(has(between(sport, "bool GameServer::sport_fishing_send_bar(", "\n}\n"), "aoc::world::fishing::sport_fishing_bar_free(stored,"),
        "sport_fishing_send_bar: a counter the stored bar keeps is handed over, a player's own is not");
    pin(has(between(server, "void GameServer::push_actionbar(", "\n}\n"),
            "auto slots = sport_fishing_bar_default(cs, mount_bar_default(firing_slots(bar)));"),
        "push_actionbar: the bank 19 decision is sport_fishing_bar_default's");

    // Chum tag validation, double-chum guard, freshwater Lawless_Buff gating, and monotonic MaxFishHookedCount.
    const auto consumables = read_source(root / "src/net/game_server/consumables.cpp");
    const auto item_cast = between(consumables, "std::optional<GameServer::ItemCastUse> GameServer::item_cast_for(", "\n}\n");
    pin(has(item_cast, "sport_fishing_requirement(client_key, state, *definition, used->variant.item_id)"),
        "item_cast_for: validates the resolved chum item's water tag before use_item_cast consumes it");
    const auto req = between(sport, "std::optional<bool> GameServer::sport_fishing_requirement(", "\n}\n");
    pin(has(req, "sport_ground_in_flight(*ground)") && has(req, "catalog->chum(item_id)") &&
            has(req, "g.active(now)"),
        "sport_fishing_requirement: checks overlapping active grounds, water tag, and in-flight chum throws");
    pin(has(bite, "settings.fish_lawless_buff && ground.definition.water == sf::SportWater::Salt"),
        "sport_bite: Lawless_Buff applies only to saltwater fish, not inland freshwater lakes");
    pin(has(bite, "++ground.hooked;") && has(bite, "ground.retired_at = now;"),
        "sport_bite: monotonically increments FishHooked and retires ground at max_fish_hooked");
    pin(!has(sport, "--sport_grounds_[s.ground].hooked"),
        "sport_fishing: never decrements FishHooked on catch, escape, abandon, or disconnect");
    pin(has(cast, "if (candidate.expired(now)) continue;"),
        "sport_cast: standing fallback skips expired grounds even when require_chum is false");

    // The lure relog exploit (2026-12-07): the lure was taken only at the catch and the escape's close, so a relog
    // during the fight or the critical catch's 1.94 s leap released the fish with the lure kept. Retail loses it on
    // every hooked encounter (docs/sport-fishing.md 4, sf43/sf75): it is taken and stored at the hook, before the
    // fish reaches the client and before the hook's XP; the ends only tell it, and the ways out store nothing back.
    const auto lure_take = between(sport, "bool GameServer::sport_take_lure(", "\n}\n");
    pin(has(lure_take, "equipment_service().take_equipped(") && lure_take.find("take_equipped(") < lure_take.find("s.lure_taken = before;"),
        "sport_take_lure: the lure is stored taken before the session says so");
    pin(has(bite, "if (!sport_take_lure(cs, state, s)) {") &&
            bite.find("sport_take_lure(") < bite.find("sport_deliver_fish(") &&
            bite.find("sport_take_lure(") < bite.find("player_info_hooked_fish(") &&
            bite.find("sport_take_lure(") < bite.find("grant_artisan_xp(") &&
            bite.find("sport_take_lure(") < bite.find("s.phase = sf::SportPhase::Hooked;"),
        "sport_bite: the lure is taken before the fish is shown, hooked or anything granted; no take, no hook");
    std::size_t takes = 0;
    for (auto at = sport.find("take_equipped("); at != std::string::npos; at = sport.find("take_equipped(", at + 1)) ++takes;
    pin(takes == 1, "sport_fishing.cpp: sport_take_lure is the one place a lure comes off");
    const auto catch_ = between(sport, "void GameServer::sport_catch(", "\n}\n");
    const auto escape_step = between(sport, "void GameServer::sport_escape_step(", "\n}\n");
    const auto abandon = between(sport, "void GameServer::sport_abandon(", "\n}\n");
    const auto disconnect = between(sport, "void GameServer::sport_fishing_disconnect(", "\n}\n");
    pin(has(catch_, "sport_tell_lure(cs, client_key, s);") && catch_.find("sport_tell_lure(") < catch_.find("grant_artisan_xp("),
        "sport_catch: the lure told before the catch's XP and crate");
    pin(has(escape_step, "sport_tell_lure(cs, client_key, s);"), "sport_escape_step: the escape tells the lure");
    pin(has(abandon, "sport_tell_lure(cs, client_key, s);"), "sport_abandon: a death tells the lure, it does not give it back");
    for (const auto& [name, body] : {std::pair{"sport_catch", catch_}, std::pair{"sport_escape_step", escape_step},
                                     std::pair{"sport_abandon", abandon}, std::pair{"sport_fishing_disconnect", disconnect}}) {
        const bool stores = has(body, "sport_take_lure(") || has(body, "equipment_service()") || has(body, "inventory_repository()") ||
                            has(body, "place_equipped(") || has(body, "add_item(");
        if (stores) std::cerr << "test_sport_fishing_call_sites: " << name << " stores an item\n";
        pin(!stores, "the encounter's ends and the ways out take or give back no lure (only the hook does)");
    }
    const auto tell = between(sport, "void GameServer::sport_tell_lure(", "\n}\n");
    pin(!has(tell, "take_equipped(") && !has(tell, "equipment_service()"), "sport_tell_lure stores nothing");
    // #1775: the players watching an angler saw no cast, no line and no counters. The angler's own items reach them
    // as any ability use's do (RemotePlayers::cast_started / cast_jumped / cast_ended, docs/remote-players.md "Casts").
    const auto confirm = between(sport, "uint32_t GameServer::sport_confirm_player(", "\n}\n");
    pin(confirm.find("cs.active_ability_items[ability.ability_id] = item;") <
                confirm.find("remote_players_.cast_started(clients_, cs.char_id, name, 0, ability, 0, &montage);"),
        "sport_confirm_player: the watchers are shown the cast or counter once the angler's own item went out");
    pin(has(between(sport, "void GameServer::sport_update_player_item(", "\n}\n"),
            "if (ability.montage.empty()) remote_players_.cast_ended(clients_, cs.char_id, ability.ability_id, item);"),
        "sport_update_player_item: a null montage ends the item on the watchers' views");
    pin(has(cast, "sport_confirm_player(cs, client_key, cast, catalog->cast().name, catalog->cast().montage);"),
        "sport_cast: the watchers play the cast's own montage");
    pin(has(between(sport, "case sf::SportEvent::HookedMontage:", "case sf::SportEvent::TargetFish:"),
            "remote_players_.cast_jumped(clients_, cs.char_id, catalog->cast().name, 0, *s.cast_item, 0, &montage);"),
        "tick_sport_fishing: the hooked montage reaches the watchers as a jump onto it");
    // #1775, the fish: the players watching at the hook are opened the fisher's own open (the fisher their body), and
    // every later block of the fish goes to them too, or the watcher is closed out; the fish's release closes them.
    pin(has(bite, "sport_open_fish_to_watchers(cs, fish, open);") &&
            bite.find("sport_deliver_fish(cs, client_key, fish, delivery)") < bite.find("sport_open_fish_to_watchers("),
        "sport_bite: the watchers are opened the fish after its fisher");
    const auto to_watchers = between(sport, "void GameServer::sport_open_fish_to_watchers(", "\n}\n");
    pin(has(to_watchers, "if (!sport_settings().fish_to_watchers || fisher.char_id.empty()) return;") &&
            has(to_watchers, "if (view == cs.remote_player_views.end() || !view->second.opened) continue;") &&
            has(to_watchers, "open.actor.fisher = *body;") &&
            to_watchers.find("sport_montage(cs, key, ability.montage);") < to_watchers.find("fish_open_payload(open, payload)"),
        "sport_open_fish_to_watchers: switch, a complete view of the fisher, its montages exported before the open");
    const auto fish_blocks = between(sport, "bool GameServer::sport_fish_blocks(", "\n}\n");
    pin(fish_blocks.find("if (!fish.opened || !fish.channel) return false;") <
                fish_blocks.find("sport_watchers_send(fish, blocks, /*reliable=*/true, what);"),
        "sport_fish_blocks: a block the fisher is sent reaches the watchers, none before the fisher's open");
    const auto watchers_send = between(sport, "void GameServer::sport_watchers_send(", "\n}\n");
    pin(has(watchers_send, "lost.push_back(key);") &&
            has(watchers_send, "for (const auto& key : lost) sport_watchers_close(fish.actor.ObjectId, key, what);"),
        "sport_watchers_send: a watcher a reliable block cannot reach is closed out, never left a delta short");
    pin(has(between(sport, "void GameServer::sport_release_fish(", "\n}\n"), "sport_watchers_close(fish.actor.ObjectId, \"\", why);"),
        "sport_release_fish: the watchers' fish closes with the fisher's");

    // #1875 / #1912: fish depth clamp, Breach resurfacing, distance-forced Breach under 80 m, and no back-to-back Runs without a reel.
    pin(has(decision, "settings.breach_return_distance_cm, block_run") &&
            has(decision, "if (problem->reel()) s.runs_since_reel = 0;") &&
            has(decision, "else if (problem->fish_ability == sf::kSportRunProblem) ++s.runs_since_reel;"),
        "sport_decision: enforces breach_return_distance_cm and max_runs_without_reel");
    const auto move = between(sport, "void GameServer::sport_move(", "\n}\n");
    pin(has(move, "settings.max_dive_depth_cm") && has(move, "sf::sport_resurface_step(f.position[2], f.surface_z,"),
        "sport_move: clamps dive depth with max_dive_depth_cm and resurfaces during Breach");
    const auto fishing_lvl = between(sport, "int GameServer::sport_fishing_level(", "\n}\n");
    pin(has(fishing_lvl, "it == state.leveling_experience.end() ? 0"),
        "sport_fishing_level: 0-XP character resolves through level_for(0) (level 1)");

    // Configurable extra_population_areas: effective areas and terrain floor validation wired into both ground build and tick refill.
    const auto water_ground_fn = between(sport, "std::optional<aoc::world::WaterGroundAt> sport_water_ground(", "\n}\n");
    pin(has(water_ground_fn, "if (terrain.empty()) return std::nullopt;") &&
            has(water_ground_fn, "aoc::world::water_floor_at(terrain, &platforms, x, y)"),
        "sport_water_ground: delegates floor queries to aoc::world::water_floor_at when terrain is loaded");
    const auto node_lookup_fn = between(sport, "std::optional<std::array<double, 2>> sport_lookup_city_node(", "\n}\n");
    pin(has(node_lookup_fn, "nodes.matching(\"Verra_World_Master\"") &&
            has(node_lookup_fn, "std::isfinite(x)") && has(node_lookup_fn, "std::isfinite(y)"),
        "sport_lookup_city_node: resolves Verra_World_Master city nodes with finite-coordinate guard");
    const auto build_grounds = between(sport, "void GameServer::sport_build_grounds(", "\n}\n");
    pin(has(build_grounds, "sport_node_lookup") &&
            has(build_grounds, "sport_lookup_city_node(city_node_catalog(), name)") &&
            has(build_grounds, "sf::sport_effective_areas(*catalog, settings, &skipped_extra_messages, water, &sport_node_lookup)") &&
            has(build_grounds, "if (!settings.inferred_grounds || catalog->areas().empty())") &&
            has(build_grounds, "sport_water_ground(terrain(), node_platforms())") &&
            has(build_grounds, "sf::sport_point_in_area(area, old.definition.center)") &&
            has(build_grounds, "sf::sport_water_point_valid(") &&
            has(build_grounds, "area.min_shore_distance_cm, area.min_edge_distance_cm") &&
            has(build_grounds, "sport_refit_kept_ground(kept, areas[matched], matched, matched_z)") &&
            has(build_grounds, "sport_ground_serial_, ground_ptr)"),
        "sport_build_grounds: wires sport_node_lookup, sport_effective_areas, empty-catalog fallback, terrain floor, and clearance hot-reload validation");
    const auto tick_refill = between(sport, "void GameServer::tick_sport_fishing(", "// The sessions.");
    pin(has(tick_refill, "sport_node_lookup") &&
            has(tick_refill, "sport_lookup_city_node(city_node_catalog(), name)") &&
            has(tick_refill, "sf::sport_effective_areas(*catalog, settings, nullptr, water, &sport_node_lookup)") &&
            has(tick_refill, "sport_water_ground(terrain(), node_platforms())") &&
            has(tick_refill, "sport_ground_serial_, ground_ptr)"),
        "tick_sport_fishing: relocates expired/depleted grounds across sport_effective_areas with node lookup and terrain floor callback");

    if (failures) {
        std::cerr << "test_sport_fishing_call_sites: " << failures << " pin(s) failed\n";
        return 1;
    }
    std::cout << "test_sport_fishing_call_sites: source wiring pins hold (not gameplay tests)\n";
    return 0;
}
