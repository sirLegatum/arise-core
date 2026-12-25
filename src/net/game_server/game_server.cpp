// ============================================================================
//  net/game_server/game_server.cpp
//
//  GameServer's member bodies (game_server.h holds the class and its .inl
//  fragments). Everything else sees the server through game_server_control.h.
//
//  Compiled as FOUR translation units: game_server_part1.cpp .. part4.cpp each
//  define AOC_GS_PART and include this file, and the `#if AOC_GS_IN(n)` guards
//  at the four region markers keep one region per part. Why: as one TU the
//  file took 6 minutes at -O3 (86 % optimizer, GCC -ftime-report 2026-10-17),
//  twice per develop pipeline, and never hit ccache because every merge
//  touches it. Four parts compile beside each other, and a change inside one
//  region leaves the other three parts' preprocessed text unchanged, so ccache
//  serves them. The file stays one file: the source-pin tests read it as text.
// ============================================================================
#include "net/game_server/game_server.h"   // first: winsock order on Windows
#include "features/nodes/wire/mayor_message_codec.h"
#include "features/nodes/data/node_roles_projection.h"
#include "net/connection/periodic_keepalive.h"
#include "net/connection/upkeep_cadence.h"
#include "net/rpc/rpc_block_bounds.h"
#include "features/elections/wire/mayor_election_rpc_codec.h"
#include "protocol/emit/actor_content_block.h"
#include "net/connection/predicted_use_end.h"
#include "protocol/emit/commission_board_codec.h"
#include "net/character/granted_passives.h"
#include "net/character/character_preferences.h"
#include "protocol/tools/replay_property_patcher.h"
#include "net/connection/reliable_trace.h"
#include "features/chat_ignore/wire/chat_ignore_codec.h"
#include "abilities/aim_reach.h"
#include "net/game_server/player_moving.h"
#include "features/caravans/net/caravan_relic_recovery.h"
#include "features/nodes/net/node_relic_delivery.h"
#include "features/nodes/net/relic_caravan_eligibility.h"
#include "features/nodes/data/node_level_names.h"
#include "features/plots/net/own_stations.h"
#include "abilities/cleric_targeting.h"
#include "abilities/pet_landings.h"
#include "abilities/held_charge.h"
#include "features/combat/data/held_press.h"
#include "abilities/basic_attack_wait.h"
#include "abilities/skill_purchase_rules.h"
#include "abilities/stamina_regen_gate.h"
#include "features/guilds/data/guild_effects.h"
#include "world/lingering_zone_placement.h"
#include "world/stealth_state_probe.h"
#include "features/pvp/data/corruption_rules.h"
#include "features/pvp/data/opt_in_protection.h"
#include "features/accounts/net/game_token_resolver.h"
#include "features/metrics/data/server_metrics.h"
#include "features/combat/wire/resurrection_codec.h"
#include "features/combat/data/unit_cast_target_rule.h"
#include "features/combat/data/step_to_target.h"
#include "features/combat/net/friendly_target_order.h"
#include "features/combat/net/friendly_heal_chain.h"
#include "features/actionbar/net/actionbar_updates.h"
#include "net/character/actionbar_placement.h"
#include "net/connection/callout_send.h"
#include "net/connection/entry_tickets.h"
#include "net/connection/held_loop.h"
#include "net/connection/slow_handler_timer.h"
#include "net/rpc/rpc_handler_failure.h"
#include "net/npc/npc_roster_rules.h"
#include "net/npc/player_body.h"
#include "protocol/emit/rpc_parameters.h"
#include "net/world_state/character_equipment_sync.h"
#include "protocol/emit/character_guid_codec.h"
#include "protocol/emit/group_update_codec.h"
#include "protocol/emit/vendor_codec.h"
#include "protocol/emit/world_attunements_codec.h"
#include "util/precise_sleep.h"
#include "util/runtime_paths.h"
#include "util/tick_schedule.h"
#include "world/contender_ground.h"
#include "world/dimensional_bolt.h"
#include "world/fall_damage.h"
#include "world/water_ground.h"
#include "world/world_ground.h"
#include <algorithm>
#include <cmath>
#include <limits>

#include <utility>
#include <variant>

// Which region this translation unit compiles: 1..4 from game_server_partN.cpp, 0 = the whole file.
#ifndef AOC_GS_PART
#define AOC_GS_PART 0
#endif
#define AOC_GS_IN(n) (AOC_GS_PART == 0 || AOC_GS_PART == (n))

namespace {
/// Whether one of the weapon in hand's extended-finisher picks stands (`weapon_line` = ClientState::weapon_skill_line):
/// the chain then runs one hit longer (abilities/combo_rules.h `extended_finisher_picked`). Used by regions 1 and 3.
[[maybe_unused]] bool extended_finisher_standing(const aoc::abilities::SkillTreeCatalog& catalog,
                                                 const aoc::stats::StatDesignData* stat_design,
                                                 const aoc::world::CharacterSnapshot& state,
                                                 const std::string& weapon_line) {
    const auto* eq = stat_design ? stat_design->equation_named("WeaponCombo_ExtendedFinisherProcEligible") : nullptr;
    if (!eq) return false;
    const auto eligible = aoc::abilities::equation_record_ids(eq->equation);
    if (eligible.empty()) return false;
    std::vector<aoc::net::OwnedRank> held;
    for (const auto& purchase : state.skills) held.push_back({purchase.tree, purchase.rank});
    std::vector<uint64_t> standing;
    for (const auto& rank : aoc::net::ranks_standing(catalog, held, weapon_line))
        if (const auto skill = catalog.skill_of_rank(rank.rank)) standing.push_back(*skill);
    return aoc::abilities::extended_finisher_picked(standing, eligible);
}
// Keep the ordinary lock rules; only instances in this use's reviewed plan
// are absent while admission is checked. Planning does not remove anything.
[[maybe_unused]] std::optional<aoc::world::StatusEffect> lock_after_planned_breaks(
    const aoc::world::CharacterSnapshot& state, const aoc::abilities::EffectBreakPlan& plan,
    bool continuing, std::chrono::steady_clock::time_point now) {
    return aoc::abilities::remaining_use_lock(state, plan, continuing, now);
}
// Whether this press is a use the client may aim only at an enemy it has selected: aimed at a unit, TargetRequirement
// Always, ApplicableTargets naming Enemy and no friend (design/ability-aim.json), landed by `strike_active_target` --
// no straight projectile swept along the facing and no volume swept round the caster takes it over, and not a pet's kit
// ability (the pet lands those, `handle_pet_ability_use`). Retail's CanUseAbility refuses such a use on a target it
// may not harm (EAbilityFailureType::TargetInvalid 15, docs/ability-failure-state.md) before it is paid. Region 3.
[[maybe_unused]] bool aims_at_selected_enemy(const aoc::abilities::TargetingCatalog& targeting,
                                             const aoc::abilities::ProjectilePathCatalog& projectiles,
                                             const aoc::abilities::AbilityDefinition& definition,
                                             int32_t animation_index) {
    using namespace aoc::world::affected_target;
    const auto mask = targeting.applicable_targets(definition.id);
    return targeting.aim_mode(definition.id) == "unit" && targeting.target_requirement(definition.id) == "Always"
        && mask && (*mask & kEnemy) && !(*mask & (kAlly | kParty | kRaid))
        && definition.name.rfind("Summoner_Pet_", 0) != 0
        && !aoc::abilities::sweeps_around_the_caster(definition.name)
        && projectiles.sweeping(definition.name, animation_index).empty();
}
// Whether the press is also bounded by a ValidDistance of its own (not a melee hurt box): retail's CanUseAbility refuses
// it on a target too far (EAbilityFailureType::TargetTooFar 17) before it is paid. Region 3.
[[maybe_unused]] bool lands_on_selected_enemy_only(const aoc::abilities::TargetingCatalog& targeting,
                                                   const aoc::abilities::ProjectilePathCatalog& projectiles,
                                                   const aoc::abilities::AbilityDefinition& definition,
                                                   int32_t animation_index) {
    const auto* own = targeting.reach_of(definition.id);
    return own && !own->melee() && aims_at_selected_enemy(targeting, projectiles, definition, animation_index);
}
}  // namespace

#if AOC_GS_IN(1)
std::unique_ptr<GameServerControl> make_game_server(GameServerConfig config) {
    return std::make_unique<GameServer>(std::move(config));
}

// ---- region 1: the constructor, start/stop and the relays up to the world relays

GameServer::GameServer(Config config)
    : config_(std::move(config)) {
    // Wire item-stat lookup into vehicle persistence before any startup restore_caravans() or login restore() reads DB rows.
    stored_.set_caravan_part_stat_lookup([this](uint64_t item_id, uint32_t quality, uint64_t stat_id) {
        return caravan_part_stat(item_id, quality, stat_id);
    });
    // Load replay data.  Two mutually-exclusive sources:
    //  1. --use-embedded-bootstrap: compiled-in 400-packet bootstrap.
    //     The server has no external file dependency.
    //  2. --replay <path>: captured packet file (legacy / research path).
    // If both are set, embedded wins (preferred for "no-file" deployment).
    if (config_.use_embedded_bootstrap) {
        replay_data_ = std::make_unique<ReplayData>();
        if (!aoc::protocol::BootstrapSequence::fill(*replay_data_)) {
            spdlog::error("[GameServer] Embedded bootstrap failed to load");
            replay_data_.reset();
        } else {
            // Phase II Stage 2.0 — DRY-RUN framing validation.
            spdlog::info("[GameServer] Running Stage 2.0 dry-run "
                         "synthesis round-trip test ...");
            const bool roundtrip_ok =
                aoc::protocol::BootstrapSequence::test_pc_spawn_round_trip(
                    *replay_data_);
            // Phase II Stage 2.1 — SPLICE synthesis into replay stream.
            // Only runs if the dry-run test validated bit-identical;
            // otherwise the splice would be a no-op or corruption risk.
            // With identical bytes this is a functional no-op, but it
            // wires the integration path for future divergence.
            if (roundtrip_ok) {
                spdlog::info("[GameServer] Stage 2.1: splicing "
                             "synthesized PC spawn bytes into "
                             "pkt#22.raw (byte-identical, no "
                             "functional change; infrastructure "
                             "for later divergence).");
                aoc::protocol::BootstrapSequence::splice_pc_spawn_synthesis(
                    *replay_data_);
            }
        }
    } else if (!config_.replay_file.empty()) {
        replay_data_ = std::make_unique<ReplayData>();
        if (!replay_data_->load(config_.replay_file)) {
            spdlog::error("[GameServer] Failed to load replay, falling back to emulation");
            replay_data_.reset();
        }
    }

    // ── Tier-1 property patcher (2026-04-25) — run ONCE at startup ─
    // Regardless of source (embedded bootstrap OR external replay file),
    // replay_data_ is populated above.  Apply fixed-width property
    // overrides NOW, before any client connects.  Runs once per server
    // lifetime.  Each patch is a SAME-SIZE byte overwrite (int32→int32,
    // float→float) so packet structure and bit alignment are preserved.
    if (replay_data_) {
        using aoc::protocol::tools::ReplayPropertyPatcher;
        ReplayPropertyPatcher patcher;
        auto add_i32 = [&](const char* name, int32_t cap, int32_t newv) {
            if (newv >= 0 && newv != cap) {
                patcher.add_int32(name, cap, newv);
            }
        };
        add_i32("character_level",    config_.captured_level,       config_.custom_level);
        add_i32("character_hp_curr",  config_.captured_hp_current,  config_.custom_hp_current);
        add_i32("character_hp_max",   config_.captured_hp_max,      config_.custom_hp_max);
        add_i32("character_mp_curr",  config_.captured_mp_current,  config_.custom_mp_current);
        add_i32("character_mp_max",   config_.captured_mp_max,      config_.custom_mp_max);
        add_i32("character_stamina",  config_.captured_stamina_max, config_.custom_stamina_max);
        add_i32("character_gold",     config_.captured_gold,        config_.custom_gold);
        add_i32("character_xp_curr",  config_.captured_xp_current,  config_.custom_xp_current);
        add_i32("character_str",      config_.captured_str,         config_.custom_str);
        add_i32("character_dex",      config_.captured_dex,         config_.custom_dex);
        add_i32("character_int",      config_.captured_int_stat,    config_.custom_int_stat);
        add_i32("character_vit",      config_.captured_vit,         config_.custom_vit);
        add_i32("character_class_id", config_.captured_class_id,    config_.custom_class_id);
        if (config_.captured_race_id >= 0) {
            add_i32("character_race_id", config_.captured_race_id, config_.custom_race_id);
        }
        if (patcher.enabled_rule_count() > 0) {
            // Tier1 is the M2.1-era byte-level replay patcher. It tries
            // to find captured int32 values (HP=100 etc) in raw replay
            // bytes and substitute them. Most stats aren't byte-aligned
            // so it normally finds 0 matches.  Logs lowered from warn
            // to debug 2026-04-26 — they were drowning the console with
            // expected "0 matches" reports for fields that simply aren't
            // patchable via byte search.  Set spdlog level to debug
            // (or use --verbose-bunches) to see them.
            spdlog::debug("[GameServer][Tier1] applying {} property patch "
                          "rule(s) to {} packets at startup...",
                          patcher.enabled_rule_count(),
                          replay_data_->packets.size());
            auto reports = patcher.apply_all(replay_data_->packets);
            int n_applied = 0;
            int n_aborted = 0;
            for (const auto& rep : reports) {
                if (rep.applied_count > 0) ++n_applied;
                else ++n_aborted;
                spdlog::debug("[GameServer][Tier1] '{}' applied={}",
                              rep.name, rep.applied_count);
            }
            if (n_applied > 0) {
                spdlog::info("[GameServer][Tier1] {} rule(s) applied, "
                             "{} skipped (captured value unmatched or "
                             "too generic). Run with --verbose-bunches "
                             "for per-rule detail.", n_applied, n_aborted);
            }
            // Silent on n_applied==0 — that's the common case and not
            // actionable noise.
        }
    }
    // (allow_variable_name propagation removed — patcher is gone.)

    // Phase D1: load bunch-generator allowlist (optional).
    if (!config_.generator_config.empty()) {
        load_generator_config(config_.generator_config);
    }

    // Session F: stand up the live-world shim if requested.  Schema
    // registry is populated once (idempotent) — ActorBuilder inside
    // LiveWorld's UDP emitter needs it.
    //
    // Session G adds two callbacks:
    //   outer_fn: on each emit, LiveWorld asks us for the client's
    //             outer-packet state (magic header, sess/client ids,
    //             seq counters, custom field).  We snapshot it under
    //             client_mu_ and bump out_seq so concurrent emits don't
    //             reuse the same sequence number.
    //   send_fn:  actually dispatch the completed byte buffer.  In
    //             dry-run mode this just logs + counts; in active-send
    //             mode it forwards to the real sendto via send_to_client.
    if (config_.enable_live_world) {
        auto& schemas = aoc::protocol::schema::SchemaRegistry::instance();
        schemas.load_all();

        aoc::net::LiveWorldConfig lwc;
        lwc.replication_hz = config_.live_world_replication_hz;

        // Per-emit outer-packet state snapshot.  Critical contract:
        //   - DRY-RUN (config_.session_g_send=false): PEEK ONLY.  Do
        //     NOT bump cs.out_seq / cs.reliable_seq, because the legacy
        //     replay path owns those counters and the client is being
        //     driven by the replay's bytes.  Bumping here desyncs the
        //     legacy path and breaks handshake (observed 18:59 run).
        //   - ACTIVE-SEND (session_g_send=true): advance, because our
        //     bytes are actually going on the wire and would collide
        //     with the legacy path otherwise (that's the session_g_send
        //     caveat we already document in Config).
        auto outer_fn = [this](const std::string& client_key)
            -> std::optional<aoc::net::OuterPacketState> {
            std::lock_guard<std::mutex> lk(client_mu_);
            auto it = clients_.find(client_key);
            if (!it) return std::nullopt;
            auto& cs = *it;
            if (cs.phase < ClientState::HANDSHAKE_COMPLETE) return std::nullopt;
            aoc::net::OuterPacketState s;
            s.magic_header        = cs.magic_header;
            s.session_id          = cs.session_id;
            s.client_id_bits      = cs.client_id_bits;
            s.out_seq             = cs.out_seq;
            s.in_ack_seq          = cs.in_ack_seq;
            s.ack_history         = cs.packet_receipts.word(0);
            s.custom_field_present = cs.custom_field_captured;
            if (cs.custom_field_captured) {
                std::memcpy(s.custom_field, cs.custom_field, 6);
            }
            s.reserve_bytes_hint  = 512;
            if (config_.session_g_send) {
                // Only advance counters when we're actually transmitting.
                cs.out_seq      = (cs.out_seq + 1) & ClientState::SEQ_MASK;
                // This used to also advance cs.reliable_seq for
                // OuterPacketState::reliable_ch_seq, which fed the
                // LiveWorld NMT-reply hook, since deleted. No LiveWorld
                // path sends on channel 0, so bumping the reliable
                // channel-0 sequence here only desynced it from what
                // HandshakeService::send_nmt actually sends.
            }
            return s;
        };

        auto send_fn = [this](const std::string& client_key,
                                const uint8_t* data, size_t len) {
            // Session G safety: default is dry-run.  When
            // --session-g-send is off, we only LOG the byte count + a
            // hex preview; the client never sees these packets.
            if (!config_.session_g_send) {
                spdlog::info("[SessionG/dry-run] would send {}B to {} "
                              "(first 16B: {})",
                              len, client_key,
                              ::ue5::hex_dump(data, std::min<size_t>(len, 16), 16));
                return;
            }
            sockaddr_in addr{};
            {
                std::lock_guard<std::mutex> lk(client_mu_);
                auto it = clients_.find(client_key);
                if (!it) return;
                addr = it->addr;
            }
            int sent = send_to_client(data, len, addr);
            if (sent <= 0) {
                spdlog::warn("[SessionG] send_to_client failed for {}: len={} sent={}",
                              client_key, len, sent);
            }
        };

        live_world_ = std::make_unique<aoc::net::LiveWorld>(
            schemas, std::move(outer_fn), std::move(send_fn), lwc);
    }
}

// The connection's own character, from the id its entry ticket named: one database read per connection, kept in its
// ClientState (features/players/net/character_profile.h). A record without a ticketed character (a bot's, a replay-only
// connection) has an empty profile and the callers fall back as documented at each of them.
const aoc::players::ConnectionProfile& GameServer::profile_locked(ClientState& cs) {
    return cs.profile.of(cs.char_id, character_repository_);
}

aoc::players::ConnectionProfile GameServer::profile_for(const std::string& client_key) {
    std::lock_guard<std::mutex> lock(client_mu_);
    auto* cs = clients_.find(client_key);
    return cs ? profile_locked(*cs) : aoc::players::ConnectionProfile{};
}

std::string GameServer::current_character_customization_json(const std::string& client_key) {
    return profile_for(client_key).customization_json;
}

std::string GameServer::current_character_name(const std::string& client_key) {
    return profile_for(client_key).name;
}

bool GameServer::population_replaces_npc_roster() const {
    return aoc::net::population_replaces_roster(aoc::net::NpcRosterContext{
        .population_up = population_initialized_,
        .population_named = !config_.monster_population.empty(),
        .roster_named = config_.npc_roster_explicit});
}

std::optional<aoc::net::CharacterPosition> GameServer::saved_character_position(
        const std::string& client_key) {
    if (!config_.position_persistence) return std::nullopt;
    std::lock_guard<std::mutex> lock(client_mu_);
    auto it = clients_.find(client_key);
    if (!it) return std::nullopt;
    auto& cs = *it;
    if (!cs.char_id.empty() && !cs.bot && telemetry_.on(aoc::telemetry::Family::Positions)) telemetry_.presence(cs.char_id, cs.account, true);
    try {
        const auto identity = character_repository_.find(cs.char_id);
        if (!identity || identity->world_id.empty()) {
            spdlog::warn("[Position] {} has no world on record; its position is not kept",
                         cs.char_id);
            return std::nullopt;
        }
        // Pinned only once the load has come back: a load that throws
        // leaves the world unset, so neither the first grounded move
        // (game_server_receive.inl) nor `forget_connection` saves the
        // configured spawn over a checkpoint that is still stored.
        // A position still queued by the writer (a relog before the old connection's teardown, or
        // the writer's interval not yet up) is stored first, so the read below is the newest.
        position_writer_.flush_now(cs.char_id);
        auto saved = position_store_.load(cs.char_id, identity->world_id);
        cs.position_world = identity->world_id;
        cs.position_last_saved = saved;
        cs.position_login_start.reset();
        // Left on a ship's deck that is still out: back on it, where the ship lies now (boats.inl `deck_login_position`,
        // docs/boats.md 4.13). A deck move is no checkpoint, so `saved` is the shore it sailed from.
        if (const auto deck = deck_login_position(cs.char_id)) {
            spdlog::info("[Position] Restore {}: ({:.0f}, {:.0f}, {:.0f}) cm on the deck it left from", cs.char_id,
                         (*deck)[0], (*deck)[1], (*deck)[2]);
            cs.position_last_saved = deck;
            return deck;
        }
        if (saved) {
            spdlog::info("[Position] Restore {}: ({}, {}, {}) cm",
                cs.char_id, (*saved)[0], (*saved)[1], (*saved)[2]);
            // Out of a rock or the ground an Emberspring's old arrival left it
            // in (npc_movement.inl `rescue_login_position`). The login hold
            // (EmberspringService::answer_teleport_moves) holds the pawn at
            // `position_last_saved`, so it is the rescued spot; the first
            // grounded move after the short drop differs from it and is saved.
            const auto at = rescue_login_position(cs.char_id, *saved);
            cs.position_last_saved = at;
            return at;
        }
        // No checkpoint yet: the starting area its creation picked
        // (story_quests.inl starting_zone_spawn), else the configured spawn.
        // The start is kept for the login hold a checkpoint would have had
        // (`ClientState::position_login_start`): without one, nothing ran the
        // weapon refresh again after a first load's loading screen. That this
        // is what left a Bard's book out of place until a Q swap (bug #11) is
        // a hypothesis the one first load on record does not bear out: its
        // mesh was built 4.5 s after the spawn, before the ten-second nudge
        // (docs/held-items-wire.md, "A first load has no checkpoint").
        else if (const auto start = starting_zone_spawn(cs.char_id)) {
            cs.position_login_start = start;
            return start;
        }
        else spdlog::info("[Position] {} has no checkpoint in {} yet; the configured spawn stands",
                          cs.char_id, cs.position_world);
        return saved;
    } catch (const std::exception& ex) {
        spdlog::warn("[Position] Cannot load saved position: {}", ex.what());
    }
    return std::nullopt;
}

bool GameServer::emit_client_initialize_character(
        const std::string& client_key,
        const sockaddr_in& addr) {
    // The internal helper signature still takes a character_name string
    // (legacy from PM28) but the body ignores it.  Pass empty string.
    return send_client_initialize_character_native(client_key, addr,
                                                    std::string{});
}

bool GameServer::streaming_keepalive_enabled() {
    std::FILE* fp = std::fopen("probe_streaming_keepalive.txt", "r");
    if (!fp) return true;                 // absent ⇒ ENABLED
    int v = 1;
    std::fscanf(fp, "%d", &v);
    std::fclose(fp);
    return v != 0;
}

bool GameServer::emit_level_streaming_status(const std::string& client_key,
                                 const sockaddr_in& addr,
                                 const std::string& package_name,
                                 uint32_t transaction_id) {
    if (!streaming_keepalive_enabled()) return true;
    if (package_name.empty()) return false;

    // One lock, start to finish: the old shape released client_mu_ before
    // calling send_bunch_packet (which re-takes it) because that helper
    // self-deadlocks on a mutex already held (PM27). send_bunch_packet_locked
    // does not re-lock, so the whole send -- and the remember_reliable this
    // bunch needs like every other channel-3 RPC -- fits in the one section.
    std::lock_guard<std::mutex> lk(client_mu_);
    auto it = clients_.find(client_key);
    if (!it) return false;
    if (it->phase < ClientState::CONNECTED) return false;
    ClientState& cs = *it;

    // Live, contiguous chSeq on ch=3 (exact tracker+1, no floor — PM26).
    uint16_t last = 0;
    auto trk = cs.last_outgoing_reliable_chseq.find(3);
    if (trk != cs.last_outgoing_reliable_chseq.end()) last = trk->second;
    uint16_t chseq = static_cast<uint16_t>((last + 1u) & 0x3FFu);
    // 0 is a valid 10-bit ChSequence after 1023; skipping it left a hole
    // the client waited on forever, and every later reliable bunch on
    // channel 3 stalled until relog (teleports stream enough cells to
    // wrap it; docs/open-defects.md "Hunting: a wild-creature grant ...").

    aoc::net::PcEmitter pc(*this, client_key);
    aoc::net::PcEmitter::StreamingStatusParams p;
    p.package_name   = package_name;
    p.transaction_id = transaction_id;
    p.ch_sequence    = chseq;            // bake the live chSeq into the bunch
    aoc::protocol::emit::BunchWriter bw(512);
    const size_t bits = pc.build_streaming_status_bunch(p, bw);
    if (bits == 0) return false;

    const auto packet_seq = send_bunch_packet_locked(cs, client_key, addr, bw.data(), bits);
    const bool ok = packet_seq.has_value();
    if (ok) {
        cs.last_outgoing_reliable_chseq[3] = chseq;
        remember_reliable(cs, client_key, *packet_seq, 3, bw.data(), bits); // build_streaming_status_bunch: bReliable=1
    }
    spdlog::info("[GameServer] emit_level_streaming_status: pkg='{}' "
                  "chSeq={} txn={} bits={} ok={}",
                  package_name, chseq, transaction_id, bits, ok);
    return ok;
}

bool GameServer::emit_client_set_block_on_async_loading(const std::string& client_key,
                                            const sockaddr_in& addr) {
    // Probe-overridable function handle (INFERRED 40).
    uint32_t field_handle = 40;
    if (std::FILE* fp = std::fopen("probe_async_block_handle.txt", "r")) {
        std::fscanf(fp, "%u", &field_handle);
        std::fclose(fp);
    }

    // One lock, start to finish -- see emit_level_streaming_status just
    // above: send_bunch_packet_locked does not re-take client_mu_, so the
    // send and the remember_reliable this reliable ch=3 bunch needs both
    // fit under the single lock without the old release/re-take dance.
    std::lock_guard<std::mutex> lk(client_mu_);
    auto it = clients_.find(client_key);
    if (!it) return false;
    if (it->phase < ClientState::CONNECTED) return false;
    ClientState& cs = *it;

    // Live, contiguous chSeq on ch=3 (exact tracker+1, no floor — PM26).
    uint16_t last = 0;
    auto trk = cs.last_outgoing_reliable_chseq.find(3);
    if (trk != cs.last_outgoing_reliable_chseq.end()) last = trk->second;
    uint16_t chseq = static_cast<uint16_t>((last + 1u) & 0x3FFu);
    // 0 is a valid 10-bit ChSequence after 1023; skipping it left a hole
    // the client waited on forever, and every later reliable bunch on
    // channel 3 stalled until relog (teleports stream enough cells to
    // wrap it; docs/open-defects.md "Hunting: a wild-creature grant ...").

    aoc::net::PcEmitter pc(*this, client_key);
    aoc::protocol::emit::BunchWriter bw(64);
    const size_t bits = pc.build_client_set_block_on_async_loading(
        field_handle, chseq, bw);
    if (bits == 0) return false;

    const auto packet_seq = send_bunch_packet_locked(cs, client_key, addr, bw.data(), bits);
    const bool ok = packet_seq.has_value();
    if (ok) {
        cs.last_outgoing_reliable_chseq[3] = chseq;
        remember_reliable(cs, client_key, *packet_seq, 3, bw.data(), bits); // build_client_set_block_on_async_loading: bReliable=1
    }
    spdlog::warn("[GameServer] emit_client_set_block_on_async_loading: "
                  "handle={} chSeq={} bits={} ok={}",
                  field_handle, chseq, bits, ok);
    return ok;
}

bool GameServer::drive_streaming_keepalive(const std::string& client_key,
                               const sockaddr_in& addr) {
    if (!streaming_keepalive_enabled()) return true;

    // ── snapshot the relevant-cell set under the lock ───────────────────
    std::vector<std::pair<std::string, uint32_t>> snapshot;
    {
        std::lock_guard<std::mutex> lk(client_mu_);
        auto it = clients_.find(client_key);
        if (!it) return false;
        if (it->phase < ClientState::CONNECTED) return true;
        ClientState& cs = *it;
        if (cs.streaming_relevant_cells.empty()) return true;  // nothing to pin yet
        snapshot.reserve(cs.streaming_relevant_cells.size());
        for (const auto& kv : cs.streaming_relevant_cells) {
            snapshot.emplace_back(kv.first, kv.second);
        }
        cs.last_streaming_keepalive = std::chrono::steady_clock::now();
    } // ← LOCK RELEASED before the per-cell sends

    // ── emit one keepalive per cell (each call manages its own lock) ────
    for (const auto& cell : snapshot) {
        (void)emit_level_streaming_status(client_key, addr,
                                          cell.first, cell.second);
    }
    spdlog::info("[GameServer] PM150 refresh: pinned {} cell(s) for '{}'",
                  snapshot.size(), client_key);
    return true;
}

std::function<void()> GameServer::character_deleting(const std::string& character_id) {
    int64_t node = 0, mayor = 0;
    try {
        const auto roles = stored_.stored_node_roles(character_id);
        node = roles.citizen;
        mayor = roles.mayor;
    } catch (const std::exception& ex) { spdlog::warn("[Nodes] The citizen node of {} could not be read: {}", character_id, ex.what()); }
    // The guild registry keeps a member the database dropped by cascade until told (GuildService::character_deleted), so the closure also runs without a node;
    // so do the elections, which keep a candidacy and a ballot by character (elections.inl).
    if (!node && !guild_service_ && !mayor_elections_) return {};
    return [this, node, mayor, character_id] {
        std::lock_guard<std::mutex> lock(client_mu_);
        if (node) node_levels_.citizens_changed(node);
        if (guild_service_) guild_service_->character_deleted(character_id);
        if (mayor_elections_) mayor_elections_->character_deleted(character_id);
        // A deleted mayor: the cascade took its row, so the node has none -- the node table's Mayor (idx 26) is cleared and
        // an unscheduled election called (NodeMayorService::mayor_gone, its vacancy listener).
        if (mayor) node_mayors_.mayor_gone(mayor);
    };
}

bool GameServer::enable_relay(const std::string& target) {
    if (relay_active_.load()) {
        spdlog::info("[GameServer] Relay already active, updating target: {}", target);
    }
    config_.relay_target = target;
    if (!resolve_relay_target()) {
        spdlog::error("[GameServer] Failed to resolve relay target '{}'", target);
        return false;
    }
    // Create upstream socket if needed
    if (upstream_sock_ == INVALID_SOCK) {
        upstream_sock_ = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (upstream_sock_ == INVALID_SOCK) {
            spdlog::error("[GameServer] Failed to create upstream socket for relay");
            return false;
        }
#ifdef _WIN32
        DWORD timeout_ms = 100;
        setsockopt(upstream_sock_, SOL_SOCKET, SO_RCVTIMEO,
                   reinterpret_cast<const char*>(&timeout_ms), sizeof(timeout_ms));
#else
        struct timeval tv{0, 100000};
        setsockopt(upstream_sock_, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
#endif
    }
    relay_active_ = true;
    // Start upstream reader thread if not already running
    if (!upstream_thread_.joinable()) {
        upstream_thread_ = std::thread([this]() { upstream_loop(); });
    }
    spdlog::warn("[GameServer] ★ RELAY ACTIVATED: {} → {}", config_.port, target);
    return true;
}

bool GameServer::start() {
    if (running_) return true;
    // A committed join or renounce moves a node's citizen count (idx 29), cached by node_levels_.
    stored_.on_citizens_changed([this](int64_t node) { node_levels_.citizens_changed(node); });
    // The creature AI switches, read once and before the receive and
    // combat threads start, so neither ever races a lazy load
    // (`creature_ai`, npc_movement.inl) -- and before the population:
    // its start places the starting areas' spawn points on the ground
    // (`warm_ground_near_starts`), and the collision and the ground that
    // first placing builds keep the `collision.*` switches they read
    // for the server's life (`structures`, `world_ground`, `spawn_ground`).
    load_creature_ai();
    // The anti-cheat limits (docs/anticheat.md), before anything reads them: a missing file is the defaults. Native mode only; the
    // replay path reads and logs nothing new.
    if (config_.native_mode) {
        const std::filesystem::path configured = aoc::config::dev_settings::text("AOC_ANTICHEAT_TUNING");
        const auto tuning_file = aoc::util::resolve_config_file(configured);
        anticheat_tuning_ = aoc::anticheat::AnticheatTuning::load(tuning_file);
        aoc::anticheat::load_tuning(tuning_file);   // the detection module's own keys of the same file (module.h)
        // Layer 2: a stealthed player's position goes only to observers who could perceive him (stealth_hide.h). Never in replay.
        remote_players_.set_stealth_hide(anticheat_tuning_.stealth.hide, anticheat_tuning_.stealth.margin_cm);
        const std::filesystem::path archive = aoc::config::dev_settings::text("AOC_CHAT_ARCHIVE_DIR");
        if (!archive.empty() && archive != "off") {
            gm_chat_feed_.enable_archive(archive.is_absolute() ? archive : config_.data_directory / archive,
                static_cast<uint64_t>(aoc::config::dev_settings::uint("AOC_CHAT_ARCHIVE_MB")) * 1024 * 1024);
        }
    } else {
        // The walk's signals correct by default; the replay plays the captured stream and must not answer it with corrections it never had.
        anticheat_tuning_.movement.enforce = {};
    }
    // The account system's NOTIFY, for a ban or a suspension (features/accounts/net/session_watch.h). Native mode with a database only.
    // The server does not depend on it: without EXECUTE on account.status_of (migration 88, tools/db/roles.sql run again) it runs without the watch.
    if (config_.native_mode && config_.database) {
        bool allowed = false;
        try {
            allowed = config_.database->session()
                          .exec("select has_function_privilege(current_user, 'account.status_of(uuid)', 'EXECUTE')").boolean(0, 0);
        } catch (const std::exception& error) {
            spdlog::warn("[SessionWatch] cannot ask whether the database role may read an account's status ({}); migration 88 may be missing", error.what());
        }
        if (allowed) {
            session_watch_ = std::make_unique<aoc::accounts::SessionWatch>(config_.database->url(), aoc::anticheat::kick_notify_channel());
            session_watch_->start();
            // The device sightings (migration 114, docs/accounts.md "Devices (migration 114)"): optional like status_of. Without the grant they
            // are off and the server says so once.
            bool devices = false;
            try {
                devices = config_.database->session()
                              .exec("select coalesce(has_function_privilege(current_user, to_regprocedure('account.note_device(uuid,text,bytea)'), 'EXECUTE'), false)")
                              .boolean(0, 0);
            } catch (const std::exception& error) {
                spdlog::warn("[SessionWatch] cannot ask whether the database role may note a device ({})", error.what());
            }
            if (devices) {
                session_watch_->enable_devices();
            } else {
                spdlog::warn("[SessionWatch] device sightings are off: the database role cannot execute account.note_device (apply migration 114 and run "
                             "tools/db/roles.sql); a banned device is not recognised in the world");
            }
            // Probation and the per-account suspect counts (migration 116, docs/accounts.md "Probation"): optional the same way. Without the grant on
            // account.probation_of nobody is restricted (the feature is off, not failing closed: there is nothing to ask); the server says so once.
            const auto may_execute = [&](const char* signature) {
                try {
                    return config_.database->session()
                        .exec("select coalesce(has_function_privilege(current_user, to_regprocedure($1), 'EXECUTE'), false)", {signature})
                        .boolean(0, 0);
                } catch (const std::exception& error) {
                    spdlog::warn("[SessionWatch] cannot ask whether the database role may execute {} ({})", signature, error.what());
                    return false;
                }
            };
            if (may_execute("account.probation_of(uuid[],integer,integer,integer)")) {
                session_watch_->enable_probation({aoc::config::dev_settings::uint("AOC_PROBATION_HOURS"), aoc::config::dev_settings::uint("AOC_PROBATION_AGE_HOURS"),
                                                  aoc::config::dev_settings::uint("AOC_PROBATION_DEVICE_HOURS")});
            } else {
                spdlog::warn("[SessionWatch] probation is off: the database role cannot execute account.probation_of (apply migration 116 and run tools/db/roles.sql); "
                             "a new or linked account may trade, sell and move guild goods");
            }
            if (may_execute("account.note_suspects(text[],text[],bigint[])")) {
                session_watch_->enable_suspects();
            } else {
                spdlog::warn("[SessionWatch] suspect counts are off: the database role cannot execute account.note_suspects (apply migration 116 and run tools/db/roles.sql)");
            }
        } else {
            spdlog::warn("[SessionWatch] not started: the database role cannot execute account.status_of (apply migration 88 and run tools/db/roles.sql); "
                         "a banned or suspended account is not dropped from the world until its connection ends");
        }
        // Account-wide in-game chat bans (migration 219): hydrate once at startup if granted.
        try {
            aoc::gm_tools::GmChatBanStore chat_ban_store(*config_.database);
            if (chat_ban_store.permitted()) {
                auto active = chat_ban_store.list_active();
                const size_t count = active.size();
                gm_chat_bans_.replace_all(std::move(active));
                spdlog::info("[ChatBan] Loaded {} active chat ban(s)", count);
            } else {
                spdlog::warn("[ChatBan] persistence is off: the database role cannot execute account.gm_chatban_* "
                             "(apply migration 219 and run tools/db/roles.sql)");
            }
        } catch (const std::exception& error) {
            spdlog::warn("[ChatBan] cannot load active chat bans ({})", error.what());
        }
    }
    // The drop log (features/drop_log, docs/drop-log.md): native mode only, so the replay path starts no thread; off, with one line, where the role may not write it.
    if (config_.native_mode && !is_relay_mode()) drop_log_.bind(design_catalogs().definitions);
    // The telemetry (features/telemetry, docs/telemetry.md): native mode only, likewise; every family is off unless the operator switched it on.
    if (config_.native_mode && !is_relay_mode()) telemetry_.bind();
    // The [Suspect] reports go to the detection module from here on (module.h `start_reports`; without it they stay counts), which tells the telemetry's suspects
    // family of each (a no-op while that family is off).
    aoc::anticheat::start_reports([this](aoc::anticheat::Kind kind, std::string_view who, std::string_view detail, std::string_view account, bool summary) {
        telemetry_.suspect(aoc::anticheat::kind_name(kind), who, detail, account, summary);
    });
    // A character whose citizen node a committed row moved (CharacterPersistence::adopt_node_roles: a 778 renounce, `!setmayor`): the telemetry books it, whether or not the
    // elections are on, and the elections drop its candidacy and ballot in the node it left (elections.inl, mayor_elections_start).
    stored_.on_citizen_moved([this](const std::string& character_id, int64_t citizen) {
        if (telemetry_.on(aoc::telemetry::Family::Progression)) telemetry_.progress(character_id, aoc::telemetry::Milestone::Citizenship, "", citizen);
        if (mayor_elections_) mayor_elections_->citizenship_changed(character_id, citizen);
    });
    if (!initialize_monster_population()) return false;
    // The world events (dynamic_events.inl): the catalog, the operator file, the runtime and its state file. Nothing stands here.
    dynamic_events_start();
    creature_adds_start();   // the effects that stand creatures: the catalog and the tracker (creature_adds.inl)
    item_givers_start();   // item_givers.inl: the placed givers stand
    // The navmesh (npc_navmesh.inl), read now rather than on the first
    // creature's chase: its index names every region. Native only: a replay
    // walks no creature.
    if (config_.native_mode && !is_relay_mode()) (void)nav_mesh();
    initialize_foliage_cells();
    restore_loot_piles();
    // The crates that lay on the ground at the last stop (item.ground_crates, crate_drop.inl), each on the clock its row has left.
    restore_dropped_crates();
    // The buffs parked at the last stop (player.parked_effects, parked_effects_persist.cpp), on this process's clock; each is put back at its character's login.
    if (config_.native_mode && !is_relay_mode()) load_parked_effects();
    // The vehicles that stand in the world -- the Active wagons and the placed deployables -- come back where they were (docs/caravans.md M7.4 slice 4, caravan_deploy.inl).
    restore_caravans();
    initialize_gatherable_actors();
    // The plants in the ground come back at the stage their age has come to, with the rarity they were planted with, whoever is connected (docs/freeholds.md "Planting", freehold_planting.inl). After the
    // gatherable actors: their nodes are GatherableActors'.
    restore_freehold_plants();
    if (!initialize_world_objects()) return false;
    if (config_.native_mode && !is_relay_mode()) load_restricted_volumes();   // docs/restricted-volumes.md
    // Before PlotActors (below): the starting places' own stations are
    // what it is told to leave alone (develop-sync D2,
    // `starting_place_station_filter`).
    if (!initialize_crafting_stations()) return false;
    if (!initialize_commission_boards()) return false;
    if (!initialize_world_pickups()) return false;
    if (!initialize_quest_objects()) return false;
    // The lift shafts (elevators.inl, docs/elevators.md "The lifts"): minted
    // and built whether or not the lifts are on, so `!elevators on` needs no
    // restart.
    if (!initialize_elevators()) return false;
    if (!initialize_world_props()) return false;
    // Which data layers a client may stream (world/data_layers.h). Like
    // the world objects: replay and relay are not a native world.
    if (config_.native_mode && !is_relay_mode()) {
        auto layers = aoc::world::DataLayerSet::load_for_startup(
            aoc::util::resolve_config_file("world/data_layers.json"));
        if (!layers) return false;
        data_layers_ = std::move(*layers);
    }
    init_sockets();

    if (is_relay_mode()) {
        if (!resolve_relay_target()) return false;
    }

    sock_ = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock_ == INVALID_SOCK) {
        spdlog::error("[GameServer] Failed to create UDP socket");
        return false;
    }

    int opt = 1;
#ifdef _WIN32
    setsockopt(sock_, SOL_SOCKET, SO_REUSEADDR,
               reinterpret_cast<const char*>(&opt), sizeof(opt));
    DWORD timeout_ms = 100;  // 100ms for fast keepalive loop
    setsockopt(sock_, SOL_SOCKET, SO_RCVTIMEO,
               reinterpret_cast<const char*>(&timeout_ms), sizeof(timeout_ms));
#else
    setsockopt(sock_, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    struct timeval tv{0, 100000};  // 100ms for fast keepalive loop
    setsockopt(sock_, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
#endif
    // The receive buffer must hold what arrives while the receive thread waits for client_mu_. The kernel default
    // (net.core.rmem_default, 208 KB live) held ~100 ms of traffic, since every datagram costs ~1.8 KB of it however small
    // it is; the receive thread waits in bursts of 70-250 ms while a combat pass holds the lock, so the kernel dropped
    // ~10 % of all inbound datagrams (2026-11-01, /proc/net/udp sampled every 2 ms), moves among them.
    {
        int asked = static_cast<int>(aoc::config::dev_settings::uint("AOC_UDP_RECEIVE_BUFFER_KB")) * 1024;
        int given = 0;
#ifdef _WIN32
        int given_len = sizeof(given);
        setsockopt(sock_, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&asked), sizeof(asked));
        getsockopt(sock_, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<char*>(&given), &given_len);
#else
        socklen_t given_len = sizeof(given);
        setsockopt(sock_, SOL_SOCKET, SO_RCVBUF, &asked, sizeof(asked));
        getsockopt(sock_, SOL_SOCKET, SO_RCVBUF, &given, &given_len);
#endif
        // Linux reports twice what it accepted (socket(7)): less than asked means net.core.rmem_max capped it.
        if (given < asked)
            spdlog::warn("[GameServer] UDP receive buffer: asked {} KB, the kernel gives {} KB (raise net.core.rmem_max)",
                         asked / 1024, given / 1024);
        else
            spdlog::info("[GameServer] UDP receive buffer: asked {} KB, the kernel gives {} KB", asked / 1024, given / 1024);
    }

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<uint16_t>(config_.port));
    inet_pton(AF_INET, config_.bind_ip.c_str(), &addr.sin_addr);

    if (bind(sock_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        spdlog::error("[GameServer] Failed to bind on {}:{}", config_.bind_ip, config_.port);
        close_socket(sock_);
        sock_ = INVALID_SOCK;
        return false;
    }

    // Relay mode upstream socket
    if (is_relay_mode()) {
        upstream_sock_ = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (upstream_sock_ == INVALID_SOCK) {
            spdlog::error("[GameServer] Failed to create upstream socket");
            close_socket(sock_);
            sock_ = INVALID_SOCK;
            return false;
        }
#ifdef _WIN32
        setsockopt(upstream_sock_, SOL_SOCKET, SO_RCVTIMEO,
                   reinterpret_cast<const char*>(&timeout_ms), sizeof(timeout_ms));
#else
        setsockopt(upstream_sock_, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
#endif
    }

    start_time_ = std::chrono::steady_clock::now();
    if (config_.native_mode && !is_relay_mode()) {
        // Before node_layouts_: its own constructor reads a plot list
        // for every node (INodeLayoutSink::plots, NodeLayoutRelay below).
        // NodePlots itself now owns the load/warn/refuse-every-write-on-
        // failure shape (review finding #6) -- this is one emplace.
        node_plots_.emplace(
            city_node_catalog(), catalogs_.node_layouts(config_.design_directory), skill_tree_catalog(),
            [this] { return node_plot_store_.load_all(); },
            [this](int64_t node, int64_t plot, const aoc::world::NodePlotState* state,
                   const aoc::world::NodeInventory* inv, int64_t copper_debit) {
                return node_plot_store_.save(node, plot, state, inv, copper_debit);
            },
            [this] { return node_plot_store_.load_inventories(); },
            [this](int64_t node, const aoc::world::NodeInventory& inv, const aoc::storage::pg::MoneyTag& tag) {
                node_plot_store_.save_inventory(node, inv, tag);
            });
        // A crate delivered to a scaffold: the crate leaving the bags and the plot's new contribution commit as
        // one (docs/persistence.md "Node writes").
        node_plots_->set_paired_save([this](int64_t node, int64_t plot, const aoc::world::NodePlotState& state,
                                            const std::function<void()>& goods, const aoc::net::NodePlots::Also& also) {
            postgres_inventory().with_companion(
                [&](aoc::storage::pg::Session& session) {
                    aoc::storage::pg::NodePlotStore::write(session, node, plot, &state);
                    if (also) also(session);  // the delivery's reward in the wallet
                },
                goods);
        });
        // `!nodegold`: one delta on the treasury (node.adjust_copper), the cache taking the stored total.
        node_plots_->set_copper_adjust([this](int64_t node, int64_t delta, const aoc::storage::pg::MoneyTag& tag) { return node_plot_store_.adjust_copper(node, delta, tag); });
        // Node Resource Generation: one payout's items in one transaction, up to the cap (docs/settlement-building-boons.md).
        node_plots_->set_stock_add([this](int64_t node, const std::map<int64_t, int32_t>& gifts, int32_t cap) {
            return node_plot_store_.add_stock(node, gifts, cap);
        });
        node_plot_commands_.emplace(*node_plots_);
        // `!nodeinv Bricks 600`: a commodity also by its item's names, read from the item definitions when asked.
        node_plot_commands_->set_item_names([this](int64_t item) -> std::vector<std::string> {
            const auto& all = design_catalogs().definitions.all();
            const auto found = all.find(static_cast<uint64_t>(item));
            if (found == all.end()) return {};
            return {found->second.name, found->second.display_name};
        });
        node_taxes_.emplace(aoc::world::NodeTaxTable::load(config_.design_directory / "node-tax-tags.json"), node_tax_relay_);
        mayor_messages_.emplace(mayor_message_relay_);
        // Each record with a mayoral row costs, runs and cools for its own CacheDB terms (War: 500000 copper, 24 h, 72 h).
        mayor_commission_catalog_.emplace(aoc::world::MayorCommissionCatalog::load(config_.design_directory / "mayor-commissions.json",
                                                                                   commission_catalog()));
        mayor_commissions_.emplace(*mayor_commission_catalog_, mayor_commission_relay_);
        // AOC_MAYOR_WAR_TOKENS holds whether or not the node rewards load below: 0 lists none of the stored tokens either way.
        // A completion, `!mayorcom ... done` or `... wartoken` that gives a token pushes the node summary (AvailableWars).
        mayor_commissions_->set_war_tokens(aoc::config::dev_settings::flag("AOC_MAYOR_WAR_TOKENS"));
        mayor_commissions_->set_war_tokens_changed([this](int64_t node) { node_levels_.push_summary(node, ""); });
        try {
            node_relics_.emplace(
                aoc::world::NodeRelicCatalog::load(config_.design_directory / "node-relics.json"),
                [this] { return node_relic_store_.load_all(); },
                [this](const aoc::world::NodeRelicSnapshot& state) { return node_relic_store_.save(state); });
            node_relics_->set_bounded_save([this](const aoc::world::NodeRelicSnapshot& state,
                                                  const aoc::world::NodeRelicDef& relic) {
                return node_relic_store_.save_checked(state, relic.relic_id, relic.item_id, relic.quantity_limit,
                                                       runtime_relic_item_count(relic.item_id));
            });
            node_relics_->set_paired_save([this](const aoc::world::NodeRelicSnapshot& state,
                                                 const std::function<void()>& goods) {
                uint64_t revision = 0;
                postgres_inventory().with_reason({aoc::storage::pg::ItemReason::RelicDeposit}, [&] {
                    postgres_inventory().with_companion(
                        [&](aoc::storage::pg::Session& session) {
                            revision = aoc::storage::pg::NodeRelicStore::write(session, state);
                        },
                        goods);
                });
                return revision;
            });
            spdlog::info("[NodeRelics] {} relics loaded", node_relics_->catalog().size());
        } catch (const std::exception& ex) {
            node_relics_.reset();
            spdlog::error("[NodeRelics] catalog or stored Reliquaries could not be loaded ({})", ex.what());
        }
        // What the buildings give while they stand (docs/settlement-building-boons.md). Without the file no building gives anything.
        try {
            building_node_mods_.emplace(aoc::world::BuildingNodeModCatalog::load(config_.design_directory / "building-node-mods.json"));
            spdlog::info("[SettlementBoons] {} buildings, {} expansions, {} node modifications loaded",
                         building_node_mods_->buildings(), building_node_mods_->expansions(), building_node_mods_->mods());
            // 749 refuses a rank the node lacks the points for (docs/settlement-building-boons.md "Node points of a rank").
            if (node_plots_) node_plots_->set_node_points(*building_node_mods_, [this](int64_t node) { return settlement_plots(node); });
        } catch (const std::exception& ex) {
            building_node_mods_.reset();
            spdlog::error("[SettlementBoons] design/building-node-mods.json could not be loaded ({}); no building gives a boon", ex.what());
        }
        try {
            mayor_node_rewards_.emplace(aoc::world::MayorNodeRewardCatalog::load(config_.design_directory / "mayor-node-rewards.json"));
            spdlog::info("[MayorCommissions] {} node rewards loaded", mayor_node_rewards_->rewards());
            mayor_commissions_->set_node_rewards(&*mayor_node_rewards_);
            // The tokens of the War Preparations finished before this server gave them, from their completed cooling entries (R15-1).
            mayor_commissions_->give_missing_war_tokens();
            // Who stands where (zone_players, zone_node_at: the zone lookup quests use), and the effect engine's put_on_caster /
            // release by id on the character's own actor, as a bed's rest effect goes on; the time left is the boon's.
            aoc::net::MayorNodeBoons::Hooks hooks;
            hooks.now_seconds = [this] { return synchronized_seconds(); };
            // A citizen's own node goes with it (`home`), for that node's global boons wherever it stands (AOC_NODE_BOON_GLOBAL).
            hooks.online = [this, global = aoc::config::dev_settings::flag("AOC_NODE_BOON_GLOBAL")] {
                std::vector<aoc::net::MayorNodeBoons::Presence> out;
                for (const auto& who : zone_players()) {
                    const auto node = static_cast<int64_t>(zone_node_at(who.x, who.y, who.z));
                    int64_t home = 0;
                    if (global && !who.character.empty()) {
                        const auto& roles = stored_.node_roles(who.character);
                        home = roles.citizen ? roles.citizen : roles.mayor;
                    }
                    if (!node && !home) continue;
                    out.push_back({who.key, who.actor, node, node_citizen_of(who.character, node),
                                   node ? node_reputations_.rank(who.character, node) : uint8_t{0}, home,
                                   home ? node_reputations_.rank(who.character, home) : uint8_t{0}});
                }
                return out;
            };
            hooks.holds = [this](uint64_t actor, uint64_t effect) { return effects().holds(actor, effect); };
            // A standing building's boon (infinite seconds) keeps its record's own duration and goes on again whenever it ran out;
            // the bearer's citizenship goes with it for the boon's stat mods (Node_IsPlayerCitizenOfNode, EffectUse::zoi_citizen).
            hooks.put_on = [this](const std::string& key, uint64_t actor, uint64_t effect, double seconds, int64_t node, bool citizen) {
                const std::string duration =
                    std::isfinite(seconds) ? std::to_string(static_cast<int64_t>(std::ceil(seconds))) : std::string{};
                return effects().put_on_caster(key, actor, 0, effect, duration, std::chrono::steady_clock::now(), node, citizen);
            };
            hooks.take_off = [this](const std::string& key, uint64_t actor, uint64_t effect) {
                return effects().release(actor, effect, key, std::chrono::steady_clock::now()) ||
                       !effects().holds(actor, effect);
            };
            hooks.relic_effects = [this](int64_t node) {
                return node_relics_ ? node_relics_->zoi_effects(node) : std::vector<aoc::world::NodeBoonEffect>{};
            };
            if (building_node_mods_)
                hooks.building_effects = [this](int64_t node) {
                    return aoc::world::settlement_zoi_effects(*building_node_mods_, settlement_plots(node));
                };
            mayor_node_boons_.emplace(*mayor_commissions_, *mayor_node_rewards_, std::move(hooks), aoc::config::dev_settings::flag("AOC_NODE_BOON_REPUT"));
        } catch (const std::exception& ex) {
            spdlog::error("[MayorCommissions] the node rewards could not be loaded ({}); a finished commission gives its node no boon",
                          ex.what());
        }
        // The lawless zones (features/lawless, docs/lawless-zones.md section 5.3). A file that does not load leaves the catalog empty,
        // and an empty catalog fires nothing: the pass then returns before it asks the sink anything.
        try {
            lawless_catalog_.emplace(aoc::lawless::LawlessZoneCatalog::load(config_.design_directory / aoc::lawless::LawlessZoneCatalog::kFile));
            spdlog::info("[Lawless] {} lawless zones loaded", lawless_catalog_->size());
        } catch (const std::runtime_error& ex) {
            lawless_catalog_.emplace();
            spdlog::error("[Lawless] {} could not be loaded ({}); no lawless zone holds or buffs anyone", aoc::lawless::LawlessZoneCatalog::kFile,
                          ex.what());
        }
        lawless_tuning_ = aoc::lawless::LawlessTuning::load(aoc::util::resolve_config_file(aoc::lawless::LawlessTuning::kFile));
        if (lawless_tuning_.extend_open_ocean) {
            spdlog::info("[Lawless] open-ocean extension ON: unpainted open sea resolves to {:#x} (above={:.0f} cm, below={:.0f} cm)",
                         lawless_tuning_.open_ocean_zoi_id, lawless_tuning_.max_height_above_sea_cm,
                         lawless_tuning_.max_depth_below_sea_cm);
        }
        {
            // One-line forwards: who stands where (every connected character, the dead too), the voxel map's zone (plus
            // config/lawless.json open-ocean fallback when enabled), PvpFlags' hold and the effect engine's put_on_caster /
            // release on the character's own actor. The rules are the sink's and the pass's.
            aoc::lawless::LawlessZoneSink::Hooks hooks;
            hooks.characters = [this] {
                std::vector<aoc::lawless::LawlessZoneSink::Character> out;
                for (auto& [client_key, cs] : clients_) {
                    if (cs.phase < ClientState::CONNECTED || !cs.world_bootstrap_complete || !cs.alignments_sent ||
                        !cs.position_current || cs.char_id.empty() ||
                        (cs.teleport && cs.teleport->is_login())) {
                        continue;
                    }
                    const auto seated = character_states_.read(client_key, [](const auto& c) { return std::make_pair(c.identity().name, c.dead()); });
                    if (!seated) continue;
                    const auto& at = *cs.position_current;
                    out.push_back({client_key, cs.char_id, seated->first, static_cast<double>(at[0]), static_cast<double>(at[1]),
                                   static_cast<double>(at[2]), seated->second});
                }
                return out;
            };
            hooks.zoi_at = [this](double x, double y, double z) { return lawless_zoi_at(x, y, z); };
            hooks.fresh_guid = [] { return new_commission_guid(); };
            hooks.held = [this](const std::string& char_id) { return pvp_flags_.state(char_id).zone.has_value(); };
            hooks.zone_enter = [this](const std::string& key, const std::string& char_id, const std::string& name,
                                      const aoc::lawless::InstanceGuid& instance) {
                pvp_flags_.zone_enter(key, char_id, name, instance);
                end_respawn_protection_if_flagged(key);   // a zone's Combatant is a flagged one: the respawn buff requires !IsCombatant
            };
            hooks.zone_leave = [this](const std::string& key, const std::string& char_id, const std::string& name) {
                pvp_flags_.zone_leave(key, char_id, name);
            };
            hooks.actor_of = [this](const std::string& key) -> uint64_t { return clients_.find(key) ? character_actor(key) : 0; };
            hooks.holds = [this](uint64_t actor, uint64_t effect) { return effects().holds(actor, effect); };
            hooks.put_on = [this](const std::string& key, uint64_t actor, uint64_t effect) {
                return effects().put_on_caster(key, actor, 0, effect, "", std::chrono::steady_clock::now());
            };
            hooks.release = [this](const std::string& key, uint64_t actor, uint64_t effect) {
                return effects().release(actor, effect, key, std::chrono::steady_clock::now());
            };
            lawless_sink_.emplace(std::move(hooks));
            lawless_zones_.emplace(*lawless_catalog_, *lawless_sink_);
        }
        node_wars_start();   // node_wars.inl
        buy_orders_start();  // buy_orders.inl
        mail_start();         // mail.inl: before the marketplace, which asks whether the mail can pay its sales
        marketplace_start();  // marketplace.inl
        guild_start();  // guild.inl
        {
            const std::filesystem::path configured = aoc::config::dev_settings::text("AOC_PLOTS_TUNING");
            const auto path = aoc::util::resolve_config_file(configured);
            const auto tuning = aoc::world::PlotsTuning::load(path);
            node_plots_->set_phase_duration_scale(tuning.effective_scale());
            construction_delivery_from_backpack_ = tuning.contribution_from_backpack;
        }
        // The minimum level (config/nodes.json, protocol notes "A
        // minimum level"): every node but the harbours stored below it is raised,
        // saved and cached here, before node_layouts_ and plot_actors_ read
        // the levels and before any client can connect -- nothing is sent.
        {
            node_settings_ = aoc::world::NodeSettings::load(aoc::util::resolve_config_file("nodes.json"));
            const auto& settings = node_settings_;
            // The Town cap and the vassalship (config/nodes.json, protocol notes "Vassalship"), with the ZOI borders
            // the vassals are taken across (design/node-adjacency.json); without the borders the vassalship stays off.
            aoc::world::NodeAdjacency adjacency;
            if (settings.vassalship.enabled) {
                try {
                    adjacency = aoc::world::NodeAdjacency::load(config_.design_directory / "node-adjacency.json");
                } catch (const std::exception& ex) {
                    spdlog::warn("[Nodes] design/node-adjacency.json: {}", ex.what());
                }
            }
            node_levels_.configure(settings, std::move(adjacency));
            relic_world_spawns_.configure(settings.relic_spawns);
            node_levels_.raise_to_minimum(settings.minimum_level, settings.harbours);
            // The regions of the nodes already at Village and up, once, and every node a lifted hold lets advance.
            node_levels_.settle();
            // Population stood before this, at the level each row rolled. A
            // dynamic row's offset is the owning node's level, which is only
            // final here (monster_population.inl).
            rescale_population_levels();
            // A building's or an expansion's design name, for the logs of the settlement services below.
            const auto record_name = [this](uint64_t record) -> std::string {
                const auto& layouts = catalogs_.node_layouts(config_.design_directory);
                if (const auto* building = layouts.building(static_cast<int64_t>(record)))
                    return building->display_name.empty() ? building->name : building->display_name;
                if (const auto* expansion = layouts.expansion(static_cast<int64_t>(record))) return expansion->name;
                return {};
            };
            // Node Resource Generation (docs/settlement-building-boons.md): what the standing buildings give the stockpile, on the
            // wall clock's multiples of building_resource_seconds (0: off), shipped at retail's NodePassiveIncomeTimeInterval.
            if (building_node_mods_ && node_plots_ && settings.building_resource_seconds > 0) {
                const auto retail = building_node_mods_->passive_income_seconds();
                if (retail && *retail != static_cast<double>(settings.building_resource_seconds))
                    spdlog::warn("[SettlementBoons] config/nodes.json building_resource_seconds {} is not retail's NodePassiveIncomeTimeInterval, "
                                 "{} s (design/building-node-mods.json)", settings.building_resource_seconds, *retail);
                aoc::world::SettlementGeneration::Hooks hooks;
                // Unix seconds: the generations fall on the clock's multiples of the period (on the hour, UTC).
                hooks.now_seconds = [this] { return synchronized_seconds() + static_cast<double>(aoc::world::GameClock::kEpoch); };
                hooks.nodes = [this] { return city_node_catalog().keys_on_map(aoc::net::world_state::NodeLevelService::kMap); };
                hooks.plots = [this](int64_t node) { return settlement_plots(node); };
                hooks.add = [this](int64_t node, const std::map<int64_t, int32_t>& gifts, int32_t cap,
                                   std::map<int64_t, aoc::world::NodeStockAdded>& added, std::string& error) {
                    return node_plots_->add_stock(node, gifts, cap, added, error);
                };
                if (settings.building_resource_push) hooks.paid = [this](int64_t node) { push_node_inventory(node); };
                hooks.item_name = [this](int64_t item) { return item_display_name(static_cast<uint64_t>(item)); };
                hooks.record_name = record_name;
                settlement_generation_.emplace(*building_node_mods_, catalogs_.node_layouts(config_.design_directory).commodity_defs(),
                                               static_cast<double>(settings.building_resource_seconds), settings.building_resource_cap,
                                               std::move(hooks));
                spdlog::info("[SettlementBoons] Node Resource Generation: the standing buildings give their node's stockpile every {} s "
                             "(retail {}), {}, the mayors' list {}", settings.building_resource_seconds,
                             retail ? fmt::format("{} s", *retail) : std::string("not in the design file"),
                             settings.building_resource_cap > 0 ? fmt::format("at most {} of one item", settings.building_resource_cap)
                                                                : std::string("no cap"),
                             settings.building_resource_push ? "sent again after each payout" : "not sent again");
            }
            // Building maintenance (config/nodes.json maintenance, docs/settlement-building-boons.md "Maintenance"): each due instant bills the
            // standing service buildings of every node on the map. The store is idempotent per node and instant, so a restart never charges twice.
            if (node_plots_) {
                aoc::world::NodeMaintenance::Hooks hooks;
                hooks.now_seconds = [this] { return static_cast<int64_t>(synchronized_seconds()) + aoc::world::GameClock::kEpoch; };
                hooks.nodes = [this] { return city_node_catalog().keys_on_map(aoc::net::world_state::NodeLevelService::kMap); };
                hooks.bill = [this](int64_t node) {
                    return aoc::world::maintenance_bill(catalogs_.node_layouts(config_.design_directory), settlement_plots(node),
                                                        aoc::live_rates::factor(aoc::live_rates::Rate::NodeMaintenance),
                                                        node_relics_ ? node_relics_->maintenance_cost_reduction(node) : 0.0);
                };
                hooks.charge = [this](int64_t node, int64_t due, const std::vector<aoc::world::MaintenanceLine>& bill) {
                    return node_maintenance_store_.charge(node, due, bill);
                };
                hooks.latest = [this] { return node_maintenance_store_.latest(); };
                hooks.charged = [this](int64_t node, const aoc::world::MaintenanceCharge& charge, const std::set<int64_t>& billed) {
                    node_plots_->adopt_copper(node, charge.treasury);
                    for (const auto item : billed) {
                        const auto held = charge.stock.find(item);
                        node_plots_->adopt_stock(node, item, held == charge.stock.end() ? 0 : held->second);
                    }
                    push_node_inventory(node);
                };
                hooks.record_name = record_name;
                node_maintenance_.emplace(
                    aoc::world::MaintenanceSchedule{settings.maintenance.anchor, int64_t{settings.maintenance.frequency_weeks} * aoc::world::kMaintenanceWeekSeconds},
                    std::move(hooks));
            }
        }
        // Weekly freehold upkeep (config/freeholds.json, migration 220, features/freeholds/net/freehold_upkeep.h).
        {
            const auto upkeep_settings = aoc::freeholds::FreeholdUpkeepSettings::load(
                aoc::util::resolve_config_file("freeholds.json"));
            freehold_upkeep_.emplace(upkeep_settings, freehold_upkeep_store_, freehold_upkeep_relay_);
            spdlog::info("[FreeholdUpkeep] initialized: enabled={}, S={}g, M={}g, L={}g, period={}s, grace={}s, check={}s",
                         upkeep_settings.enabled, upkeep_settings.gold_small, upkeep_settings.gold_medium,
                         upkeep_settings.gold_large, upkeep_settings.period_seconds, upkeep_settings.grace_seconds,
                         upkeep_settings.check_interval_seconds);
        }
        // After the levels are raised and loaded: each Village's election is rebuilt from them and from the mayors.
        mayor_elections_start();  // elections.inl
        // node_layouts_' constructor asks NodeLevelService::levels() (the
        // stored levels, all-Wilderness while the store cannot answer).
        init_landscape_floor();
        node_layouts_.emplace(city_node_catalog(), catalogs_.node_layouts(config_.design_directory), node_layout_relay_);
        node_layouts_->set_riding_force_open_cm(
            static_cast<double>(aoc::config::dev_settings::uint("AOC_NODE_LAYOUT_RIDING_FORCE_OPEN_CM")));
        plot_actors_.emplace(city_node_catalog(), catalogs_.node_layouts(config_.design_directory), *node_plots_,
                             catalogs_.plot_populations(config_.design_directory), skill_tree_catalog(), node_layout_relay_,
                             starting_place_station_filter(), plot_commissions(),
                             aoc::config::dev_settings::choice("AOC_MAIL") != "off",  // AOC_MAIL=off: no mailbox stands
                             aoc::config::dev_settings::choice("AOC_BUILDING_LIGHTS") != "torch");  // torch: no other light
        initialize_node_foliage();  // node_foliage.inl: after the levels are final and node_layouts_ has read them
        // The roads a mount's road buff is judged on, each typed node's town roads on its platform
        // (features/roads/net/game_server_roads.cpp, docs/mounts.md "Roads"): after the levels are final.
        initialize_roads();
        station_interaction_.emplace(*plot_actors_, station_interaction_relay_);
        {
            // What each node commission board offers; missing or unreadable, every one opens empty.
            const auto path = config_.design_directory / "node-board-offers.json";
            try {
                node_board_offers_.emplace(aoc::world::NodeBoardOffers::load(path));
            } catch (const std::exception& error) {
                spdlog::warn("[Commission] {} rejected: {}", path.string(), error.what());
                node_board_offers_.emplace();
            }
            if (node_board_offers_->empty())
                spdlog::warn("[Commission] No node board offers in {}; every node commission board opens empty",
                             path.string());
        }
        node_board_interaction_.emplace(*plot_actors_, *node_board_offers_, commission_catalog().board_class(),
                                        commission_catalog().box_class(), node_board_relay_);
        construction_delivery_.emplace(*plot_actors_, *node_plots_, construction_delivery_relay_,
                                       construction_delivery_from_backpack_);
        // The reach of the plot services (AOC_ANTICHEAT_TUNING reach.interact_cm; 0: not checked).
        station_interaction_->set_reach_cm(plot_reach_cm());
        construction_delivery_->set_reach_cm(plot_reach_cm());
        // A finished Public Works project pays its node the building's CompletionNodeExperience (STATED retail; amounts SEEN).
        node_plots_->set_completion_grant([this](int64_t node, int64_t building, int64_t experience) {
            if (!node_settings_.xp.public_works) return;
            const auto amount = static_cast<int32_t>(std::min<int64_t>(experience, std::numeric_limits<int32_t>::max()));
            earn_node_experience(static_cast<uint64_t>(node), amount);
            spdlog::info("[Nodes] a finished building {:#x} pays node {:#x} {} experience", building, node, amount);
        });
        // The one fan-out for a node's plots changing (NodePlots::subscribe).
        node_plots_->subscribe([this](int64_t node) {
            node_layouts_->node_changed(node);
            plot_actors_->node_changed(node);
            // After the plot actors, which it asks whether a Manager stands there now (marketplace.cpp marketplace_manager_stands). A
            // plot's building going up or down, a phase ending, a command: all on the game thread under client_mu_, as the Marketplace's
            // tick; start() runs it on the main thread before the receive and combat threads exist.
            if (marketplace_) marketplace_->node_changed(node);
        });
    }
    // After every other start() step has a chance to fail: a worker
    // thread started earlier and left running past an early `return
    // false` above (bind failing, say) would be a thread nobody ever
    // calls stop() on, since a caller whose own start() failed has no
    // reason to call this object's stop() either. And after the minimum
    // level is applied above: the worker starts from the levels the nodes
    // really hold (seed_node_levels).
    initialize_gatherable_spawns();
#if AOC_DEV_TOOLS
    dev_ = aoc::devtools::DevTools::start_if_enabled(dev_tools_relay_, config_.data_directory,
                                                     aoc::config::dev_settings::flag("AOC_DEV_TOOLS"),
                                                     aoc::devtools::access_from_name(
                                                         aoc::config::dev_settings::choice("AOC_DEV_API"))
                                                         .value_or(aoc::devtools::DevApiAccess::Admin));
    if (dev_) install_dev_api(dev_->api());
    // The player bots' orders and minds, on a dev instance only. Their role book and places come from the data
    // folder first, else from config/ beside the server.
    if (aoc::config::dev_settings::flag("AOC_DEV_TOOLS")) {
        namespace fs = std::filesystem;
        using Orders = aoc::net::BotOrders;
        const fs::path data = config_.data_directory, beside = aoc::util::executable_directory() / "config";
        bot_orders_ = std::make_unique<Orders>(bot_orders_relay_, data,
                                               std::vector<fs::path>{data / Orders::kRoles, beside / Orders::kRoles},
                                               std::vector<fs::path>{data / Orders::kPois, beside / Orders::kPois});
    }
#else
    spdlog::info("[DevTools] not in this build");
#endif
    // Said once, so a log shows which rule the in-game GM commands of the development account run under.
    if (aoc::gm_tools::development_account_trusted(aoc::net::kLocalAccount, gm_dev_tools_on_, gm_auth_mode_))
        spdlog::info("[GM] Development account (AOC_DEV_TOOLS=1, AOC_AUTH=allow): its GM commands, GM RPCs, item grants and "
                     "GM modes need only the character's GM flag; every other account needs its account powers");
#if AOC_DEV_API_LIVE
    // A live build's dev API (docs/live-dev-api-design.md): the same ops behind the loopback door, shut until the key
    // file exists. Not beside the file tools of a dev instance: one way in at a time.
    if (!dev_) {
        aoc::devtools::live::DoorSettings door;
        if (const auto key = aoc::config::dev_settings::text("AOC_DEV_API_LIVE_KEY"); !key.empty()) door.key_file = key;
        door.key_file = std::filesystem::absolute(door.key_file);
        door.port = static_cast<uint16_t>(aoc::config::dev_settings::uint("AOC_DEV_API_LIVE_PORT"));
        door.host = aoc::config::dev_settings::text("AOC_DEV_API_LIVE_BIND");
        door.allow_remote_bind = aoc::config::dev_settings::flag("AOC_DEV_API_LIVE_ALLOW_REMOTE");
        dev_ = aoc::devtools::DevTools::make_live(dev_tools_relay_, config_.data_directory, door,
            AOC_DEV_TOOLS && aoc::config::dev_settings::flag("AOC_DEV_TOOLS"));
        install_dev_api(dev_->api());
    }
#endif
#if AOC_HAS_DEV_API
    if (dev_) dev_->start();
    // The combat loop's profile records only where the dev tools can show it
    // (features/metrics/net/server_load.h): not behind the live door.
    server_load_.enable(dev_ != nullptr && !dev_->live());
#endif
    // Fishing, sport fishing, the boats and the harbours (docs/fishing.md,
    // sport-fishing.md, boats.md, harbours.md): their design files read
    // here, once, before the receive and combat threads that both ask for
    // them run, and the two hooks into harbours.inl set -- the
    // Sportfishing Vendor's Sell Crate (sport_fishing.inl) and the Harbor
    // Master's AR_ResetShips (boats.inl) -- rather than at their first
    // tick. Each stays idempotent where it is also called.
    fishing_catalog();
    boat_catalog();
    harbour_catalog();
    if (sport_catalog()) {
        sport_hooks_installed_ = true;
        sport_install_hooks();
    }
    boats_attach_harbour_hooks();
    running_ = true;

    // Session F: bring up the live-world tick thread.  Idempotent —
    // safe to call even if live_world_ is nullptr.
    if (live_world_) live_world_->start();

    // The game socket's datagrams handled on the combat thread (net/connection/inbound_queue.h): native mode only.
    // Replay mode and a native server with the replay loop (hybrid) keep the receive thread's own handling, as does a
    // relay; AOC_RECEIVE_QUEUE_OFF=1 is the way back without a build.
    inbound_queued_ = config_.native_mode && !is_relay_mode() && !(replay_data_ && !config_.disable_replay_loop) &&
                      !aoc::config::dev_settings::flag("AOC_RECEIVE_QUEUE_OFF");
    // The connect sequencers go with the datagrams: ticked by the combat thread, no thread each.
    drivers_.set_ticked(inbound_queued_);
    // And the sends leave on a thread of their own, batched (net/connection/udp_outbox.h): one sendto per datagram was
    // 10-12 % of the combat thread with ~212 players (2026-11-21). Native mode only, as the queue above; the replay
    // stream's sends stay direct. AOC_SEND_QUEUE_OFF=1 is the way back without a build.
    if (config_.native_mode && !is_relay_mode() && !(replay_data_ && !config_.disable_replay_loop) &&
        !aoc::config::dev_settings::flag("AOC_SEND_QUEUE_OFF"))
        outbox_ = std::make_unique<aoc::net::UdpOutbox>(sock_, tunnels_);
    spdlog::info("[GameServer] outgoing datagrams sent {}", outbox_
        ? "by the outbox's thread, batched (sendmmsg on Linux)" : "directly by the thread that frames them (AOC_SEND_QUEUE_OFF or not native)");
    spdlog::info("[GameServer] inbound datagrams handled on {}", inbound_queued_
        ? "the combat thread, queued by the receive thread" : "the receive thread (AOC_RECEIVE_QUEUE_OFF or not native)");
    // The per-connection phases' pool, before the combat thread that runs them starts (util/tick_workers.h).
    if (const auto workers = aoc::config::dev_settings::uint("AOC_TICK_WORKERS"); workers > 0 && config_.native_mode) {
        tick_workers_ = std::make_unique<aoc::util::TickWorkers>(workers);
        if (gatherable_actors_) gatherable_actors_->set_workers(tick_workers_.get());
        remote_players_.set_workers(tick_workers_.get());
        spdlog::info("[GameServer] {} tick worker thread(s) serve the per-connection phases beside the combat thread "
                     "(AOC_TICK_WORKERS): the gatherable nodes' views and the other players' bodies (structure and movement)", workers);
    }
    thread_ = std::thread([this]() { run_loop(); });
    combat_thread_ = std::thread([this]() { combat_loop(); });

    if (is_relay_mode()) {
        upstream_thread_ = std::thread([this]() { upstream_loop(); });
        spdlog::info("[GameServer] UDP RELAY on {}:{} -> {}", config_.bind_ip, config_.port, config_.relay_target);
    } else {
        spdlog::info("[GameServer] UDP EMULATION on {}:{} [UE5 handshake v{}-v{}]",
                     config_.bind_ip, config_.port,
                     static_cast<int>(ue5_hs::SessionClientId),
                     static_cast<int>(ue5_hs::Latest));
    }
    return true;
}

uint64_t GameServer::lawless_zoi_at(double x, double y, double z) {
    const auto& loot = creature_loot();
    if (!loot.has_zone_maps()) return 0;
    const uint64_t painted = loot.zone_at(x, y, z).zoi_id;
    if (painted != 0 || !lawless_tuning_.extend_open_ocean) return painted;
    const auto* water = water_volumes();
    if (!water || water->empty()) return 0;
    const aoc::world::WaterWindow window{lawless_tuning_.max_height_above_sea_cm,
                                         lawless_tuning_.max_depth_below_sea_cm};
    const auto ground = aoc::world::water_ground_for(&terrain(), &node_platforms(), x, y, z);
    const bool in_open_ocean = water->open_ocean_at(x, y, z, window, ground ? &*ground : nullptr);
    return lawless_tuning_.resolve_zoi(painted, in_open_ocean);
}

void GameServer::stop() {
    running_ = false;
    // Session F: stop the live-world tick thread BEFORE closing sockets
    // so its final tick doesn't race a send against a closed fd.
    if (live_world_) live_world_->stop();
    // The spawn worker's own thread: independent of combat_thread_, so
    // stopping it here (rather than after combat_thread_.join() below)
    // does not change when it winds down relative to the rest.
    if (gatherable_spawn_runtime_) gatherable_spawn_runtime_->stop();
    if (ground_warmer_) ground_warmer_->stop();
    // What is queued goes out before the socket closes; a send after this is direct (and fails on the closed socket,
    // as any send this late always has).
    if (outbox_) outbox_->stop();
    if (sock_ != INVALID_SOCK) { close_socket(sock_); sock_ = INVALID_SOCK; }
    if (upstream_sock_ != INVALID_SOCK) { close_socket(upstream_sock_); upstream_sock_ = INVALID_SOCK; }
    if (thread_.joinable()) thread_.join();
    // The native connect sequencer's thread sends keepalives through this server
    // (send_keepalive_for -> connection_upkeep_locked: clients_, station_craft_,
    // processing_jobs_ ...) until it is stopped; its own destructor would only stop it
    // after the members declared below it are gone. Stopped here, once the receive
    // thread that replaces it on a new connection has been joined.
    // Ticked drivers belong to the combat thread, which may be ticking them right now: they are stopped after its join.
    if (!inbound_queued_) drivers_.stop();
    if (combat_thread_.joinable()) combat_thread_.join();
    // With the inbound queue on, the combat thread started the drivers; stopped once it has ended (idempotent).
    drivers_.stop();
    marketplace_stop();  // marketplace.inl: the worker's running job finishes, the queued ones are refused, the continuations drain
    if (upstream_thread_.joinable()) upstream_thread_.join();
    if (replay_thread_.joinable()) replay_thread_.join();
    if (bootstrap_thread_.joinable()) bootstrap_thread_.join();
#if AOC_HAS_DEV_API
    // Nothing can write the status file again once every thread above
    // has stopped (`dev_->tick` only ever runs from `combat_thread_`),
    // so nothing races the remove that follows it.
    if (dev_) dev_->stop();
#endif
    // Whoever still lies dead comes back at its respawn point, as a character that leaves does
    // (`respawn_departing_dead`); the writer, still running, stores it.
    {
        std::lock_guard<std::mutex> lk(client_mu_);
        for (auto& [key, cs] : clients_) respawn_departing_dead(cs, key);
        // Whoever is still connected is parked the way a logout parks it, and then everything parked is written: a restart keeps
        // the buffs (parked_effects_persist.cpp, docs/persistence.md "Effects across a relog"). A test bot has no next session.
        // Native only, like the drop log and the telemetry: a replay or a relay process on a shared database must not overwrite the table.
        if (config_.native_mode && !is_relay_mode()) {
            for (auto& [key, cs] : clients_)
                if (!cs.char_id.empty() && !cs.bot) park_relog_effects(cs.char_id, key);
            save_parked_effects();
        }
        dynamic_events_stop();  // the world events' state file, written once more (dynamic_events.inl)
    }
    // Every thread that hands it a position has stopped: what is still queued is stored now.
    position_writer_.stop();
    // Likewise for playtime heartbeats still queued: flushed off the game thread before exit.
    playtime_writer_.stop();
    // Likewise for what nodes earned: the sums still pending are stored durably.
    node_experience_store_.stop();
    // Likewise for what the sources told the drop log: its queue is written now.
    drop_log_.stop();
    // Likewise for the telemetry: what the game threads recorded is written now. No report reaches a telemetry that is stopping.
    aoc::anticheat::stop_reports();
    telemetry_.stop();
    if (guild_progress_store_) guild_progress_store_->stop();  // guild.inl: what guilds earned
    // PHASE B: flush verbose bunch stats before destruction.
    flush_verbose_bunch_summary();
}

bool GameServer::NodeTaxRelay::send_controller_rpc(ClientState& cs, const sockaddr_in& addr, const std::string& client_key, uint32_t field_index,
                         const aoc::protocol::emit::BunchWriter& parameters) {
    return server.send_controller_rpc(cs, addr, client_key, field_index, parameters).has_value();
}

bool GameServer::MayorMessageRelay::send_controller_rpc(ClientState& cs, const sockaddr_in& addr, const std::string& client_key, uint32_t field_index,
                         const aoc::protocol::emit::BunchWriter& parameters) {
    return server.send_controller_rpc(cs, addr, client_key, field_index, parameters).has_value();
}

void GameServer::MayorCommissionRelay::save_purchase(int64_t node, const aoc::world::NodeMayorCommissions& state, int64_t cost) {
    if (server.node_plots_->unavailable()) throw std::runtime_error("the stored node inventories are unavailable");
    auto session = server.config_.require_database().session();
    aoc::storage::pg::Transaction transaction(session);
    aoc::storage::pg::MayorCommissionStore::write(session, node, state);
    const auto left = aoc::storage::pg::NodePlotStore::debit_copper(session, node, cost, {aoc::storage::pg::MoneyReason::MayorCommission});
    transaction.commit();
    server.node_plots_->adopt_copper(node, left);
}

bool GameServer::MayorCommissionRelay::send_controller_rpc(ClientState& cs, const sockaddr_in& addr, const std::string& client_key, uint32_t field_index,
                         const aoc::protocol::emit::BunchWriter& parameters) {
    return server.send_controller_rpc(cs, addr, client_key, field_index, parameters).has_value();
}

void GameServer::EffectRelay::effect_redrawn(uint64_t actor, const aoc::world::NpcEffect& effect) {
    const bool is_npc = server.npc_combat().find(actor) != nullptr;
    if (const auto* record = server.effect_records().find_by_id(effect.record);
        record && record->hidden() && (!is_npc || !record->has_fx())) {
        server.note_effect(actor, effect, std::nullopt);
        return;
    }
    // Preserve the shared redraw repair from !378. A refresh retires the
    // old wire entry without clearing its still-active crowd-control state.
    if (is_npc) server.retire_npc_effect_entry(actor, effect);
    else if (server.pet_owner_of(actor)) server.hide_pet_status_effect(actor, effect);
    else if (server.mount_owner_of(actor)) server.hide_mount_effect(actor, effect);
    else server.retire_character_effect_entry(actor, effect);
}

void GameServer::EffectRelay::effect_shown(uint64_t actor, const aoc::world::NpcEffect& effect,
                  double seconds) {
    const bool is_npc = server.npc_combat().find(actor) != nullptr;
    // Skla'Risha's submerge tracker (`Sklarisha_Submerge_Tracker_Effect`, hidden/infinite) makes her
    // invulnerable and untargetable until `Sklarisha_EmergeTransition` removes it.
    constexpr uint64_t kSklarishaSubmergeTracker = 0x5429e8d5449002e0ULL;
    if (effect.record == kSklarishaSubmergeTracker && is_npc) {
        server.set_npc_targetability(actor, /*invulnerable=*/true, /*not_targetable=*/true);
    }
    if (const auto* record = server.effect_records().find_by_id(effect.record);
        record && record->hidden() && (!is_npc || !record->has_fx())) {
        // No entry, but a creature's or player's push or lock (e.g. General_Guard_GuardBreak_Stun) still goes out (#438).
        if (is_npc) {
            server.show_npc_effect(actor, effect, seconds, true);
        } else if (!server.pet_owner_of(actor) && !server.mount_owner_of(actor)) {
            std::string key;
            if (auto* const client = server.connected_client_of_actor(actor, key); client && effect.item)
                server.publish_character_crowd_control(*client, key, effect, false, "shown");
        }
        server.note_effect(actor, effect, seconds);
        return;
    }
    if (is_npc) server.show_npc_effect(actor, effect, seconds, false);
    else if (server.pet_owner_of(actor)) server.show_pet_status_effect(actor, effect, seconds);
    else if (server.mount_owner_of(actor)) server.show_mount_effect(actor, effect, seconds);
    else server.show_character_effect(actor, effect, seconds);
    server.note_effect(actor, effect, seconds);
}

void GameServer::EffectRelay::effect_hidden(uint64_t actor, const aoc::world::NpcEffect& effect) {
    const bool is_npc = server.npc_combat().find(actor) != nullptr;
    constexpr uint64_t kSklarishaSubmergeTracker = 0x5429e8d5449002e0ULL;
    if (effect.record == kSklarishaSubmergeTracker && is_npc) {
        server.set_npc_targetability(actor, /*invulnerable=*/false, /*not_targetable=*/false);
    }
    if (const auto* record = server.effect_records().find_by_id(effect.record);
        record && record->hidden() && (!is_npc || !record->has_fx())) {
        if (is_npc) {
            server.hide_npc_effect(actor, effect, true);
        } else if (!server.pet_owner_of(actor) && !server.mount_owner_of(actor)) {
            std::string key;
            if (auto* const client = server.connected_client_of_actor(actor, key); client && effect.item)
                server.publish_character_crowd_control(*client, key, effect, true, "cleared");
        }
        server.note_effect(actor, effect, std::nullopt);
        return;
    }
    if (is_npc) server.hide_npc_effect(actor, effect, false);
    else if (server.pet_owner_of(actor)) server.hide_pet_status_effect(actor, effect);
    else if (server.mount_owner_of(actor)) server.hide_mount_effect(actor, effect);
    else server.hide_character_effect(actor, effect);
    server.note_effect(actor, effect, std::nullopt);
}

void GameServer::EffectRelay::effect_replaced(uint64_t actor, uint32_t old_item, uint32_t new_item) {
    if (server.npc_combat().find(actor) || server.pet_owner_of(actor) || server.mount_owner_of(actor)) return;
    std::string key;
    auto* const client = server.connected_client_of_actor(actor, key);
    if (!client) return;
    server.remote_players_.effect_rekeyed(server.clients_, client->char_id, old_item, new_item);
}

std::optional<double> GameServer::EffectRelay::remaining_cooldown(uint64_t actor, uint64_t ability) {
    const auto key = server.client_of_actor(actor);
    const auto* client = key ? server.clients_.find(*key) : nullptr;
    if (!client) return std::nullopt;
    // Native GetRemainingAbilityCooldown reads the refill clock even with
    // spendable charges (docs/cooldown-clock.md:154-179). Availability is a
    // separate CanUseAbility question.
    const auto owed = client->cooldowns.find(server.cooldown_key(*client, ability));
    if (owed == client->cooldowns.end()) return 0.0;
    return std::max(0.0, owed->second.refill_at - server.synchronized_seconds());
}

std::optional<bool> GameServer::EffectRelay::caster_in_combat(const std::string& owner_key) {
    return server.player_in_combat(owner_key) || server.npc_aggro_.hated_by_any(aoc::world::pet_hate_key(owner_key));
}

uint64_t GameServer::EffectRelay::pet_of(const std::string& owner_key) {
    const auto* cs = server.clients_.find(owner_key);
    if (!cs || !cs->active_pet) return 0;
    const auto pet_actor = cs->active_pet->actor.ObjectId;
    return server.pet_effects_.generation(pet_actor) ? pet_actor : 0;
}

uint64_t GameServer::EffectRelay::pet_owner_actor(uint64_t pet_actor) {
    const auto owner = server.pet_owner_of(pet_actor);
    return owner ? server.character_actor(*owner) : 0;
}

std::vector<uint64_t> GameServer::EffectRelay::also_reached(uint64_t actor, const std::string& owner_key,
                                   const std::string& targeting, uint8_t targets) {
    const auto* cs = server.clients_.find(owner_key);
    if (!cs || actor != server.character_actor(owner_key)) return {};
    std::vector<uint64_t> out;
    for (const auto& [other, npc] : server.allies_in_area(*cs, targeting, targets)) {
        out.push_back(other);
        spdlog::info("[Party] {} reaches {} ({})", targeting, npc->id,
                     server.bots_.in_party(npc->id) ? "party" : "ally");
    }
    // And the other players standing in it (`players_in_area`).
    for (const auto& [player, party] : server.players_in_area(*cs, owner_key, targeting, targets)) {
        out.push_back(player.actor);
        const auto name = server.character_states_.name_of(player.key).value_or(player.key);
        spdlog::debug("[Party] {} reaches {} ({})", targeting, name, party ? "party" : "ally");
    }
    return out;
}

bool GameServer::EffectRelay::sort_friendly_targets(uint64_t actor, const std::string& owner_key,
        const std::string& targeting, std::vector<uint64_t>& targets, const aoc::world::EffectUse* use) {
    const auto* cs = server.clients_.find(owner_key);
    const auto* sorting = server.targeting_catalog().sorting_named(targeting);
    server.ensure_stat_design();
    if (!cs || actor != server.character_actor(owner_key) || !cs->position_current
        || !sorting || !server.stat_design_ || !use) return false;
    const auto& at = *cs->position_current;
    const aoc::net::FriendlyHealTarget origin{actor, at[0], at[1], at[2]};
    std::vector<aoc::net::FriendlyHealTarget> bodies;
    for (const auto target : targets)
        if (const auto position = position_of(target))
            bodies.push_back({target, (*position)[0], (*position)[1], (*position)[2]});
    try {
        const auto order = aoc::net::order_friendly_targets(bodies, origin,
            [](const auto&, const auto&) { return true; },
            [&](const auto& from, const auto& to) -> std::optional<aoc::net::FriendlyHealPriority> {
                const auto view = server.effect_world_.view(to.actor);
                const auto recipient = server.hit_recipient_of(*cs, owner_key, to.actor, use->pvp_force);
                if (!view || !(view->health > 0) || !recipient) return std::nullopt;
                auto sorting_use = *use;
                sorting_use.target_is_source = to.actor == actor;
                sorting_use.target_is_instigator = recipient->candidate.is_source;
                sorting_use.target_candidate = recipient->candidate;
                sorting_use.caster_at = cs->position_current;
                sorting_use.target_at = recipient->at;
                return aoc::net::friendly_target_priority(*sorting, from, to, *view,
                    *server.stat_design_, &sorting_use);
            });
        targets.clear();
        for (const auto i : order) targets.push_back(bodies[i].actor);
        return true;
    } catch (const aoc::stats::ExpressionError& error) {
        spdlog::warn("[Combat] {} target sorting refused: {}", targeting, error.what());
        return false;
    }
}

std::vector<uint64_t> GameServer::EffectRelay::creatures_around(uint64_t from, const std::string& targeting,
                                                                uint64_t targeting_id, const std::string& owner_key) {
    const auto* origin = server.npc_combat().find(from);
    const auto* area = server.targeting_catalog().volumes_named(targeting, targeting_id);
    if (!origin || !area) return {};
    // Read as `walk_zone_recursion` reads an area around a creature: no
    // facing (the Bounce's sphere sits at the record's own location zero,
    // design/targeting-volumes.json Mage_EE_Lightning_Damage_Bounce), each
    // body's radius as slack, vertical floor bounds (`floor_dz`), fresh LOS
    // when the targeting record asks it (`asks_sight_on_hit()`, #1790 — prevents
    // Bard Discordant Note / Dissonance bounces from pulling mobs through floors
    // and walls in multi-storey dungeons like Steelbloom), and nobody a player
    // may not harm. Among the creatures its target's owner may meet: the bounce
    // of a hit on one character's own quest creature stays among that character's and the shared ones, and the bounce of a
    // hit on a shared creature does not reach any character's own (`creatures_near_for`).
    const auto* targeting_rec = server.targeting_catalog().record_named(targeting);
    const bool check_los = targeting_rec && targeting_rec->asks_sight_on_hit();
    const auto now = std::chrono::steady_clock::now();
    std::vector<std::pair<double, uint64_t>> found;
    const auto* owner = server.clients_.find(owner_key);
    const auto* target_owner = server.quest_spawn_actors_.owner_of(from);
    const std::string character = target_owner ? *target_owner : std::string();
    for (const auto& [actor, npc] : server.creatures_near_for(character, origin->x, origin->y, aoc::abilities::bound_of(*area),
                                                              server.config_.combat.body_radius_scale)) {
        if (!npc.attackable()) continue;
        if (actor != from && !(owner ? server.player_may_harm(*owner, npc) : server.player_may_harm(npc))) continue;
        const double body = npc.body_radius_cm * server.config_.combat.body_radius_scale;
        const double dx = npc.x - origin->x;
        const double dy = npc.y - origin->y;
        const double floor_dz = npc.floor_cm() - origin->floor_cm();
        const bool inside = std::any_of(area->begin(), area->end(),
            [&](const aoc::abilities::AbilityReach& shape) {
                return shape.contains(dx, dy, 0.0, body, 1.0, false, false, floor_dz);
            });
        if (!inside) continue;
        if (check_los && actor != from && !server.npc_sees_npc(*origin, npc, now, false, false)) continue;
        found.emplace_back(std::hypot(dx, dy, npc.z - origin->z), actor);
    }
    std::sort(found.begin(), found.end());
    std::vector<uint64_t> out;
    out.reserve(found.size());
    for (const auto& [distance, actor] : found) out.push_back(actor);
    return out;
}

std::vector<uint64_t> GameServer::EffectRelay::enemies_around(uint64_t actor, const std::string& owner_key,
                                                              const std::string& targeting, uint64_t targeting_id) {
    // Two creature-owned cases reach here (`EffectEngine::strikes_enemies_around`):
    //  1. A creature's own self-centered aura tick (`*creature == actor`, #1325, gated by `aura_ticks`).
    //  2. An enemy-centered recursive AoE from a creature (`*creature != actor`, e.g. Firebrand's
    //     `LivingBomb_TriggerExplosion_Hit -> LivingBomb_Hit` over a 300 cm sphere around the bombed player).
    const auto creature = aoc::world::npc_owner_actor(owner_key);
    if (!creature) return {};
    const bool self_aura = (*creature == actor);
    if (self_aura && !server.creature_ai().creature_effects.aura_ticks) return {};
    const auto* npc = server.npc_combat().find(*creature);
    if (!npc || (self_aura && !npc->alive())) return {};
    aoc::net::CharacterPosition origin{npc->x, npc->y, npc->z};
    double facing = server.npc_facing(*npc);
    if (!self_aura) {
        const auto pos = position_of(actor);
        if (!pos) return {};
        origin = {(*pos)[0], (*pos)[1], (*pos)[2]};
        std::string target_key;
        if (const auto* tcs = server.connected_client_of_actor(actor, target_key)) facing = tcs->facing_deg;
    }
    // The record's volume at its own size: nothing scales an aura or bomb explosion by charge.
    constexpr double kAuraVolumeScale = 1.0;
    std::vector<uint64_t> out;
    for (const auto& [key, cs] : server.clients_) {
        if (cs.phase < ClientState::CONNECTED || !cs.position_current) continue;
        // Another character's own quest creature burns that character alone, as it fights no one else
        // (`quest_spawn_contenders`).
        if (!server.quest_spawn_actors_.visible_to(cs.char_id, *creature)) continue;
        if (!server.player_may_harm(cs, *npc)) continue;
        // The struck player's capsule against the record's own volume, as a creature's blow measures it
        // (`target_volume_contains_player`), in three dimensions.
        const auto inside = server.target_volume_contains_player(0, targeting, origin, facing, *cs.position_current,
                                                                 kAuraVolumeScale, targeting_id, cs.facing_deg);
        if (!inside || !*inside) continue;
        out.push_back(server.character_actor(key));
    }
    return out;
}

void GameServer::EffectRelay::spawn_lingering_zone(const std::string& hit_name, uint64_t target_actor,
                                                   const std::string& owner_key, uint64_t from_ability) {
    const auto zones = server.lingering_catalog().spawned_by(hit_name);
    if (zones.empty()) return;
    const auto owner_npc_actor = aoc::world::npc_owner_actor(owner_key);
    const aoc::world::NpcCombatant* owner_npc = owner_npc_actor ? server.npc_combat_.find(*owner_npc_actor) : nullptr;
    if (owner_npc_actor && !owner_npc) return;

    const auto resolve_anchor = [&](uint64_t anchor_actor, std::array<double, 3>& pos, double& standing,
                                    double& yaw) -> bool {
        if (const auto* anchor_npc = server.npc_combat_.find(anchor_actor)) {
            pos = {anchor_npc->x, anchor_npc->y, anchor_npc->z};
            standing = aoc::world::standing_height_of(anchor_npc->monster_definition);
            yaw = server.npc_facing(*anchor_npc);
            return true;
        }
        if (const auto p = position_of(anchor_actor)) {
            pos = *p;
            standing = aoc::world::kPlayerStandingHeightCm;
            std::string key;
            const auto* cs = server.connected_client_of_actor(anchor_actor, key);
            yaw = cs ? cs->facing_deg : 0.0;
            return true;
        }
        return false;
    };

    const std::string zone_owner = owner_npc ? owner_npc->id : owner_key;
    const aoc::world::ZoneStand stand{.creature = owner_npc != nullptr};
    const auto now = aoc::world::ZoneClock::now();
    for (const auto* zone : zones) {
        if (!zone) continue;
        const bool anchor_owner = (zone->origin == "Owner" || zone->origin == "Instigator");
        const uint64_t anchor_actor = anchor_owner ? actor_of(owner_key) : target_actor;
        std::array<double, 3> pos{};
        double standing = aoc::world::kPlayerStandingHeightCm;
        double yaw = 0.0;
        if (!resolve_anchor(anchor_actor, pos, standing, yaw)) continue;
        const auto placed = aoc::world::LingeringZonePlacement::resolve_creature_spot(
            &server.world_ground(), pos, standing, *zone, yaw);
        if (server.lingering_zones_.place(from_ability, zone_owner, *zone, placed[0], placed[1], placed[2], yaw, now,
                                          stand)) {
            spdlog::info("[Combat] {}'s {} spawns lingering zone {} at ({:.0f}, {:.0f}, {:.0f}) for {:.1f}s",
                         zone_owner, hit_name, zone->name, placed[0], placed[1], placed[2], zone->lifetime);
        }
    }
}

struct GameServer::FirebrandRelay final : aoc::world_bosses::IFirebrandSink {
    GameServer& server;
    explicit FirebrandRelay(GameServer& owner) : server(owner) {}

    aoc::world_bosses::BossTransform boss_transform(uint64_t boss_actor) const override {
        const auto* npc = server.npc_combat_.find(boss_actor);
        if (!npc || !npc->alive()) return {};
        return {npc->x, npc->y, npc->z, server.npc_facing(*npc), true};
    }

    std::vector<aoc::world_bosses::HatedPlayer> hated_players(uint64_t boss_actor) const override {
        std::vector<aoc::world_bosses::HatedPlayer> out;
        const auto* fight = server.npc_aggro_.find(boss_actor);
        if (!fight) return out;
        const uint64_t bomb_id = server.firebrand_encounter_
            ? server.firebrand_encounter_->config().living_bomb_effect_id
            : 0x5429e5c4e7fc0377ULL;
        for (const auto& [key, entry] : fight->hate) {
            if (aoc::world::pet_hate_owner(key)) continue;
            const auto* cs = server.clients_.find(key);
            if (!cs || cs->phase < ClientState::CONNECTED || !cs->position_current) continue;
            if (server.character_states_.is_dead(key) || cs->player_death.shown_dead()) continue;
            const uint64_t player_actor = server.character_actor(key);
            const bool has_bomb = server.effects_ && server.effects_->standing_effect(player_actor, bomb_id).has_value();
            const auto& at = *cs->position_current;
            out.push_back({key, at[0], at[1], at[2], has_bomb});
        }
        return out;
    }

    std::vector<aoc::world_bosses::OwnedFlamePatch> owned_flame_patches(uint64_t boss_actor) const override {
        std::vector<aoc::world_bosses::OwnedFlamePatch> out;
        const auto* npc = server.npc_combat_.find(boss_actor);
        if (!npc) return out;
        const uint64_t patch_id = server.firebrand_encounter_
            ? server.firebrand_encounter_->config().flame_patch_zone_id
            : 0x5429e5c4b5f90000ULL;
        const auto now = aoc::world::ZoneClock::now();
        for (const auto& z : server.lingering_zones_.all()) {
            if (z.creature() && z.owner() == npc->id && !z.expired(now) && z.record().id == patch_id) {
                out.push_back({z.instance(), z.x(), z.y(), z.z()});
            }
        }
        return out;
    }

    void land_hit_on_player(uint64_t boss_actor, const std::string& player_key, uint64_t ability_id,
                            uint64_t hit_id) override {
        const auto* npc = server.npc_combat_.find(boss_actor);
        auto* cs = server.clients_.find(player_key);
        if (!npc || !cs || !cs->position_current || server.character_states_.is_dead(player_key)) return;
        const auto* hit = server.effect_records().hit_by_id(hit_id);
        if (hit && hit->stat_mods.empty()) {
            aoc::abilities::NpcSwing swing;
            swing.ability_id = ability_id;
            aoc::abilities::NpcSwingLanding landing;
            landing.hit_id = hit_id;
            landing.kind = aoc::abilities::NpcLandingKind::Effects;
            server.confirm_npc_hit(*cs, cs->addr, player_key, *npc, swing, landing,
                                   aoc::abilities::NpcHitRoll{}, false, 0.0, 0.0, false);
        }
        auto use = server.creature_use(*npc);
        if (!use) return;
        use->target_at = *cs->position_current;
        use->target_facing_deg = cs->facing_deg;
        aoc::net::EffectEngine::CreatureLanding in;
        in.owner_key = use->owner_key.value_or(aoc::world::npc_owner_key(boss_actor));
        in.use = &*use;
        in.actor = server.character_actor(player_key);
        in.creature = boss_actor;
        in.ability = ability_id;
        in.hit = hit_id;
        in.self_effects = true;
        in.recursive = true;
        server.effects().land_from_creature(in);
    }

    void land_hit_on_npc(uint64_t boss_actor, uint64_t target_actor, uint64_t ability_id,
                         uint64_t hit_id) override {
        const auto* npc = server.npc_combat_.find(boss_actor);
        auto* victim = server.npc_combat_.mutable_find(target_actor);
        if (!npc || !victim) return;
        const auto* pre_hit = server.effect_records().hit_by_id(hit_id);
        if (pre_hit && pre_hit->stat_mods.empty() && ability_id != 0) {
            namespace emit = aoc::protocol::emit;
            auto instance = aoc::abilities::npc_on_npc_hit(
                emit::HitConfirmationCodec::instance_id(static_cast<uint32_t>(++server.hit_instance_counter_)),
                hit_id, emit::AbilityComponentCodec::kAbilityTypeId, ability_id,
                {npc->actor_guid, npc->server_id, npc->randomizer},
                {victim->actor_guid, victim->server_id, victim->randomizer},
                victim->x, victim->y, victim->z, aoc::abilities::NpcHitRoll{}, false, 0, 0.0, 0.0,
                aoc::abilities::impact_normal(victim->x, victim->y, victim->z, npc->x, npc->y, npc->z));
            instance.target.stat_mods.clear();
            const auto field = static_cast<uint32_t>(server.creature_ai().guards.third_party_field);
            try {
                const auto payload = emit::HitConfirmationCodec::batch(std::vector<emit::HitInstance>{instance});
                for (auto& [key, viewer] : server.clients_) {
                    if (viewer.bot || viewer.phase < ClientState::CONNECTED || !viewer.position_current) continue;
                    if (!server.watching(viewer, *npc)) continue;
                    if (target_actor != boss_actor && !server.watching(viewer, *victim)) continue;
                    server.send_controller_rpc(viewer, viewer.addr, key, field, payload);
                }
            } catch (const std::exception& ex) {
                spdlog::warn("[Combat] Firebrand {}'s hit {:#x} on {} was not built: {}",
                             npc->id, hit_id, victim->id, ex.what());
            }
        }
        if (auto use = server.creature_use(*npc)) {
            use->target_at = {victim->x, victim->y, victim->z};
            use->target_facing_deg = server.npc_facing(*victim);
            use->target_is_source = (target_actor == boss_actor);
            aoc::net::EffectEngine::CreatureLanding in;
            in.owner_key = use->owner_key.value_or(aoc::world::npc_owner_key(boss_actor));
            in.use = &*use;
            in.actor = target_actor;
            in.creature = boss_actor;
            in.ability = ability_id;
            in.hit = hit_id;
            in.self_effects = true;
            in.recursive = true;
            server.effects().land_from_creature(in);
        }
        // `General_Suicide_Damage` / `General_InstantKill_Damage` use `-GetStat(Health) - GetStat(Shield)` rather
        // than `EvalFormula(...)`, so creature-side EffectEngine coefficient parsing produces no blow; enforce
        // retail instant-kill when the hit's own stat_mods carry one of those lethal magnitudes.
        const auto* hit = server.effect_records().hit_by_id(hit_id);
        victim = server.npc_combat_.mutable_find(target_actor);
        npc = server.npc_combat_.find(boss_actor);
        if (!hit || !victim || !npc || !victim->alive()) return;
        const bool instant_kill = std::any_of(hit->stat_mods.begin(), hit->stat_mods.end(),
            [](const std::string& mod) {
                return mod == "General_Suicide_Damage" || mod == "General_InstantKill_Damage";
            });
        if (!instant_kill) return;
        const auto strike = server.npc_combat_.strike(target_actor, victim->health);
        if (!strike.hit) return;
        for (auto& [key, viewer] : server.clients_) {
            if (server.watching(viewer, *victim)) server.replicate_npc_health(viewer, viewer.addr, key, target_actor);
        }
        if (strike.killed) {
            server.effects().owner_dies(aoc::world::npc_owner_key(target_actor), target_actor, boss_actor);
            aoc::abilities::NpcSwing origin;
            origin.ability = hit->name;
            server.npc_killed_by_npc(*victim, *npc, strike, origin);
        }
    }

    uint64_t spawn_zone(uint64_t boss_actor, uint64_t source_ability_id, uint64_t record_id,
                        double x, double y, double z, bool paused) override {
        const auto* npc = server.npc_combat_.find(boss_actor);
        const auto* zone = server.lingering_catalog().find_by_id(record_id);
        if (!npc || !zone) return 0;
        const double yaw = server.npc_facing(*npc);
        const auto placed_spot = aoc::world::LingeringZonePlacement::resolve_creature_spot(
            &server.world_ground(), {x, y, z}, aoc::world::kPlayerStandingHeightCm, *zone, yaw);
        const auto* stood = server.lingering_zones_.place(
            source_ability_id, npc->id, *zone, placed_spot[0], placed_spot[1], placed_spot[2], yaw,
            aoc::world::ZoneClock::now(), aoc::world::ZoneStand{.creature = true});
        if (!stood) return 0;
        const uint64_t handle = stood->instance();
        if (paused) server.lingering_zones_.pause(handle);
        return handle;
    }

    void set_zone_paused(uint64_t zone_handle, bool paused) override {
        server.lingering_zones_.set_paused(zone_handle, paused);
    }

    void fade_zone(uint64_t zone_handle) override {
        server.lingering_zones_.expire_now(zone_handle);
    }

    uint64_t spawn_minion(uint64_t boss_actor, const std::string& class_path, int32_t level, int32_t elite_rank,
                          double x, double y, double z, double yaw_deg) override {
        if (!server.config_.native_mode || server.is_relay_mode() || !server.population_initialized_) return 0;
        try {
            server.ensure_stat_design();
            if (!server.stat_design_) return 0;
            const auto definition = server.monster_spawns_.catalog(server.config_.monster_blueprints).find(class_path);
            if (!definition) return 0;
            aoc::world::NpcPlacement placement;
            placement.id = "firebrand-minion-" + std::to_string(++server.creature_add_counter_);
            placement.archetype = definition->archetype;
            placement.monster_definition = definition;
            placement.body_radius_cm = definition->body_radius_cm;
            placement.role = aoc::world::NpcRole::Ambient;
            placement.region = "WORLDBOSS";
            placement.level = level;
            placement.elite_rank = elite_rank;
            placement.respawn_seconds = placement.respawn_seconds_min = placement.respawn_seconds_max = 0;
            const double standing = aoc::world::standing_height_of(definition);
            std::array<double, 3> spot{x, y, z};
            if (const auto floor = server.nav_floor_under(x, y, z, standing)) {
                spot[2] = *floor + standing;
            } else {
                const auto ground = server.gm_authored_spot(definition, x, y, z, /*own_body=*/true);
                if (std::abs(ground[2] - z) <= 300.0) spot = ground;
            }
            placement.x_cm = spot[0];
            placement.y_cm = spot[1];
            placement.z_cm = spot[2];
            placement.yaw_deg = yaw_deg;
            placement.behaviour = aoc::world::MobBehaviour::Data;
            if (const auto* boss = server.npc_combat_.find(boss_actor)) {
                placement.world_boss_tuned = boss->world_boss_tuned;
            }
            const auto& entry = server.stand_placed_creature(std::move(placement));
            const uint64_t actor = entry.guids.actor.ObjectId;
            server.npc_scan_grid_.built = false;
            server.creature_add_actors_.insert(actor);
            server.creature_add_copy_threat(boss_actor, actor, false);
            return actor;
        } catch (const std::exception& error) {
            spdlog::warn("[WorldBoss] Firebrand {:#x} Flame Minion spawn failed: {}", boss_actor, error.what());
            return 0;
        }
    }

    bool npc_alive(uint64_t npc_actor) const override {
        const auto* npc = server.npc_combat_.find(npc_actor);
        return npc && npc->alive();
    }

    void set_boss_targetability(uint64_t boss_actor, bool invulnerable, bool not_targetable) override {
        server.set_npc_targetability(boss_actor, invulnerable, not_targetable);
        const bool hide = invulnerable && not_targetable;
        for (auto& [key, cs] : server.clients_) {
            if (cs.phase < ClientState::CONNECTED) continue;
            server.send_npc_nameplate(cs, key, boss_actor, hide);
        }
    }

    void move_boss(uint64_t boss_actor, double x, double y, double z, double yaw_deg,
                   double vx, double vy, double vz, bool moving, bool airborne) override {
        auto* npc = server.npc_combat_.mutable_find(boss_actor);
        if (!npc) return;
        npc->x = x;
        npc->y = y;
        npc->z = z;
        npc->moving = moving;
        server.npc_combat_.moved(boss_actor);
        server.npc_facing_[boss_actor] = yaw_deg;
        constexpr uint8_t kMoveNavWalkingPacked = 10;  // MOVE_NavWalking (2) | 8
        constexpr uint8_t kMoveFlyingPacked = 13;      // MOVE_Flying (5) | 8
        // Never carry server_time on stationary/instant mode flips or snaps; smooth only continuous moving ticks.
        NpcMoveOptions how = moving ? server.fight_update(false) : NpcMoveOptions{.reliable = true};
        how.vz = moving ? vz : 0.0;
        how.replicated_mode = airborne ? kMoveFlyingPacked : kMoveNavWalkingPacked;
        if (airborne) how.movement_input_override = 0;
        server.send_npc_movement_to_watchers(*npc, yaw_deg, moving ? vx : 0.0, moving ? vy : 0.0, how);
    }

    void walk_boss_to(uint64_t boss_actor, double x, double y, double z, double arrival_cm) override {
        const auto* npc = server.npc_combat_.find(boss_actor);
        if (!npc || !npc->alive()) return;
        const double dist = std::hypot(x - npc->x, y - npc->y);
        const double stop_cm = std::max(0.0, arrival_cm);
        if (dist <= stop_cm) return;
        const double speed = server.run_speed(*npc);
        if (!(speed > 0.0)) return;
        const double seconds = std::max(1.0, dist / speed + 1.0);
        auto walker = server.start_walker(*npc, x, y, z, speed, seconds, stop_cm);
        walker.move_to = true;
        spdlog::info("[Movement] {} walks back to takeoff ({:.1f} m at {:.0f} cm/s)", npc->id, dist / 100.0, speed);
        server.npc_walkers_.insert_or_assign(boss_actor, std::move(walker));
    }

    void clear_npc_effect(uint64_t boss_actor, uint64_t target_actor, uint64_t effect_id) override {
        if (!server.effects_) return;
        server.effects_->release(target_actor, effect_id, aoc::world::npc_owner_key(boss_actor),
                                 aoc::world::EffectClock::now());
    }
};

aoc::world_bosses::FirebrandEncounterService& GameServer::firebrand_encounter() {
    if (!firebrand_encounter_) {
        firebrand_relay_ = std::make_unique<FirebrandRelay>(*this);
        firebrand_encounter_ = std::make_unique<aoc::world_bosses::FirebrandEncounterService>(*firebrand_relay_);
    }
    return *firebrand_encounter_;
}

struct GameServer::TumokMushroomRelay final : aoc::world_bosses::ITumokMushroomSink {
    GameServer& server;
    explicit TumokMushroomRelay(GameServer& owner) : server(owner) {}

    aoc::abilities::NpcSwing make_grab_swing(const aoc::world_bosses::TumokMushroomConfig& config) const {
        aoc::abilities::NpcSwing swing;
        swing.ability = config.grab_ability_name;
        swing.ability_id = config.grab_ability_id;
        swing.montage = server.cast_sections().montage(config.grab_ability_name, 0);
        swing.cast_duration = config.cast_duration_s;
        swing.motion_only = true;
        return swing;
    }

    aoc::world_bosses::TumokActorSpot actor_spot(uint64_t actor) const override {
        const auto* npc = server.npc_combat_.find(actor);
        if (!npc) return {};
        return {npc->x, npc->y, npc->z, npc->alive()};
    }

    void stop_boss_walk(uint64_t boss_actor) override {
        if (const auto* boss = server.npc_combat_.find(boss_actor)) {
            server.stop_chase(*boss);
        }
    }

    void move_boss_toward(uint64_t boss_actor, uint64_t mushroom_actor,
                          double x, double y, double z, double arrival_cm) override {
        const auto* boss = server.npc_combat_.find(boss_actor);
        const auto* mushroom = server.npc_combat_.find(mushroom_actor);
        if (!boss || !boss->alive() || !mushroom || !mushroom->alive()) return;
        aoc::world::Contender target;
        target.key = aoc::world::npc_hate_key(mushroom_actor);
        target.x_cm = x;
        target.y_cm = y;
        target.z_cm = z;
        target.alive = true;
        const double standing = aoc::world::standing_height_of(mushroom->monster_definition);
        target.floor_cm = z - standing;
        target.floor_grounded = true;
        ChaseStop stop;
        const double stop_cm = std::max(0.0, arrival_cm - 50.0);
        stop.reach_cm = stop_cm;
        stop.arrival_edge_cm = stop_cm;
        stop.radii_cm = 0.0;
        stop.speed_multiplier = 1.0;
        server.chase(*boss, target, stop);
    }

    void face_point(uint64_t boss_actor, double x, double y, std::chrono::steady_clock::time_point now) override {
        const auto* boss = server.npc_combat_.find(boss_actor);
        if (!boss || !boss->alive()) return;
        aoc::world::Contender spot;
        spot.x_cm = x;
        spot.y_cm = y;
        spot.z_cm = boss->z;
        spot.alive = true;
        server.face_target(*boss, spot, now, std::nullopt);
    }

    bool announce_grab(uint64_t boss_actor, uint64_t mushroom_actor, double x, double y, double z,
                       const aoc::world_bosses::TumokMushroomConfig& config) override {
        auto* boss = server.npc_combat_.mutable_find(boss_actor);
        if (!boss || !boss->alive()) return false;
        aoc::world::Contender spot;
        spot.key = aoc::world::npc_hate_key(mushroom_actor);
        spot.x_cm = x;
        spot.y_cm = y;
        spot.z_cm = z;
        spot.alive = true;
        const auto swing = make_grab_swing(config);
        return server.announce_npc_attack(*boss, swing, spot, config.anim_end_s, false);
    }

    void end_grab(uint64_t boss_actor, bool interrupted,
                  const aoc::world_bosses::TumokMushroomConfig& config) override {
        auto* boss = server.npc_combat_.mutable_find(boss_actor);
        if (!boss) return;
        const auto swing = make_grab_swing(config);
        server.end_npc_attack(*boss, swing, false, 0, interrupted);
    }

    bool stomp_mushroom(uint64_t boss_actor, uint64_t mushroom_actor,
                        const aoc::world_bosses::TumokMushroomConfig& config) override {
        auto* mushroom = server.npc_combat_.mutable_find(mushroom_actor);
        const auto* boss = server.npc_combat_.find(boss_actor);
        if (!mushroom || !mushroom->alive() || !boss) return false;
        // Mark `StompedByCyclops = 1` and `death_burst_fell = true` so `land_npc_death_burst` suppresses
        // the player `CyclopsShamanMushroom_DeathHeal` pool.
        server.npc_aggro_.fight(mushroom_actor).flags["StompedByCyclops"] = 1;
        mushroom->death_burst_fell = true;
        server.stop_chase(*mushroom);
        server.channel_death_service_.on_target_died(mushroom_actor);
        if (!server.npc_combat_.kill(mushroom_actor)) return false;
        for (auto& [key, viewer] : server.clients_) {
            if (viewer.phase >= ClientState::CONNECTED &&
                (server.population_actors_.count(mushroom_actor) ? server.npc_observed(viewer, mushroom_actor)
                                                                 : server.watching(viewer, *mushroom) != 0)) {
                server.replicate_npc_health(viewer, viewer.addr, key, mushroom_actor);
            }
        }
        server.queue_world_death(*mushroom);
        server.effects().owner_dies(aoc::world::npc_owner_key(mushroom_actor), mushroom_actor, boss_actor);
        server.damage_ledger_.erase(mushroom_actor);
        server.npc_aggro_.forget(mushroom_actor);
        spdlog::info("[WorldBoss] {} stomps mature mushroom {} ({:#x}), suppressing DeathHeal",
                     boss->id, mushroom->id, mushroom_actor);
        (void)config;
        return true;
    }

    void heal_boss(uint64_t boss_actor, const aoc::world_bosses::TumokMushroomConfig& config) override {
        auto* boss = server.npc_combat_.mutable_find(boss_actor);
        if (!boss || !boss->alive() || boss->max_health <= 0) return;
        const double heal_amount =
            std::max(1.0, std::round(static_cast<double>(boss->max_health) * config.heal_fraction));
        const float restored = server.npc_combat_.restore(boss_actor, static_cast<float>(heal_amount));
        for (auto& [key, viewer] : server.clients_) {
            if (viewer.phase < ClientState::CONNECTED) continue;
            if (server.population_actors_.count(boss_actor) ? server.npc_observed(viewer, boss_actor)
                                                            : server.watching(viewer, *boss) != 0) {
                server.replicate_npc_health(viewer, viewer.addr, key, boss_actor);
            }
        }
        namespace emit = aoc::protocol::emit;
        emit::HitInstance instance;
        instance.instance =
            emit::HitConfirmationCodec::instance_id(static_cast<uint32_t>(++server.hit_instance_counter_));
        instance.hit_record = config.grab_heal_hit_id;
        instance.source_type = emit::AbilityComponentCodec::kAbilityTypeId;
        instance.source_record = config.grab_ability_id;
        instance.instigator = {boss->actor_guid, boss->server_id, boss->randomizer};
        instance.source = {boss->actor_guid, boss->server_id, boss->randomizer};
        instance.target.component = {
            boss->capsule_guid ? boss->capsule_guid : boss->actor_guid, boss->server_id, boss->randomizer};
        instance.target.x_cm = boss->x;
        instance.target.y_cm = boss->y;
        instance.target.z_cm = boss->z;
        instance.target.stat_mods.push_back({config.grab_heal_mag_id, static_cast<float>(heal_amount), restored});
        const auto field = static_cast<uint32_t>(server.creature_ai().guards.third_party_field);
        try {
            const auto payload = emit::HitConfirmationCodec::batch(std::vector<emit::HitInstance>{instance});
            for (auto& [key, viewer] : server.clients_) {
                if (viewer.bot || viewer.phase < ClientState::CONNECTED || !viewer.position_current) continue;
                if (!server.watching(viewer, *boss)) continue;
                server.send_controller_rpc(viewer, viewer.addr, key, field, payload);
            }
        } catch (const std::exception& ex) {
            spdlog::warn("[WorldBoss] Tumok {}'s mushroom heal confirmation {:#x} was not built: {}",
                         boss->id, config.grab_heal_hit_id, ex.what());
        }
        spdlog::info("[WorldBoss] {} heals for {:.0f} (+{:.0f}% MaxHealth -> {}/{}) from mature mushroom",
                     boss->id, restored, config.heal_fraction * 100.0, boss->health, boss->max_health);
    }
};

aoc::world_bosses::TumokMushroomService& GameServer::tumok_mushrooms() {
    if (!tumok_mushrooms_) {
        tumok_mushroom_relay_ = std::make_unique<TumokMushroomRelay>(*this);
        tumok_mushrooms_ = std::make_unique<aoc::world_bosses::TumokMushroomService>(*tumok_mushroom_relay_);
    }
    return *tumok_mushrooms_;
}

void GameServer::EffectRelay::effect_dealt(const std::string& owner_key, uint64_t actor,
                  const std::vector<aoc::net::EffectDamage>& dealt,
                  uint64_t source, uint64_t effect_record) {
    server.land_effect_damage(owner_key, actor, dealt, source, effect_record);
}

std::optional<std::string> GameServer::EffectRelay::key_of(uint64_t actor) {
    if (const auto character = server.character_effects_.character_of(actor))
        return server.caster_of(*character);
    if (server.npc_combat().find(actor)
        // The generation first: a map lookup, where the owner is a walk over every connection.
        || (server.pet_effects_.generation(actor) && server.pet_owner_of(actor))
        || (server.mount_effects_.generation(actor) && server.mount_owner_of(actor)))
        return aoc::world::npc_owner_key(actor);
    return std::nullopt;
}

void GameServer::EffectRelay::effect_restored(const std::string& owner_key, uint64_t actor,
                     const aoc::net::EffectDamage& heal, float amount, uint64_t source) {
    server.show_effect_heal(owner_key, actor, heal, amount, source);
}

void GameServer::EffectRelay::effect_moved(const std::string& owner_key, uint64_t actor,
                     const aoc::net::EffectDamage& moved, float gained, uint64_t reaction) {
    server.show_effect_move(owner_key, actor, moved, gained, reaction);
}

void GameServer::EffectRelay::effect_gained(const std::string& owner_key, uint64_t actor,
                     const aoc::net::EffectDamage& moved, float gained, uint64_t source_type, uint64_t source) {
    server.show_effect_gain(owner_key, actor, moved, gained, source_type, source);
}

bool GameServer::GatherableActorRelay::deliver(ClientState& cs, const std::string& client_key, uint32_t channel,
            aoc::net::PopulationDelivery& delivery) {
    return server.deliver_population_view(cs, client_key, delivery, channel);
}

bool GameServer::GatherableActorRelay::send_reliable(ClientState& cs, const std::string& client_key, uint32_t channel,
                   const aoc::protocol::emit::BunchWriter& block) {
    return server.send_reliable_blocks(cs, cs.addr, client_key, channel, block);
}

bool GameServer::GatherableActorRelay::close_dormancy(ClientState& cs, const std::string& client_key, uint32_t channel) {
    return server.send_channel_close(cs, cs.addr, client_key, channel,
                                     aoc::net::NpcEmitter::kCloseReasonDormancy, /*paused=*/false,
                                     /*remember=*/true);
}

bool GameServer::GatherableActorRelay::close_and_release(ClientState& cs, const std::string& client_key, uint32_t channel,
                       uint64_t actor) {
    return server.close_or_abandon_population_channel(cs, client_key, channel, actor);
}

bool GameServer::GatherableActorRelay::start_session(ClientState& cs, const std::string& client_key, aoc::world::GatheringSession session,
                   const aoc::world::CharacterSnapshot& state, const std::string& subject,
                   uint64_t gatherable_actor, uint8_t gatherable_rarity) {
    return server.start_interaction_session(cs, client_key, std::move(session), state, subject, "Gatherable",
                                            "", /*carcass_actor=*/0, gatherable_actor, gatherable_rarity);
}

bool GameServer::GatherableActorRelay::channeling_start(ClientState& cs, const std::string& client_key,
                      const aoc::protocol::emit::FIntrepidNetworkGUID& target) {
    return server.send_channeling_start(cs, cs.addr, client_key, target);
}

void GameServer::GatherableActorRelay::channeling_finish(ClientState& cs, const std::string& client_key,
                       const aoc::protocol::emit::FIntrepidNetworkGUID& target, uint8_t status) {
    if (!server.send_channeling_finish(cs, cs.addr, client_key, target, status))
        spdlog::warn("[Gatherable] ChannelingData finish could not be sent to {}", client_key);
}

void GameServer::GatherableActorRelay::grant_reward(ClientState& cs, const std::string& client_key, const aoc::world::CharacterSnapshot& state,
                  const aoc::world::GatheringNode& node,
                  const aoc::net::CharacterPosition& pile_position) {
    server.grant_gathering_reward(cs, cs.addr, client_key, state, node, pile_position);
}

std::optional<aoc::protocol::emit::FIntrepidNetworkGUID> GameServer::NodeLayoutRelay::pawn_guid(const std::string& client_key) {
    const auto pawn = server.pawn_reference(client_key);
    return aoc::protocol::emit::FIntrepidNetworkGUID{pawn.object_id, pawn.server_id, pawn.randomizer};
}

bool GameServer::NodeLayoutRelay::carries_crate(const ClientState& cs, const std::vector<int64_t>& wanted) {
    const auto wants = [&](uint64_t item) {
        return std::find(wanted.begin(), wanted.end(), static_cast<int64_t>(item)) != wanted.end();
    };
    // The crate on the back is in the character's snapshot (CharacterEquipmentSync), no database read; the
    // delivery itself takes the crate from the stored inventory, so this is only the scaffold's hint.
    if (const auto state = server.character_states_.find(cs.char_id);
        state && state->cargo_hold && wants(state->cargo_hold->item_id))
        return true;
    if (!server.construction_delivery_from_backpack_) return false;
    const auto inventory = server.inventory_repository().load(cs.char_id);   // the test path only
    if (!inventory) return false;
    for (const auto& [slot, stack] : inventory->backpack)
        if (wants(stack.variant.item_id)) return true;
    return false;
}

// The expansion's NodeModifications (design/building-node-mods.json): without the file no expansion names any, as no
// building gives a boon then.
std::vector<int64_t> GameServer::NodeLayoutRelay::expansion_modifications(int64_t expansion) {
    if (!server.building_node_mods_) return {};
    const auto& mods = server.building_node_mods_->expansion_mods(static_cast<uint64_t>(expansion));
    return std::vector<int64_t>(mods.begin(), mods.end());
}

aoc::net::PlotActors::SpawnFilter GameServer::starting_place_station_filter() const {
    aoc::net::OwnStations stations;
    std::set<uint64_t> spawns;  // for the log line only
    std::set<std::pair<uint64_t, uint64_t>> plots;
    for (const auto& site : station_sites_) {
        stations.add(site.spawn, site.placement.x_cm, site.placement.y_cm, site.placement.node, site.placement.plot);
        if (site.spawn) spawns.insert(site.spawn);
        if (site.placement.node && site.placement.plot) plots.emplace(site.placement.node, site.placement.plot);
    }
    if (!plots.empty() || !spawns.empty())
        spdlog::info("[PlotActors] {} starting-place plot(s) and {} station spawn(s) keep this server's own "
                     "stations; PlotActors stands none of those", plots.size(), spawns.size());
    // An NPC the population already stands (world.json's rows of the starting places, same instance within
    // StandingSpots' match radius) is not stood a second time.
    return [stations = std::move(stations), npcs = population_npc_spots()](const aoc::world::PlotActorSpawn& spawn) {
        if (spawn.kind == aoc::world::PlotActorKind::Npc)
            return npcs.stands(static_cast<uint64_t>(spawn.pop_instance_id), spawn.x, spawn.y);
        return (spawn.kind == aoc::world::PlotActorKind::Crafting ||
                spawn.kind == aoc::world::PlotActorKind::Processing) &&
               stations.owns(spawn);
    };
}

aoc::net::PlotCommissions GameServer::plot_commissions() {
    aoc::net::PlotCommissions out;
    out.on = crafting_settings().commission_boards;
    if (!out.on) {
        spdlog::info("[PlotActors] config/crafting.json's commission_boards is off: no node commission board or "
                     "drop box stands");
        return out;
    }
    const auto& catalog = commission_catalog();
    if (catalog.empty()) {
        // No catalog, no board class, drop box class or offers: a node board would stand with an empty list and say
        // nothing. DesignLibrary has said why the file is not in use.
        out.on = false;
        spdlog::info("[PlotActors] design/commissions.json is missing or was rejected: no node commission board or "
                     "drop box stands");
        return out;
    }
    out.box = catalog.box_class();
    for (const auto& site : commission_sites_) {
        const uint64_t spawn = site.board ? catalog.boards()[site.row].spawn : catalog.boxes()[site.row].spawn;
        const auto at = site.at();
        out.stands.add(spawn, at[0], at[1]);
    }
    if (!out.stands.empty())
        spdlog::info("[PlotActors] {} commission board(s) and drop box(es) are this server's own (C5); PlotActors "
                     "stands none of those twice", out.stands.size());
    return out;
}

bool GameServer::StationInteractionRelay::send_controller_rpc(ClientState& cs, const sockaddr_in& addr, const std::string& client_key, uint32_t field,
                         const aoc::protocol::emit::BunchWriter& parameters) {
    return server.send_controller_rpc(cs, addr, client_key, field, parameters).has_value();
}

std::vector<aoc::protocol::emit::CraftItemState> GameServer::StationInteractionRelay::processing_jobs(const std::string& client_key,
                                                                  const aoc::net::PlotActors::Station& station) {
    return server.processing_jobs().states(client_key, station);
}

aoc::world::GatheringNodeBiome GameServer::NodeBoardRelay::node_biome(const std::array<double, 3>& at) {
    return aoc::world::gathering_node_biome(server.creature_loot(), at, std::nullopt);
}

bool GameServer::NodeBoardRelay::open_board(ClientState& cs, const std::string& client_key,
                                            const aoc::world::CommissionBoardSite& site) {
    const auto state = server.character_states_.snapshot(client_key);
    if (!state) {
        spdlog::info("[Commission] {} opens {}: refused, no character state for the connection; nothing sent",
                     client_key, site.label);
        return false;
    }
    return server.open_commission_board(cs, client_key, *state, site);
}

void GameServer::NodeBoardRelay::open_turn_in_window(ClientState& cs, const std::string& client_key,
                                                     const std::string& id, const std::string& label, uint64_t node) {
    const auto state = server.character_states_.snapshot(client_key);
    if (!state) {
        spdlog::info("[Commission] {} opens {}: refused, no character state for the connection; nothing sent",
                     client_key, label);
        return;
    }
    server.open_turn_in_window(cs, client_key, *state, id, label, node);
}

void GameServer::NodeBoardRelay::open_mayoral_board(ClientState& cs, const std::string& client_key,
                                                    const aoc::net::MayoralBoardPress& board) {
    const auto state = server.character_states_.snapshot(client_key);
    if (!state) {
        spdlog::info("[Commission] {} opens {}: refused, no character state for the connection; nothing sent",
                     client_key, board.label);
        return;
    }
    server.open_mayoral_board(cs, client_key, *state, board);
}

bool GameServer::ConstructionDeliveryRelay::send_controller_rpc(ClientState& cs, const std::string& client_key, uint32_t field,
                         const aoc::protocol::emit::BunchWriter& parameters) {
    return server.send_controller_rpc(cs, cs.addr, client_key, field, parameters).has_value();
}

bool GameServer::ConstructionDeliveryRelay::send_pawn_rpc(ClientState& cs, const std::string& client_key, uint32_t field,
                   const aoc::protocol::emit::BunchWriter& parameters) {
    return server.send_pawn_rpc(cs, cs.addr, client_key, field, parameters);
}

bool GameServer::ConstructionDeliveryRelay::send_channel_block(ClientState& cs, const std::string& client_key, uint32_t channel,
                        const aoc::protocol::emit::BunchWriter& block) {
    return server.send_unreliable_block(cs, cs.addr, client_key, channel, block);
}

bool GameServer::ConstructionDeliveryRelay::send_channeling(ClientState& cs, const std::string& client_key,
                     const aoc::protocol::emit::FIntrepidNetworkGUID& target, bool started) {
    namespace emit = aoc::protocol::emit;
    const auto body = emit::CargoActorCodec::channeling(
        target, started ? emit::CargoActorCodec::kChannelStarted : emit::CargoActorCodec::kChannelFinished);
    emit::BunchWriter block;
    emit::append_component_block(block, body, server.interact_info_guid(client_key), true);
    return server.send_pawn_blocks(cs, cs.addr, client_key, block);
}

aoc::net::NodePlots::Also GameServer::ConstructionDeliveryRelay::reward_companion(const std::string& client_key, uint64_t currency, int64_t amount) {
    reward_balance.reset();
    const auto player = server.character_states_.snapshot(client_key);
    if (!player || player->identity.id.empty()) return {};
    return [this, id = player->identity.id, currency, amount](aoc::storage::pg::Session& session) {
        reward_balance = aoc::storage::pg::WalletStore::adjust(session, id, currency, amount, {aoc::storage::pg::MoneyReason::ConstructionReward});
    };
}

void GameServer::ConstructionDeliveryRelay::reward_stored(ClientState& cs, const std::string& client_key, uint64_t currency) {
    const auto player = server.character_states_.snapshot(client_key);
    if (!player || !reward_balance) return;
    server.stored_.apply_adjusted(player->identity.id, currency, *reward_balance);
    reward_balance.reset();
    if (const auto now = server.character_states_.snapshot(client_key))
        server.replicate_wallet(cs, cs.addr, client_key, *now);
}

aoc::net::NodePlots::Also GameServer::ConstructionDeliveryRelay::reputation_companion(const std::string& client_key, int64_t node, float amount) {
    const auto player = server.character_states_.snapshot(client_key);
    if (!player || player->identity.id.empty()) return {};
    // Retail pays the reputation of a delivery to the citizens of the node only (Player_Construction_Contribution_Reward's container is
    // gated by Node_IsPlayerCitizenOfNode); a stranger's crate still earns the Node_Currency.
    if (!server.node_citizen_of(player->identity.id, node)) return {};
    return server.node_reputations_.grant(player->identity.id, node, amount);
}

void GameServer::ConstructionDeliveryRelay::reputation_stored(ClientState& cs, const std::string& client_key, int64_t node) {
    const auto player = server.character_states_.snapshot(client_key);
    if (!player) return;
    server.node_reputations_.committed(player->identity.id, node);
    server.replicate_reputation(cs, cs.addr, client_key, *player);
}

std::optional<int64_t> GameServer::ConstructionDeliveryRelay::deliver_carried_crate(ClientState& cs, const std::string& client_key,
                                             const std::vector<int64_t>& wanted, const Commit& commit) {
    const auto player = server.character_states_.snapshot(client_key);
    const auto before = player ? server.inventory_repository().load(player->identity.id) : std::nullopt;
    if (!before || !before->equipment.contains(aoc::items::EquipSlot::CargoHold)) {
        spdlog::info("[Construction] {}: no crate on the back", client_key);
        return std::nullopt;
    }
    const auto& crate = before->equipment.at(aoc::items::EquipSlot::CargoHold);
    const auto item = static_cast<int64_t>(crate.variant.item_id);
    if (std::find(wanted.begin(), wanted.end(), item) == wanted.end()) {
        spdlog::info("[Construction] {}: the crate on the back ({:#x}) is not one this project takes",
                     client_key, item);
        return std::nullopt;
    }
    aoc::items::InventorySnapshot after;
    if (!commit(item, [&] {
            server.postgres_inventory().with_reason({aoc::storage::pg::ItemReason::ConstructionDelivery}, [&] {
                after = server.equipment_service().remove_item(player->identity.id, player->identity.class_name,
                                                               server.kBackpackStorage.capacity, crate.id);
            });
        }))
        return std::nullopt;
    aoc::net::world_state::CharacterEquipmentSync{server.character_states_, &server.equipment_service()}
        .apply(player->identity.id, after);
    if (!server.send_storage_change(cs, cs.addr, client_key, *before, after, "", "Construction"))
        cs.equipment_restore_sent = false;  // the containers go out again on the next heartbeat
    server.sync_trader_sell_crate(cs, client_key, server.trader_back_of(after));
    return item;
}

std::optional<int64_t> GameServer::ConstructionDeliveryRelay::deliver_backpack_crate(ClientState& cs, const std::string& client_key,
                                              const std::vector<int64_t>& wanted, const Commit& commit) {
    const auto player = server.character_states_.snapshot(client_key);
    const auto before = player ? server.inventory_repository().load(player->identity.id) : std::nullopt;
    if (!before) return std::nullopt;
    for (const auto& [slot, stack] : before->backpack) {
        const auto item = static_cast<int64_t>(stack.variant.item_id);
        if (std::find(wanted.begin(), wanted.end(), item) == wanted.end()) continue;
        std::optional<aoc::items::InventorySnapshot> taken;
        if (!commit(item, [&] {
                server.postgres_inventory().with_reason({aoc::storage::pg::ItemReason::ConstructionDelivery}, [&] {
                    taken = server.equipment_service().take_stacks(
                        player->identity.id, player->identity.class_name, server.kBackpackStorage.capacity,
                        {{aoc::items::Container::backpack(), slot, 1u, stack.id}});
                });
                if (!taken) throw std::runtime_error("the crate is not in that backpack slot");
            }))
            return std::nullopt;
        aoc::net::world_state::CharacterEquipmentSync{server.character_states_, &server.equipment_service()}
            .apply(player->identity.id, *taken);
        if (!server.send_storage_change(cs, cs.addr, client_key, *before, *taken, "", "Construction"))
            cs.equipment_restore_sent = false;  // fall back to re-delivering the containers
        return item;
    }
    return std::nullopt;
}

void GameServer::ConstructionDeliveryRelay::crate_turned_in(ClientState&, const std::string& client_key, uint64_t crate_type) {
    server.destinies_.on_event(client_key, aoc::destinies::event::with_id(aoc::destinies::DestinyEvent::Kind::TurnInCrate, crate_type));
}

void GameServer::init_landscape_floor() {
    try {
        landscape_floor_ = aoc::players::LandscapeFloor::load(config_.design_directory / "landscape-floor.json");
        if (const auto* kal = city_node_catalog().record(aoc::players::LandscapeFloor::kKalTorhumGuid))
            landscape_floor_->add_interim_node(*kal);
        remote_players_.set_floor(&*landscape_floor_);
        spdlog::info("[RemotePlayers] floor table: {} components ({} mesh left out)", landscape_floor_->size(),
                     landscape_floor_->mesh_skipped());
    } catch (const std::exception& error) {
        spdlog::warn("[RemotePlayers] no floor table, other players are opened without a floor: {}", error.what());
    }
}

aoc::net::GatherableActors& GameServer::gatherable_actors() {
    if (!gatherable_actors_) {
        // Read once, here, and injected -- not read from inside
        // GatherableActors itself (item 5); the same value
        // initialize_gatherable_spawns() below reads for the spawner's
        // own timer.
        const auto seconds = aoc::config::dev_settings::uint("AOC_GATHERABLE_RESPAWN_SECONDS");
        gatherable_actors_ = std::make_unique<aoc::net::GatherableActors>(
            gathering_catalog(), gatherable_actor_pid_catalog(), foliage_cell_catalog().visibility_radius_cm(),
            gatherable_actor_relay_, seconds ? std::optional<double>(seconds) : std::nullopt);
        gatherable_actors_->set_interact_reach_cm(interact_reach_cm());
        gatherable_actors_->set_workers(tick_workers_.get());
    }
    return *gatherable_actors_;
}

void GameServer::tick_gatherable_actors() {
    if (!config_.native_mode || is_relay_mode()) return;
    gatherable_actors().tick(clients_, population_tick_ms_, population_opens_per_tick_);
    // The freeholds' plants, under the same gate: the nodes they stand as are GatherableActors' and the component steps them once a second (freehold_planting.h `tick`).
    freehold_planting_.tick();
}

void GameServer::initialize_gatherable_spawns() {
    if (!config_.native_mode || is_relay_mode()) return;
    const auto seconds = aoc::config::dev_settings::uint("AOC_GATHERABLE_RESPAWN_SECONDS");
    const auto& gathering = gathering_catalog();
    const auto& foliage_cells = foliage_cell_catalog();
    const auto& foliage_instances = foliage_instance_positions();
    gatherable_spawn_runtime_ = std::make_unique<aoc::net::GatherableSpawnRuntime>(
        gathering, gatherable_actor_pid_catalog(), gathering_tuning(),
        seconds ? std::optional<double>(seconds) : std::nullopt, static_cast<uint32_t>(aoc::util::random_seed64()), gatherable_spawn_relay_,
        foliage_cells.visibility_radius_cm(), config_.require_database().url(),
        [&leveling = leveling_catalog()](uint64_t certification_id) { return leveling.tier_of(certification_id); });
    // Only a settlement's level raises T2/T3 around it: the Open Ocean's zone is a box round the whole world.
    gatherable_spawn_runtime_->service().follow_settlements(
        city_node_catalog().settlements_on_map(aoc::net::world_state::NodeLevelService::kMap));
    gatherable_spawn_runtime_->service().seed_node_levels(node_levels_.levels());
    // Where ZOI boxes overlap, the zone painted there decides an instance's location tags (GatherableSpawnIndex::load).
    if (creature_loot().has_zone_maps())
        gatherable_spawn_runtime_->service().use_painted_zois(
            [&loot = creature_loot()](double x, double y, double z) { return loot.zone_at(x, y, z).zoi_id; });
    // A rare on a Basalt or Granite rock opens leaning with the landscape, or with the cliff or rock mesh the rock
    // stands on, as retail's does (world/gathering/ground_lean.h).
    gatherable_spawn_runtime_->applier().set_lean_with_ground(
        !aoc::config::dev_settings::flag("AOC_GATHERABLE_GROUND_TILT_OFF"));
    gatherable_spawn_runtime_->applier().set_lean_with_floors(
        !aoc::config::dev_settings::flag("AOC_GATHERABLE_FLOOR_TILT_OFF"));
    // The retail floor's nodes past the band stand spread out, not where the pool's stones are dense (world/gathering/dynamic_gathering.h).
    gatherable_spawn_runtime_->service().set_floor_spread(!aoc::config::dev_settings::flag("AOC_GATHER_FLOOR_SPREAD_OFF"));
    gatherable_spawn_runtime_->start(config_.design_directory, gathering, foliage_cells, foliage_instances,
                                      [this] { return synchronized_seconds(); });
}

void GameServer::EmberspringRelay::home_attuned(ClientState& cs, const std::string& client_key, const std::string& name) {
    // A story quest's attunement objective (story_quests.inl).
    try {
        server.credit_story_attunement(cs, client_key, name);
    } catch (const std::exception& ex) {
        spdlog::warn("[Quest] {}'s attunement at {} could not be credited: {}", client_key, name, ex.what());
    }
}

void GameServer::EmberspringRelay::save_position(const std::string& character_id, const std::string& world,
                   const aoc::net::CharacterPosition& position) {
    // Durable before it returns, like the store it replaces: the teleport is an event a crash
    // inside the writer's interval must not undo.
    if (!server.position_writer_.submit(character_id, world, position))
        throw std::invalid_argument("Invalid character position or identity");
    if (!server.position_writer_.flush_now(character_id))
        throw std::runtime_error("The position write failed; it stays queued");
}

bool GameServer::EmberspringRelay::send_pawn_rpc(ClientState& cs, const sockaddr_in& addr, const std::string& client_key,
                   uint32_t field_index, const aoc::protocol::emit::BunchWriter& parameters) {
    return server.send_pawn_rpc(cs, addr, client_key, field_index, parameters);
}

bool GameServer::EmberspringRelay::send_pawn_blocks(ClientState& cs, const sockaddr_in& addr, const std::string& client_key,
                      const aoc::protocol::emit::BunchWriter& blocks) {
    return server.send_pawn_blocks(cs, addr, client_key, blocks);
}

bool GameServer::EmberspringRelay::send_unreliable_pawn_block(ClientState& cs, const sockaddr_in& addr, const std::string& client_key,
                                const aoc::protocol::emit::BunchWriter& block) {
    return server.send_unreliable_block(cs, addr, client_key, server.kPawnChannel, block);
}

bool GameServer::EmberspringRelay::send_reliable_blocks(ClientState& cs, const sockaddr_in& addr, const std::string& client_key,
                          uint32_t channel, const aoc::protocol::emit::BunchWriter& blocks) {
    return server.send_reliable_blocks(cs, addr, client_key, channel, blocks);
}

aoc::protocol::emit::BunchWriter GameServer::EmberspringRelay::controller_rpc_block(
        uint32_t field_index, const aoc::protocol::emit::BunchWriter& parameters) {
    return server.controller_rpc_block(field_index, parameters);
}

bool GameServer::EmberspringRelay::send_chat_line(ClientState& cs, const sockaddr_in& addr, const std::string& client_key,
                    const std::string& text, aoc::protocol::emit::ChatCategory category) {
    return server.send_chat_line(cs, addr, client_key, text, category);
}

bool GameServer::EmberspringRelay::ride_own_mount(ClientState& cs, const std::string& client_key,
                    const aoc::protocol::emit::FIntrepidNetworkGUID& interactable,
                    std::optional<uint16_t> zone) {
    return server.interact_own_mount(cs, client_key, interactable, zone);
}

std::optional<aoc::world::CharacterSnapshot> GameServer::DurabilityRelay::character(const std::string& client_key) {
    return server.character_states_.snapshot(client_key);
}

std::optional<aoc::items::InventorySnapshot> GameServer::DurabilityRelay::inventory(const std::string& character_id) {
    return server.inventory_repository().load(character_id);
}

std::vector<std::string> GameServer::DurabilityRelay::online_client_keys() {
    // Iterated under whatever lock the caller holds (the keepalive's client_mu_), as the service's settings() runs.
    std::vector<std::string> keys;
    for (auto& [key, other] : server.clients_) {
        (void)other;
        keys.push_back(key);
    }
    return keys;
}

bool GameServer::DurabilityRelay::sync_worn_stats(const std::string& character_id,
                                                   const aoc::items::InventorySnapshot& inventory) {
    return aoc::net::world_state::CharacterEquipmentSync{server.character_states_, &server.equipment_service()}.apply(
        character_id, inventory);
}

std::shared_ptr<const aoc::stats::StatDesignData> GameServer::DurabilityRelay::stat_design() {
    return server.character_states_.stat_design();
}

std::optional<aoc::stats::StatSheetInput> GameServer::DurabilityRelay::sheet_input(const std::string& character_id) {
    return server.character_states_.sheet_input(character_id);
}

int GameServer::DurabilityRelay::certification_tier(uint64_t certification_id) {
    return server.leveling_catalog().tier_of(certification_id).value_or(0);
}

std::optional<std::vector<uint64_t>> GameServer::DurabilityRelay::player_alignments() {
    if (const auto* starting = server.alignment_catalog().player(); starting && !starting->alignments.empty())
        return starting->alignments;
    return std::nullopt;
}

std::string GameServer::DurabilityRelay::item_name(uint64_t item_id) {
    return server.item_display_name(item_id);
}

aoc::protocol::emit::ObjectReference GameServer::DurabilityRelay::worn_equipment_container(const std::string& client_key) {
    const auto block_ids = server.allocate_player_block(client_key);
    return aoc::protocol::emit::ObjectReference{block_ids.pawn + GameServer::kEquipmentStorage.index + 1, 0, 0};
}

aoc::protocol::emit::ObjectReference GameServer::DurabilityRelay::backpack_container(const std::string& client_key) {
    const auto block_ids = server.allocate_player_block(client_key);
    return aoc::protocol::emit::ObjectReference{block_ids.pawn + GameServer::kBackpackStorage.index + 1, 0, 0};
}

bool GameServer::DurabilityRelay::send_controller_rpc(ClientState& cs, const std::string& client_key,
                                                      uint32_t field_index,
                                                      const aoc::protocol::emit::BunchWriter& parameters) {
    return server.send_reliable_blocks(cs, cs.addr, client_key, server.kControllerChannel,
                                       server.controller_rpc_block(field_index, parameters));
}

bool GameServer::DurabilityRelay::callout(ClientState& cs, const std::string& client_key, const std::string& text) {
    return server.send_trade_callout(cs, client_key, text);
}

std::optional<std::string> GameServer::DurabilityRelay::open_repair_vendor(ClientState& cs, const std::string& client_key,
                                                                           const std::string& who, uint64_t vendor_def) {
    const auto* vd = server.vendor_catalog().vendor_def(vendor_def);
    if (!vd) {
        server.refuse_at_vendor(cs, client_key, who, "The store is closed.",
                                fmt::format("the repair names VendorDef {:#x}, which is no vendor's here", vendor_def));
        return std::nullopt;
    }
    const auto vendor = server.vendor_of_open_store(cs, client_key, who, *vd, "repairs at");
    if (!vendor) return std::nullopt;
    if (server.refused_while_dead(cs, client_key, "repair")) return std::nullopt;
    return vendor->words;
}

void GameServer::DurabilityRelay::refuse_at_vendor(ClientState& cs, const std::string& client_key, const std::string& who,
                                                   const std::string& line, const std::string& why) {
    server.refuse_at_vendor(cs, client_key, who, line, why);
}

std::optional<int64_t> GameServer::DurabilityRelay::repair_base(uint64_t item_id, uint8_t rarity) {
    return server.vendor_catalog().sell_base(item_id, rarity);
}

// Region 1 only: a top-of-file include would rebuild the other three parts of this file.
#include "features/live_rates/data/live_rates.h"
#include <limits>

aoc::net::RepairTax GameServer::DurabilityRelay::repair_tax(ClientState& cs, uint64_t vendor_def) {
    // The window copied FRuntimeTaxDetails from the VendorDef's TaxTag, walked up to the first unlocked overriding
    // row (HandleReceiveNodeTaxDetails, protocol-ref). Every row this server sends is unlocked, and the root always
    // carries bUseOverride, so that walk is NodeTaxes::tag_tax. station_tax(node, "") is the root only: a mayor's
    // override on the vendor's own tag would be quoted and not charged. The repair helper multiplies that raw
    // percent and flat; it does not apply the purchase citizenship modifier, so neither does the charge.
    if (!cs.vendor_store || cs.vendor_store->vendor_def != vendor_def) return {};
    uint64_t node = cs.vendor_store->node;
    if (!node && !cs.vendor_store->vendor.empty()) {
        if (const auto* npc = server.vendor_catalog().vendor_for(cs.vendor_store->vendor))
            if (const auto* place = server.vendor_catalog().place(npc->place)) node = place->node;
    }
    if (!node) return {};  // a store at no node: the window shows no tax (vendor_node_tax_percent's rule)
    if (!server.node_taxes_) return {0.5f, 0, static_cast<int64_t>(node)};  // market default, no table loaded
    const auto* vd = server.vendor_catalog().vendor_def(vendor_def);
    const auto row = server.node_taxes_->tag_tax(static_cast<int64_t>(node), vd ? vd->tax_tag : std::string{});
    return {row.tax_percent, row.flat_rate, static_cast<int64_t>(node)};
}

aoc::net::IDurabilitySink::Payment GameServer::DurabilityRelay::store_paying_copper(const std::string& character_id,
                                                                                   uint64_t copper, uint64_t tax,
                                                                                   int64_t node,
                                                                                   const std::function<void()>& store,
                                                                                   std::string& why) {
    // The repair's inventory save carries economy.adjust as its companion, as a purchase's does (vendors.cpp): the
    // mended gear and the debit stand together or neither does, and the database refuses a debit past the stored
    // balance (AR001). The tax in that debit goes to the vendor node's treasury in the same transaction, as a
    // purchase's does (AOC_VENDOR_TAX_TREASURY; 0 charges the player and credits nothing). The in-memory book is
    // updated after the commit, as a purchase's is.
    const bool tax_fits = tax > 0 && tax <= static_cast<uint64_t>(std::numeric_limits<int64_t>::max());
    const auto scaled = tax_fits ? aoc::live_rates::scale_settlement_treasury_credit(static_cast<int64_t>(tax)) : int64_t{0};
    const bool credit = scaled > 0 && node && server.node_plots_ &&
                        aoc::config::dev_settings::flag("AOC_VENDOR_TAX_TREASURY");
    const int64_t credited = credit ? server.node_plots_->creditable(node, scaled) : 0;
    int64_t treasury = 0;
    try {
        server.stored_.store_with_money(
            server.postgres_inventory(), character_id,
            {{server.copper_currency(), -static_cast<int64_t>(copper), {aoc::storage::pg::MoneyReason::Repair}}},
            store,
            [&](aoc::storage::pg::Session& session) {
                if (credited > 0)
                    treasury = aoc::storage::pg::NodePlotStore::credit_copper(
                        session, node, credited,
                        {aoc::storage::pg::MoneyReason::VendorTax, aoc::storage::pg::PartyKind::Character,
                         character_id});
            });
    } catch (const aoc::storage::pg::DatabaseError& ex) {
        if (ex.is(aoc::storage::pg::kInsufficientFunds)) return Payment::TooLittle;
        why = ex.what();
        return Payment::Failed;
    } catch (const std::exception& ex) {
        why = ex.what();
        return Payment::Failed;
    }
    if (credited > 0) server.node_plots_->adopt_copper(node, treasury);
    return Payment::Paid;
}

bool GameServer::DurabilityRelay::repair_paid(ClientState& cs, const std::string& client_key, uint64_t copper) {
    namespace emit = aoc::protocol::emit;
    const bool called = server.send_controller_rpc(cs, cs.addr, client_key, emit::VendorCodec::kClientShowCurrencyCallout,
                                                   emit::VendorCodec::currency_callout_parameters(
                                                       server.vendor_catalog().money_tier(), -static_cast<int64_t>(copper)))
                            .has_value();
    if (const auto now = server.character_states_.snapshot(client_key)) server.replicate_wallet(cs, cs.addr, client_key, *now);
    return called;
}

std::vector<std::pair<uint64_t, std::string>> GameServer::CastRelay::abilities_matching(const std::string& fragment) {
    std::vector<std::pair<uint64_t, std::string>> out;
    for (const auto* definition : server.ability_catalog().matching(fragment))
        out.emplace_back(definition->id, definition->name);
    return out;
}

std::vector<aoc::net::CastTarget> GameServer::CastRelay::creatures_near(const std::string& client_key) {
    std::vector<aoc::net::CastTarget> out;
    const auto* cs = server.clients_.find(client_key);
    if (!cs || !cs->position_current) return out;
    const auto& at = *cs->position_current;
    for (const auto& [actor, npc] : server.npc_combat().all())
        if (npc.attackable() && server.quest_spawn_actors_.visible_to(cs->char_id, actor))
            out.push_back({actor, npc.id, std::hypot(npc.x - at[0], npc.y - at[1]),
                           server.player_may_harm(*cs, npc),
                           aoc::net::bearing_deg(cs->facing_deg, npc.x - at[0], npc.y - at[1])});
    return out;
}

void GameServer::CastRelay::select(const std::string& client_key, std::optional<uint64_t> actor) {
    auto* cs = server.clients_.find(client_key);
    if (!cs) return;
    cs->active_target = {};
    if (actor) cs->active_target.ObjectId = *actor;
    // A player bot turns to what it casts at, as a player would before pressing: nobody else turns it, and the
    // players watching it see the turn (RemotePlayers sends a yaw change at rest). A player's own facing is its client's.
    if (const auto* npc = actor && cs->bot && cs->position_current ? server.npc_combat().find(*actor) : nullptr)
        cs->facing_deg = aoc::world::heading_deg(npc->x - (*cs->position_current)[0], npc->y - (*cs->position_current)[1]);
    spdlog::info("[Target] {} {} (by !cast)", client_key,
                 actor ? fmt::format("targets actor {:#x}", *actor) : std::string("clears its target"));
}


aoc::net::ICastSink::Pressed GameServer::CastRelay::press(const std::string& client_key, uint64_t ability, int32_t instance, int nth,
                                                    bool proc) {
    auto* cs = server.clients_.find(client_key);
    if (!cs) return {};
    const auto state = server.character_states_.snapshot(client_key);
    if (!state) return {};
    cs->current_use.begin(instance);
    const auto known = server.loadout_for(*state).records;
    if (std::find(known.begin(), known.end(), ability) == known.end()) {
        server.note_refusal(client_key, state->identity.name, server.ability_catalog().label(ability),
                            aoc::abilities::Refusal::NotInLoadout, "grant it first (!grant)");
        return {false, true};
}
    aoc::protocol::emit::AbilityTrigger trigger;
    trigger.ability_id = ability;
    trigger.client_instance_id = instance;
    // The step the client would pick for its own press: a Music's
    // montage for the instrument the character owns, a weapon
    // combo's next step in its chain.
    if (const auto* timing = server.timing_catalog().timing_of(server.ability_catalog(), ability)) {
        std::vector<std::string> owned;
        for (const auto& purchase : state->skills)
            if (const auto skill = server.skill_tree_catalog().skill_of_rank(purchase.rank))
                owned.push_back(server.skill_tree_catalog().skill_name(*skill));
        if (const auto step = aoc::abilities::instrument_step(*timing, owned)) trigger.animation_index = *step;
        else if (server.ability_catalog().label(ability).rfind("WeaponCombo_", 0) == 0) {
            // The picks of the weapon in hand decide whether the chain has its extended hit.
            server.ensure_stat_design();
            const bool extended =
                extended_finisher_standing(server.skill_tree_catalog(), server.stat_design_.get(), *state, cs->weapon_skill_line);
            if (const auto chain = aoc::abilities::combo_step(*timing, nth, proc, extended))
                trigger.animation_index = *chain;
        }
}
    server.use_ability(*cs, cs->addr, client_key, state, trigger);
    return {(cs->last_trigger_instance == instance && cs->last_trigger_ability == ability)
                || (cs->current_use.admitted && cs->current_use.use == instance && cs->current_use.ability == ability),
            cs->current_use.traced};
}

bool GameServer::CastRelay::busy(const std::string& client_key) {
    const auto* cs = server.clients_.find(client_key);
    return cs && std::chrono::steady_clock::now() < cs->animation_free_at;
}

void GameServer::CastRelay::reply(const std::string& client_key, const std::string& text) {
    // Into the running GM line's batch, so the inbox returns it too
    // (net/console/command_line.h, `ReplyRoute`); straight to chat
    // otherwise.
    if (server.reply_route_.take(client_key, text)) return;
    if (auto* cs = server.clients_.find(client_key)) server.send_chat_line(*cs, cs->addr, client_key, text);
}

void GameServer::CastRelay::refuse(const std::string& client_key, uint64_t ability, int32_t instance,
            aoc::abilities::Refusal why, const std::string& detail) {
    auto* cs = server.clients_.find(client_key);
    const auto state = server.character_states_.snapshot(client_key);
    if (!cs || !state) return;
    cs->current_use.begin(instance);
    server.note_refusal(client_key, state->identity.name, server.ability_catalog().label(ability), why, detail);
}

aoc::net::ICastSink::Prepared GameServer::CastRelay::prepare(const std::string& client_key, uint64_t ability, bool reset) {
    auto* cs = server.clients_.find(client_key);
    const auto state = server.character_states_.snapshot(client_key);
    if (!cs || !state) return {};
    const auto label = server.ability_catalog().label(ability);
    std::string filled;
    // Only the pools the ability's own costs name: a Mana song does
    // not get its caster's Health back (a heal test's `!hurt` stays).
    const auto* definition = server.ability_catalog().find(ability);
    const auto charged = definition ? aoc::abilities::charged_stats(*definition) : std::vector<uint64_t>{};
    for (const uint64_t stat : charged) {
        const auto vital = aoc::world::pool_of(stat);
        if (!vital) continue;
        const auto& pool = *vital == aoc::world::Vital::Health ? state->health
                         : *vital == aoc::world::Vital::Mana   ? state->mana
                                                               : state->stamina;
        if (pool.current < pool.maximum
            && server.character_states_.set_current(state->identity.id, *vital, pool.maximum))
            filled += fmt::format("{}{} {:.0f}->{:.0f}", filled.empty() ? "" : ", ",
                                  stat == aoc::world::kManaStat ? "Mana"
                                  : stat == aoc::world::kHealthStat ? "Health" : "Stamina",
                                  pool.current, pool.maximum);
    }
    if (!filled.empty()) spdlog::info("[Cast] --prep {}: pools filled ({})", label, filled);
    if (server.cooldown_ready(*cs, ability)) return {};
    if (reset) {
        server.reset_cooldown(*cs, client_key, ability, label);
        spdlog::info("[Cast] --prep=reset {}: cooldown reset", label);
        return {};
    }
    const auto owed = cs->cooldowns.find(server.cooldown_key(*cs, ability));
    const double wait = owed == cs->cooldowns.end() ? 0.0
        : aoc::abilities::charge_back_in(owed->second.refill_at, owed->second.due_at, owed->second.seconds,
                                         server.synchronized_seconds());
    return {false, std::max(0.0, wait)};
}

std::optional<aoc::net::WorldCharacter> GameServer::WorldRelay::character(const std::string& client_key) {
    const auto* cs = server.clients_.find(client_key);
    if (!cs || !cs->position_current) return std::nullopt;
    const auto state = server.character_states_.snapshot(client_key);
    aoc::net::WorldCharacter me;
    me.name = state ? state->identity.name : client_key;
    me.x = (*cs->position_current)[0];
    me.y = (*cs->position_current)[1];
    me.z = (*cs->position_current)[2];
    me.yaw = cs->facing_deg;
    me.pitch = cs->pitch_deg;
    if (cs->facing_at.time_since_epoch().count())
        me.yaw_age_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - cs->facing_at).count();
    if (state) me.hp = static_cast<int32_t>(std::lround(state->health.current));
    if (cs->active_target.is_valid()) me.target = fmt::format("{:#x}", cs->active_target.ObjectId);
    return me;
}

std::vector<aoc::net::WorldCreature> GameServer::WorldRelay::creatures(const std::string& client_key) {
    std::vector<aoc::net::WorldCreature> out;
    const auto* cs = server.clients_.find(client_key);
    if (!cs) return out;
    for (const auto& [actor, npc] : server.npc_combat().all()) {
        if (!server.npc_observed(*cs, actor)) continue;
        aoc::net::WorldCreature one{actor, npc.id, npc.archetype, npc.x, npc.y, npc.z, npc.health,
                                    npc.untouchable ? "untouchable" : npc.alive() ? "alive" : "dead"};
        one.hp_max = npc.max_health;
        if (const auto* bot = server.bots_.by_body(npc.id)) {
            one.side = bot->side == aoc::net::BotSide::Friend ? "friend" : "enemy";
            one.bot = bot->name;
        }
        one.party = server.bots_.in_party(npc.id);
        one.effects = aoc::world::effect_names(server.effect_world_, actor);
        out.push_back(std::move(one));
    }
    return out;
}

std::optional<aoc::net::WorldState> GameServer::WorldRelay::state(const std::string& client_key) {
    const auto* cs = server.clients_.find(client_key);
    const auto snapshot = server.character_states_.snapshot(client_key);
    if (!cs || !snapshot) return std::nullopt;
    aoc::net::WorldState out;
    out.name = snapshot->identity.name;
    out.hp = {snapshot->health.current, snapshot->health.maximum};
    out.mana = {snapshot->mana.current, snapshot->mana.maximum};
    out.stamina = {snapshot->stamina.current, snapshot->stamina.maximum};
    for (const auto& [stat, value] : snapshot->effect_stats) out.resources[stat] = value;
    const double clock = server.synchronized_seconds();
    for (const auto& [ability, owed] : cs->cooldowns) {
        if (owed.remaining >= owed.maximum) continue;
        out.cooldowns.push_back({server.ability_catalog().label(ability),
                                 aoc::abilities::charge_back_in(owed.refill_at, owed.due_at, owed.seconds, clock),
                                 owed.remaining, owed.maximum});
    }
    const auto now = std::chrono::steady_clock::now();
    if (const auto view = server.effect_world_.view(server.character_actor(client_key))) {
        for (const auto& effect : view->effects) {
            std::optional<double> left;
            if (effect.expires.time_since_epoch().count())
                left = std::max(0.0, std::chrono::duration<double>(effect.expires - now).count());
            aoc::net::add_effect(out.effects, {effect.name, effect.stacks, left, effect.instigator});
        }
    }
    if (now < cs->animation_free_at)
        out.casting = aoc::net::WorldState::Casting{
            server.ability_catalog().label(cs->last_trigger_ability), cs->last_trigger_instance,
            std::chrono::duration<double>(now - cs->ability_start).count()};
    out.dead = snapshot->dead;
    out.god = cs->invulnerable;
    return out;
}

bool GameServer::WorldRelay::turn(const std::string& client_key, double yaw_deg) {
    auto* cs = server.clients_.find(client_key);
    if (!cs || !cs->position_current) return false;
    // A bot has no pawn RPC to answer with: nothing echoes a client
    // move for it to wait on, so `!face turn on` would otherwise
    // wait forever. It has no facing to turn *from* either, so it is
    // simply set (net/test_player.h).
    if (cs->bot) { cs->facing_deg = yaw_deg; return true; }
    static const auto field = aoc::net::rpc::NetFunctionTable::index_of(
        "SetPlayerAndCameraRotation", aoc::net::rpc::NetFunctionTable::Cache::Pawn);
    return server.send_pawn_rpc(*cs, cs->addr, client_key, field.value_or(0),
                                aoc::protocol::emit::PlayerRotationCodec::parameters(0.0, yaw_deg, false));
}

void GameServer::WorldRelay::log(const std::string& line) { spdlog::info("{}", line); }

std::optional<std::string> GameServer::TestBotRelay::spawn_body(const std::string& owner, const aoc::net::Bot& bot,
                                      double ahead_cm) {
    auto* cs = server.clients_.find(owner);
    if (!cs || !cs->position_current) {
        reply(owner, "The server does not know where you are standing yet");
        return std::nullopt;
    }
    const auto archetype = server.default_spawn_archetype();
    if (archetype.empty()) {
        reply(owner, "No creature archetype is available to draw a bot with");
        return std::nullopt;
    }
    const auto& at = *cs->position_current;
    const auto spots = aoc::net::arc_ahead(at[0], at[1], cs->facing_deg, ahead_cm, 1, 0.0);
    if (spots.empty() || !aoc::net::valid_character_position({spots.front().x, spots.front().y, at[2]})) {
        reply(owner, "Outside the world: " + std::to_string(ahead_cm / 100.0) + " metres ahead");
        return std::nullopt;
    }
    // Drawn as a player (`!bot look player`): the bot's own name,
    // class and level on the body of the character that spawned it
    // (net/npc/player_body.h). Its combat entry is the creature's
    // either way.
    std::shared_ptr<const aoc::world::PlayerBodyLook> look;
    if (bot.as_player) {
        auto made = std::make_shared<aoc::world::PlayerBodyLook>();
        made->name = bot.name;
        made->class_name = bot.cls;
        made->level = bot.level;
        made->character_guid = aoc::net::bot_character_guid(bot.name);
        if (const auto state = server.character_states_.snapshot(owner)) {
            made->appearance = state->appearance;
            if (state->customization_declared) made->customization = state->customization;
        }
        spdlog::info("[Bots] {} drawn as a player: {} {}, body of {} ({} worn, customization {})", bot.name,
                     bot.cls, bot.level, owner, made->appearance.size(), made->customization ? "yes" : "no");
        look = std::move(made);
    }
    const auto body = server.spawn_for_gm(*cs, owner, archetype, 1, bot.level, 0,
                                          look ? aoc::net::NpcSpawnMode::PlayerBody
                                               : aoc::net::NpcSpawnMode::CapturedTemplate,
                                          0, {}, nullptr, &spots, look);
    if (body.empty()) {
        reply(owner, "Could not stand a body for " + bot.name);
        return std::nullopt;
    }
    return body;
}

bool GameServer::TestBotRelay::move_body(const std::string& owner, const std::string& body, double ahead_cm) {
    auto* cs = server.clients_.find(owner);
    if (!cs || !cs->position_current) return false;
    aoc::world::NpcCombatant* npc = server.npc_combat_.mutable_find_id(body);
    if (!npc) return false;
    const auto& at = *cs->position_current;
    const auto spot = aoc::net::arc_ahead(at[0], at[1], cs->facing_deg, ahead_cm, 1, 0.0).front();
    const double rise = server.terrain().rise(npc->x, npc->y, spot.x, spot.y).value_or(0.0);
    if (!aoc::net::valid_character_position({spot.x, spot.y, npc->z + rise})) {
        reply(owner, "Outside the world: " + std::to_string(ahead_cm / 100.0) + " metres ahead");
        return false;
    }
    const double was_x = npc->x, was_y = npc->y, was_z = npc->z;
    npc->x = spot.x;
    npc->y = spot.y;
    npc->z += rise;
    server.npc_combat_.moved(npc->actor_guid);
    server.npc_walkers_.erase(npc->actor_guid);
    if (!server.send_npc_movement(*cs, owner, *npc, spot.yaw_deg, 0, 0, NpcMoveOptions{}, nullptr)) {
        npc->x = was_x;
        npc->y = was_y;
        npc->z = was_z;
        server.npc_combat_.moved(npc->actor_guid);
        return false;
    }
    server.npc_facing_[npc->actor_guid] = spot.yaw_deg;
    return true;
}

std::optional<aoc::net::BotBody> GameServer::TestBotRelay::body_state(const std::string& body) {
    const auto* npc = server.npc_combat().find_id(body);
    if (!npc) return std::nullopt;
    aoc::net::BotBody out;
    out.x = npc->x; out.y = npc->y; out.z = npc->z;
    out.hp = npc->health; out.hp_max = npc->max_health;
    out.alive = npc->alive();
    out.effects = aoc::world::effect_names(server.effect_world_, npc->actor_guid);
    return out;
}

bool GameServer::TestBotRelay::player_named(const std::string& name) {
    for (const auto& [client_key, cs] : server.clients_) {
        const auto state = server.character_states_.snapshot(client_key);
        if (state && aoc::stats::ci_equals(state->identity.name, name)) return true;
    }
    return false;
}

void GameServer::TestBotRelay::log(const std::string& line) { spdlog::info("{}", line); }

std::optional<aoc::net::ISkillSink::Owner> GameServer::SkillRelay::owner(const std::string& client_key) {
    const auto state = server.character_states_.snapshot(client_key);
    if (!state) return std::nullopt;
    Owner out{state->identity.name, state->identity.class_name, {}, {}};
    if (const auto* cs = server.clients_.find(client_key)) {
        out.weapon_line = cs->weapon_skill_line;
        using aoc::abilities::AbilityLoadout;
        const AbilityLoadout loadout(server.ability_catalog(), &server.weapon_attack_catalog());
        for (const bool ranged : {false, true}) {
            AbilityLoadout::Character hand;
            hand.primary_weapon = ranged ? 0 : cs->equipped_primary;
            hand.ranged_weapon = ranged ? cs->equipped_ranged : 0;
            hand.ranged_drawn = ranged;
            if (const auto* weapon = loadout.drawn_weapon(hand)) out.carried_lines.push_back(weapon->skill_line_name);
        }
    }
    for (const auto& purchase : state->skills) out.ranks.push_back({purchase.tree, purchase.rank});
    return out;
}

// What the client will count as this pool's points: the leveling clock's own level (adventuring keeps its
// level on the character, every weapon has its own experience) and the point type that clock hands out per level.
std::optional<int> GameServer::SkillRelay::points_granted(const std::string& client_key, const aoc::net::SkillEntry& entry) {
    const auto state = server.character_states_.snapshot(client_key);
    const auto& levelings = server.leveling_catalog();
    const auto* type = levelings.find(entry.leveling);
    if (!state || !type) return std::nullopt;
    const uint32_t level = type->name == "Adventuring" ? state->identity.level : server.level_on(*state, entry.leveling);
    return levelings.points_at(entry.leveling, level, entry.point_type);
}

void GameServer::SkillRelay::apply(const std::string& client_key, const aoc::net::SkillChange& change) {
    auto* cs = server.clients_.find(client_key);
    const auto state = server.character_states_.snapshot(client_key);
    if (!cs || !state) return;
    std::vector<aoc::protocol::emit::SkillReplicationCodec::RecordKey> trees;
    const auto one = [&](const aoc::abilities::SkillGrant& grant, bool buy) {
        server.character_states_.purchase_skill(state->identity.id, purchase_of(grant), buy);
        spdlog::info("[Skills] {} {} rank {:#x} of {} (by !skill)", state->identity.name,
                     buy ? "bought" : "refunded", grant.rank, grant.skill_name);
            aoc::net::CombatLog::instance().emit(
                aoc::net::points_event(client_key, state->identity.name, grant.skill_name, buy));
        if (std::none_of(trees.begin(), trees.end(), [&](const auto& known) { return known.guid == grant.tree; }))
            trees.push_back({grant.tree, grant.tree_type});
    };
    for (const auto& grant : change.refund) one(grant, false);
    for (const auto& grant : change.buy) one(grant, true);
    const auto updated = server.character_states_.snapshot(client_key);
    if (!updated) return;
    server.stored_.save_build(updated->identity.id);
    for (const auto& tree : trees) server.send_skill_purchases(*cs, cs->addr, client_key, tree);
    server.resend_known_abilities(*cs, cs->addr, client_key, "a !skill change");
    std::vector<uint64_t> ranks;
    for (const auto& purchase : updated->skills) ranks.push_back(purchase.rank);
    spdlog::info("{}", aoc::net::owns_line(server.skill_tree_catalog(), updated->identity.name, ranks));
}

void GameServer::SkillRelay::resync(const std::string& client_key, uint64_t tree, uint64_t tree_type) {
    auto* cs = server.clients_.find(client_key);
    if (!cs) return;
    server.send_skill_purchases(*cs, cs->addr, client_key, {tree, tree_type});
    spdlog::info("[Skills] {} already owns a rank of tree {:#x}: resynced", client_key, tree);
    server.resend_known_abilities(*cs, cs->addr, client_key, "a !skill no-op (already owned)");
}

void GameServer::TestPlayerRelay::login(const aoc::net::TestPlayerIdentity& identity, const aoc::net::TestPlayerSpot& where) {
    // No character row to save an inventory against. First, so a refusal (the
    // same name's earlier transfer still pending) leaves nothing to undo and
    // the held proof of that transfer untouched.
    server.inventory_repository().hold(identity.id);
    // "bot:<name>", never an ip:port, so it can never collide with a real connection's key.
    const auto client_key = aoc::net::test_player_key(identity.name);
    // `open` default-constructs a fresh record for a key this new
    // (the only case reached: `TestPlayer` refuses a second login
    // of one name before this runs, and `logout` always erases the old one).
    auto& cs = server.clients_.open(client_key);
    cs.bot = true;
    // Family stays 0 (`has_socket` false: nothing is ever sent); the port is the bot's
    // outbox tag, the one thing `send_to_client_impl` can tell this bot's datagrams by.
    cs.addr.sin_port = htons(server.bot_outbox_.open(identity.name));
    cs.phase = ClientState::CONNECTED;
    cs.chat_welcome_sent = true;
    cs.char_id = identity.id;
    cs.last_activity = std::chrono::steady_clock::now();
    cs.position_current = aoc::net::CharacterPosition{where.x, where.y, where.z};
    cs.facing_deg = where.yaw.value_or(0.0);
    // Left false on purpose. A bot never finishes the handshake, so foliage
    // and gatherables stay off, and TickBatchScope
    // (net/connection/outgoing_packet.h) only opens a batch for a connection
    // past this. Population views are the exception: a seated bot is scanned
    // the same way a player is (bot_world_view.h), and its story recount runs.
    cs.world_bootstrap_complete = false;

    const auto world_identity = aoc::net::world_identity_of(identity);
    try {
        server.seat_character(client_key, identity.id, &world_identity);
    } catch (...) {
        // Undone, or a CONNECTED bot record no `!bot logout` can
        // reach any more would stay in `clients_` until a restart
        // (the reaper never takes a bot).
        server.forget_connection_locked(client_key, /*erase=*/true);
        server.bot_outbox_.close(identity.name);
        server.inventory_repository().release(identity.id);
        throw;
    }
    spdlog::info("[Bot] {} enters the world as a player bot: {} level {} at ({:.0f}, {:.0f}, {:.0f})",
                identity.name, identity.class_name, identity.level, where.x, where.y, where.z);
}

std::optional<aoc::net::TestPlayerIdentity> GameServer::TestPlayerRelay::login_stored(
    const std::string& name, const aoc::net::TestPlayerSpot& where, std::string& refusal) {
    // The same name lookup `!setmayor` uses (NodeMayorRelay::character_named): the characters table, one row or a refusal.
    const auto rows = server.character_repository_.named(name);
    if (rows.empty()) { refusal = "No stored character named " + name; return std::nullopt; }
    if (rows.size() > 1) { refusal = "More than one stored character is named " + name; return std::nullopt; }
    const std::string id = rows.front().id;
    for (const auto& [key, other] : server.clients_)
        if (other.char_id == id) { refusal = rows.front().name + " is already online (" + key + ")"; return std::nullopt; }

    // `named` can find a same-name character of another world that `find` does not: check before the attach, so nothing needs undoing.
    if (!server.character_repository_.find(id)) { refusal = "Stored character " + name + " could not be seated"; return std::nullopt; }
    const auto client_key = aoc::net::test_player_key(rows.front().name);
    auto& cs = server.clients_.open(client_key);
    cs.bot = true;
    cs.addr.sin_port = htons(server.bot_outbox_.open(rows.front().name));   // as in `login`: the bot's outbox tag
    cs.phase = ClientState::CONNECTED;
    cs.chat_welcome_sent = true;
    cs.char_id = id;
    cs.last_activity = std::chrono::steady_clock::now();
    cs.position_current = aoc::net::CharacterPosition{where.x, where.y, where.z};
    cs.facing_deg = where.yaw.value_or(0.0);
    cs.world_bootstrap_complete = false;   // as in `login`: foliage and gatherables stay off; population views still open
    try {
        // No transient identity: the restore and the Postgres attach a real login does; no `hold`, the inventory has its row.
        server.seat_character(client_key, id, nullptr);
    } catch (...) {
        server.forget_connection_locked(client_key, /*erase=*/true);
        server.bot_outbox_.close(rows.front().name);
        throw;
    }
    const auto seated = server.character_states_.snapshot(client_key);
    if (!seated) {
        server.forget_connection_locked(client_key, /*erase=*/true);
        server.bot_outbox_.close(rows.front().name);
        refusal = "Stored character " + name + " could not be seated";
        return std::nullopt;
    }
    stored_bots.insert(client_key);
    aoc::net::TestPlayerIdentity identity;
    identity.id = id;
    identity.name = seated->identity.name;
    identity.class_name = seated->identity.class_name;
    identity.level = seated->identity.level;
    identity.game_master = seated->identity.game_master;
    spdlog::info("[Bot] {} enters the world as a stored player bot at ({:.0f}, {:.0f}, {:.0f})", identity.name, where.x, where.y, where.z);
    return identity;
}

std::vector<std::string> GameServer::TestPlayerRelay::run_line(const std::string& client_key, const std::string& line) {
    auto* cs = server.clients_.find(client_key);
    if (!cs) return {};
    std::vector<std::string> out;
    for (const auto& reply : server.run_gm_line(*cs, client_key, line, true)) out.push_back(reply.text);
    return out;
}

void GameServer::TestPlayerRelay::logout(const std::string& client_key) {
    const auto* cs = server.clients_.find(client_key);
    const std::string char_id = cs ? cs->char_id : std::string();
    std::string bot_name = client_key;
    if (const auto state = server.character_states_.snapshot(client_key)) bot_name = state->identity.name;
    server.bot_outbox_.close(bot_name);
    server.bot_invariants_.forget(bot_name);
    if (server.bots_.in_party(bot_name)) server.bots_.party(server.bots_.party_owner(), {"remove", bot_name});
    // The same door a real disconnect leaves by (`no change`,
    // per-plan): the world-state session, the effect binding, the
    // aggro table and the rest `forget_connection` drops, plus the
    // GM spawn queue and zone-actor queue entries this key could
    // have picked up. `live_world_->on_client_disconnected` is not
    // called here (only `reap_idle_connections` calls it, for a real
    // departure); harmless, since a bot never called
    // `on_client_connected` either -- `live_world_` never heard of
    // this key either way.
    server.forget_connection_locked(client_key, /*erase=*/true);
    const bool stored_bot = stored_bots.erase(client_key) > 0;
    if (!char_id.empty()) {
        // So the next login under the same name (same
        // `bot_character_guid`) starts clean rather than inheriting
        // what a previous bot granted itself.
        if (!stored_bot) {
            server.granted_abilities_.erase(char_id);
            server.stored_.bar(char_id).clear();
            server.inventory_repository().release(char_id);
        }
        // And the buffs the departure just parked (`park_relog_effects`): a bot that is not stored has no next session.
        if (!stored_bot) server.parked_effects_.forget(char_id);
    }
}

void GameServer::TestPlayerRelay::upkeep(const std::string& client_key) {
    auto* cs = server.clients_.find(client_key);
    if (!cs) return;
    // A bot has no client to acknowledge. Everything sent so far is acknowledged, so a closed
    // population channel can open again, and nothing stands in the resend record. Opens themselves
    // are not held for a bot (`room` in monster_population.cpp); this is what lets a closed one come back.
    cs->out_ack_seq = (cs->out_seq - 1) & ClientState::SEQ_MASK;
    cs->reliable_resend.clear();
    server.connection_upkeep_locked(*cs, client_key, cs->addr);
}

std::optional<aoc::net::TestPlayerSpot> GameServer::TestPlayerRelay::arena() {
    const auto at = server.stage_.arena_point();
    if (!at) return std::nullopt;
    return aoc::net::TestPlayerSpot{at->x, at->y, at->z, at->yaw};
}

std::optional<aoc::net::TestPlayerSpot> GameServer::TestPlayerRelay::position_of(const std::string& issuer_key) {
    auto* cs = server.clients_.find(issuer_key);
    if (!cs || !cs->position_current) return std::nullopt;
    const auto& p = *cs->position_current;
    return aoc::net::TestPlayerSpot{p[0], p[1], p[2], cs->facing_deg};
}

void GameServer::TestPlayerRelay::reply(const std::string& to_key, const std::string& text) {
    // `cast_relay_.reply` tries the running line's own batch first
    // (`ReplyRoute`) before falling back to a connection's chat: a
    // typed `!bot login` and a server request alike have one open
    // while their line runs (`run_gm_line`, `GameServer::
    // run_server_line`), keyed on the same `to_key` this was called
    // with -- "" for a server request, same as `run_server_line`'s
    // own route -- so this needs no case of its own for either.
    server.cast_relay_.reply(to_key, text);
}

void GameServer::TestPlayerRelay::log(const std::string& line) { spdlog::info("{}", line); }

#if AOC_DEV_TOOLS
std::optional<aoc::net::BotSense> GameServer::BotSinkRelay::sense(const std::string& client_key, const std::string& target) {
    const auto me = server.world_relay_.character(client_key);
    const auto state = server.world_relay_.state(client_key);
    if (!me || !state) return std::nullopt;
    aoc::net::BotSense out;
    out.x = me->x;
    out.y = me->y;
    out.z = me->z;
    out.dead = state->dead;
    out.casting = state->casting.has_value();
    if (state->hp.maximum > 0) out.self_hp_pct = state->hp.current / state->hp.maximum * 100.0;
    for (const auto& cooldown : state->cooldowns)
        if (cooldown.charges <= 0 && cooldown.remaining_s > 0) out.not_ready.push_back(cooldown.ability);
    // Only what this connection has been shown (`WorldRelay::creatures`), as `!cast nearest` chooses from.
    const bool nearest = aoc::stats::ci_equals(target, "nearest");
    for (const auto& creature : server.world_relay_.creatures(client_key)) {
        if (nearest ? (creature.state != "alive" || creature.side == "friend") : !aoc::stats::ci_equals(creature.name, target))
            continue;
        const double distance = std::hypot(creature.x - me->x, creature.y - me->y);
        if (out.target && distance >= out.target->distance_cm) continue;
        aoc::net::BotSense::Target seen;
        seen.name = creature.name;
        seen.alive = creature.state == "alive";
        seen.untouchable = creature.state == "untouchable";
        seen.x = creature.x;
        seen.y = creature.y;
        seen.z = creature.z;
        seen.distance_cm = distance;
        if (creature.hp_max > 0) seen.hp_pct = static_cast<double>(creature.hp) / creature.hp_max * 100.0;
        out.target = seen;
    }
    return out;
}

bool GameServer::BotSinkRelay::step_toward(const std::string& client_key, double x, double y, double max_cm) {
    auto* cs = server.clients_.find(client_key);
    if (!cs || !cs->bot || !cs->position_current || max_cm <= 0) return false;
    auto at = *cs->position_current;
    const double dx = x - at[0], dy = y - at[1];
    const double distance = std::hypot(dx, dy);
    if (distance < 1.0) return false;
    const double step = std::min(distance, max_cm);
    const auto ground_before = server.terrain().ground(at[0], at[1]);
    at[0] += dx / distance * step;
    at[1] += dy / distance * step;
    // It keeps the height it stood above the ground; where the terrain is not known, its height stays.
    if (const auto ground_after = server.terrain().ground(at[0], at[1]); ground_before && ground_after)
        at[2] += *ground_after - *ground_before;
    cs->position_current = at;
    cs->facing_deg = aoc::world::heading_deg(dx, dy);
    return true;
}

void GameServer::BotSinkRelay::check_invariants() {
    for (auto& [key, cs] : server.clients_) {
        if (cs.phase < ClientState::CONNECTED) continue;
        const auto state = server.world_relay_.state(key);
        if (!state) continue;
        for (const auto& line : server.bot_invariants_.check(state->name.empty() ? key : state->name, *state))
            spdlog::warn("{}", line);
    }
}

std::string GameServer::BotSinkRelay::invariants_summary() { return server.bot_invariants_.summary(); }

bool GameServer::BotSinkRelay::watch(const std::string& client_key, bool on) {
    auto* cs = server.clients_.find(client_key);
    if (!cs || !cs->bot) return false;
    cs->bot_watches = on;
    return true;
}

bool GameServer::BotSinkRelay::stream(const std::string& client_key) {
    auto* cs = server.clients_.find(client_key);
    if (!cs || !cs->bot) return false;
    // A load test's bot is a client that keeps up: shown the characters round it, its upkeep acknowledging every send
    // (TestPlayerRelay::upkeep), and streamed the world. Plants, nodes and foliage still ask `world_bootstrap_complete`
    // before they open (docs/load-test.md). Population creatures open for any seated bot (bot_world_view.h), so a bot
    // pass can fight them without `!bot stream`. Streamed sends are built in full and dropped at the socket; none is
    // kept for `!bot seen` (a zero port is no outbox's tag), so a thousand of them do not fill the outbox's memory.
    cs->bot_watches = true;
    cs->world_bootstrap_complete = true;
    if (cs->addr.sin_port != 0) {
        if (const auto state = server.character_states_.name_of(client_key)) server.bot_outbox_.close(*state);
        cs->addr.sin_port = 0;
    }
    return true;
}

std::vector<std::string> GameServer::BotSinkRelay::seen(const std::string& name, size_t last) {
    std::vector<std::string> lines;
    for (const auto& one : server.bot_outbox_.seen(name, last)) lines.push_back(aoc::net::BotOutbox::line(name, one));
    lines.push_back("[BotSeen] " + name + " in all: " + std::to_string(server.bot_outbox_.total(name)) + " with bunches, " +
                    std::to_string(server.bot_outbox_.quiet_count(name)) + " without (keepalives, acknowledgements; not kept)");
    return lines;
}

nlohmann::json GameServer::BotSinkRelay::order(const nlohmann::json& asked) {
    if (!server.bot_orders_) return {{"accepted", false}, {"reason", "Bot orders run on a dev instance (AOC_DEV_TOOLS=1)"}};
    return server.bot_orders_->answer_one(asked, aoc::net::BotOrders::Clock::now());
}

nlohmann::json GameServer::BotSinkRelay::status(const std::string& name) {
    if (!server.bot_orders_) return nlohmann::json::object();
    const auto all = server.bot_orders_->status_json("");
    for (const auto& row : all.at("bots"))
        if (aoc::stats::ci_equals(row.value("name", std::string()), name)) return row;
    return nlohmann::json::object();
}

std::optional<std::string> GameServer::BotOrdersRelay::key_named(const std::string& name) {
    for (const auto& [client_key, cs] : server.clients_) {
        const auto seated = server.character_states_.name_of(client_key);
        if (seated && aoc::stats::ci_equals(*seated, name)) return client_key;
    }
    return std::nullopt;
}

std::vector<aoc::net::IBotOrdersSink::Bot> GameServer::BotOrdersRelay::bots() {
    std::vector<Bot> out;
    for (const auto& bot : server.test_player_.logged_in()) out.push_back({bot.name, bot.class_name, bot.level});
    return out;
}

std::optional<aoc::net::BotPlace> GameServer::BotOrdersRelay::place(const std::string& character_name) {
    const auto key = key_named(character_name);
    if (!key) return std::nullopt;
    const auto* cs = server.clients_.find(*key);
    if (!cs || cs->phase < ClientState::CONNECTED || !cs->position_current) return std::nullopt;
    const auto& p = *cs->position_current;
    return aoc::net::BotPlace{p[0], p[1], p[2], cs->facing_deg};
}

std::optional<aoc::net::IBotOrdersSink::Look> GameServer::BotOrdersRelay::look(const std::string& bot) {
    const auto key = aoc::net::test_player_key(bot);
    const auto* cs = server.clients_.find(key);
    if (!cs || !cs->position_current) return std::nullopt;
    Look out;
    const auto& p = *cs->position_current;
    out.at = {p[0], p[1], p[2], cs->facing_deg};
    if (const auto state = server.world_relay_.state(key)) {
        out.hp = state->hp.current;
        out.hp_max = state->hp.maximum;
        out.mana = state->mana.current;
        out.mana_max = state->mana.maximum;
        out.dead = state->dead;
        if (state->casting) out.casting = state->casting->ability;
    }
    // The gates a creature's crowd control is asked through (world/crowd_control.h), on the bot's own effects.
    if (const auto view = server.effect_world_.view(server.character_actor(key))) {
        const auto now = std::chrono::steady_clock::now();
        out.cannot_act = aoc::world::locks_abilities(view->effects, now, server.effect_records(),
                                                     server.crowd_control_records());
        out.cannot_move = aoc::world::locks_movement(view->effects, now, server.effect_records(),
                                                     server.crowd_control_records());
    }
    return out;
}

std::string GameServer::BotOrdersRelay::join_party(const std::string& bot, const std::string& leader) {
    const auto leader_key = key_named(leader);
    if (!leader_key) return "no character called " + leader + " is in the world";
    if (server.bots_.in_party(bot)) return bot + " is already in the party";
    // One party per server (net/test_bots.h): `leader`'s when it has none, else only one its leader or a member asks.
    const auto& owner = server.bots_.party_owner();
    if (!server.bots_.party_members().empty() && owner != *leader_key && !server.bots_.in_party(leader)) {
        const auto led_by = server.character_states_.name_of(owner);
        return leader + " is not in the server's party (it is " + (led_by ? *led_by : owner) + "'s; one party per server)";
    }
    server.bots_.party(*leader_key, {"add", bot});
    return server.bots_.in_party(bot) ? std::string() : "the party did not take " + bot;
}

std::string GameServer::BotOrdersRelay::leave_party(const std::string& bot) {
    if (!server.bots_.in_party(bot)) return bot + " is not in the party";
    server.bots_.party(server.bots_.party_owner(), {"remove", bot});
    return server.bots_.in_party(bot) ? bot + " is still in the party" : std::string();
}

std::optional<size_t> GameServer::BotOrdersRelay::say(const std::string& bot, const std::string& text) {
    const auto key = aoc::net::test_player_key(bot);
    auto* cs = server.clients_.find(key);
    if (!cs || !cs->bot) return std::nullopt;
    const auto name = server.character_states_.name_of(key);
    if (!name) return std::nullopt;
    // A line as the bot's client would send it, through the door a player's own line takes. Bots are GM characters,
    // so no budget is asked.
    aoc::protocol::emit::ChatMessage message;
    message.subject_name = *name;
    message.quote = text;
    message.category = static_cast<uint8_t>(aoc::protocol::emit::ChatCategory::Say);
    const auto sent = server.deliver_player_chat(*cs, key, message, false);
    if (!sent.accepted) return std::nullopt;
    return sent.reached;
}

aoc::net::IBotOrdersSink::Party GameServer::BotOrdersRelay::party() {
    Party out;
    out.members = server.bots_.party_members();
    if (out.members.empty()) return out;
    if (const auto name = server.character_states_.name_of(server.bots_.party_owner())) out.leader = *name;
    return out;
}

std::optional<std::string> GameServer::BotOrdersRelay::only_player() {
    std::optional<std::string> found;
    for (const auto& [key, cs] : server.clients_) {
        if (cs.bot || cs.phase < ClientState::CONNECTED || !cs.position_current) continue;
        const auto name = server.character_states_.name_of(key);
        if (!name) continue;
        if (found) return std::nullopt;
        found = *name;
    }
    return found;
}

void GameServer::BotOrdersRelay::put(const std::string& bot, double x, double y, double z, double yaw, bool exact) {
    auto* cs = server.clients_.find(aoc::net::test_player_key(bot));
    if (!cs || !cs->bot || !cs->position_current) return;
    auto at = *cs->position_current;
    if (exact) {
        at = {x, y, z};
        cs->position_logged = at;
        cs->position_logged_at = std::chrono::steady_clock::now();
    } else {
        at[2] = aoc::net::bot_step_z(at[2], server.terrain().ground(at[0], at[1]), server.terrain().ground(x, y), z, 1.0);
        at[0] = x;
        at[1] = y;
    }
    cs->position_current = at;
    cs->facing_deg = yaw;
}

bool GameServer::BotOrdersRelay::start_fight(const std::string& bot, const std::string& target, double reach_m) {
    char reach[32];
    std::snprintf(reach, sizeof(reach), "%.1f", reach_m);
    server.test_player_.command("", {"fight", bot, target, "reach", reach});
    return server.test_player_.fighting(bot);
}

std::optional<aoc::net::BotMindSense> GameServer::BotOrdersRelay::mind_sense(const std::string& bot, double radius_cm) {
    const auto key = aoc::net::test_player_key(bot);
    const auto* cs = server.clients_.find(key);
    if (!cs || !cs->position_current) return std::nullopt;
    const auto state = server.world_relay_.state(key);
    if (!state) return std::nullopt;
    const auto percent = [](double current, double maximum) { return maximum > 0 ? current / maximum * 100.0 : 100.0; };
    aoc::net::BotMindSense out;
    out.name = bot;
    const auto& at = *cs->position_current;
    out.me = {at[0], at[1], at[2], cs->facing_deg};
    out.dead = state->dead;
    out.casting = state->casting.has_value();
    out.hp_pct = percent(state->hp.current, state->hp.maximum);
    out.mana_pct = percent(state->mana.current, state->mana.maximum);
    for (const auto& cooldown : state->cooldowns)
        if (cooldown.charges <= 0 && cooldown.remaining_s > 0) out.not_ready.push_back(cooldown.ability);
    for (const auto& effect : state->effects) out.effects.push_back(effect.name);
    out.pet = cs->active_pet.has_value();
    const auto within = [&](double x, double y) { return std::hypot(x - at[0], y - at[1]) <= radius_cm; };
    // The other characters, players and bots alike: whom it heals and stands by.
    std::set<uint64_t> pets;
    for (const auto& [other_key, other] : server.clients_) {
        if (other.active_pet) pets.insert(other.active_pet->actor.ObjectId);
        if (other_key == key || other.phase < ClientState::CONNECTED || !other.position_current) continue;
        const auto& there = *other.position_current;
        if (!within(there[0], there[1])) continue;
        const auto seen = server.world_relay_.state(other_key);
        if (!seen || seen->name.empty()) continue;
        aoc::net::BotMindSense::Ally ally;
        ally.name = seen->name;
        ally.at = {there[0], there[1], there[2], other.facing_deg};
        ally.hp_pct = percent(seen->hp.current, seen->hp.maximum);
        ally.dead = seen->dead;
        ally.bot = other.bot;
        for (const auto& effect : seen->effects) ally.effects.push_back(effect.name);
        out.allies.push_back(std::move(ally));
    }
    // The creatures it may be aimed at: what this connection is shown, as `!cast` chooses from; never a pet or a
    // friendly body bot. `on` is whom each one swings at now (its hate map's choice). Off the creatures' grid within
    // the radius, not every creature in the world: a mind asks this of every bot twenty times a second, and a swarm's
    // hundred bots over the world's 78 000 creatures spent 100 ms a pass on it (load test, 2026-11-04).
    for (const auto& [actor, npc] : server.npc_combat().nearby(at[0], at[1], radius_cm, 0.0)) {
        if (npc.untouchable || pets.count(actor) || !within(npc.x, npc.y) || !server.npc_observed(*cs, actor)) continue;
        if (const auto* body = server.bots_.by_body(npc.id); body && body->side == aoc::net::BotSide::Friend) continue;
        aoc::net::BotMindSense::Enemy enemy;
        enemy.name = npc.id;
        enemy.at = {npc.x, npc.y, npc.z, 0};
        enemy.alive = npc.alive();
        enemy.hp_pct = percent(npc.health, npc.max_health);
        if (const auto* fight = server.npc_aggro_.find(actor); fight && !fight->target.empty())
            if (const auto who = server.character_states_.snapshot(fight->target)) enemy.on = who->identity.name;
        out.enemies.push_back(std::move(enemy));
    }
    return out;
}

bool GameServer::BotOrdersRelay::press(const std::string& bot, const std::string& ability, const std::string& target) {
    const auto key = aoc::net::test_player_key(bot);
    auto* cs = server.clients_.find(key);
    if (!cs || !cs->bot) return false;
    std::string aim = target;
    const bool word = aoc::stats::ci_equals(target, "self") || aoc::stats::ci_equals(target, "selected") ||
                      aoc::stats::ci_equals(target, "nearest");
    const bool creature = server.npc_combat().find_id(target) != nullptr ||
                          std::any_of(server.npc_combat().all().begin(), server.npc_combat().all().end(),
                                      [&](const auto& entry) { return aoc::stats::ci_equals(entry.second.id, target); });
    if (!word && !creature) {
        // Another character: selected first, as a player clicks one before a heal (a help lands on the caster's
        // selected player). The bot is shown the characters around it from now on, so it holds their actors.
        if (!cs->bot_watches) {
            cs->bot_watches = true;
            spdlog::info("[BotMind] {} is shown the characters around it, to aim at {}", bot, target);
        }
        const auto actor = server.remote_players_.viewed_actor(*cs, target);
        if (!actor) return false;
        cs->active_target = {};
        cs->active_target.ObjectId = *actor;
        aim = "selected";
    }
    server.test_player_relay_.run_line(key, "!cast " + ability + " " + aim);
    return true;
}

std::optional<std::string> GameServer::BotOrdersRelay::selected_creature(const std::string& character_name) {
    const auto key = key_named(character_name);
    if (!key) return std::nullopt;
    const auto* cs = server.clients_.find(*key);
    if (!cs || !cs->active_target.is_valid()) return std::nullopt;
    const auto* npc = server.npc_combat().find(cs->active_target.ObjectId);
    if (!npc) return std::nullopt;
    return npc->id;
}
#endif

bool GameServer::cached_dev_permission(ClientState& cs, std::string_view capability) {
    const auto now = std::chrono::steady_clock::now();
    if (!cs.dev_permission_cache.allowed || now >= cs.dev_permission_cache.due) {
        cs.dev_permission_cache.allowed = gm_permissions_.allows(cs.account, capability);
        cs.dev_permission_cache.due = now + aoc::gm_tools::kModeRecheckInterval;
    }
    return *cs.dev_permission_cache.allowed;
}

void GameServer::invalidate_dev_permission_caches() {
    for (auto& [key, cs] : clients_) {
        (void)key;
        cs.dev_permission_cache.clear();
    }
}

bool GameServer::dev_observer_disguised_for(const std::string& client_key,
                                            const aoc::world::Character& character) {
    if (!character.identity().game_master) return false;
    auto* cs = clients_.find(client_key);
    if (!cs) return false;
    const bool is_dev = development_account_gm(*cs) || cached_dev_permission(*cs, "commands.dev");
    return aoc::players::DevObserverDisguise::active(is_dev, character.dev_tag_shown(),
                                                     remote_players_.dev_observer_disguise);
}

void GameServer::RemotePlayerRelay::begin_subject_refresh() {
    gm_flags_by_key_.clear();
    titles_by_key_.clear();
    std::vector<std::pair<std::string, bool>> gm_candidates;
    server.character_states_.for_each_seated_connection(
        [&](const std::string& connection_key, const aoc::world::Character& character) {
            const uint8_t bits =
                (character.gm_hidden() ? 1u : 0u) | (character.gm_tag_shown() ? 2u : 0u) |
                (character.dev_tag_shown() ? 4u : 0u);
            if (bits != 0) gm_flags_by_key_.emplace(connection_key, bits);
            if (character.identity().game_master)
                gm_candidates.emplace_back(connection_key, character.dev_tag_shown());
            if (!character.supporter_title().empty())
                titles_by_key_.emplace(connection_key, character.supporter_title());
        });
    // Evaluate cached dev-observer disguise outside WorldState::mu_ so a 5 s Postgres
    // refresh never holds the character-state lock across a database round trip.
    for (const auto& [connection_key, dev_tag_shown] : gm_candidates) {
        auto* cs = server.clients_.find(connection_key);
        if (!cs) continue;
        const bool is_dev = server.development_account_gm(*cs) || server.cached_dev_permission(*cs, "commands.dev");
        if (aoc::players::DevObserverDisguise::active(is_dev, dev_tag_shown,
                                                      server.remote_players_.dev_observer_disguise))
            gm_flags_by_key_[connection_key] |= 8u;
    }
    subject_refresh_active_ = true;
}

bool GameServer::RemotePlayerRelay::observer_disguised(const std::string& client_key) {
    if (subject_refresh_active_) {
        if (gm_flags_by_key_.empty()) return false;
        const auto it = gm_flags_by_key_.find(client_key);
        return it != gm_flags_by_key_.end() && (it->second & 8u) != 0;
    }
    const auto gm_state = server.character_states_.read(client_key, [](const aoc::world::Character& c) {
        return std::pair<bool, bool>{c.identity().game_master, c.dev_tag_shown()};
    });
    if (!gm_state || !gm_state->first) return false;
    auto* cs = server.clients_.find(client_key);
    if (!cs) return false;
    const bool is_dev = server.development_account_gm(*cs) || server.cached_dev_permission(*cs, "commands.dev");
    return aoc::players::DevObserverDisguise::active(is_dev, gm_state->second,
                                                     server.remote_players_.dev_observer_disguise);
}

uint64_t GameServer::RemotePlayerRelay::disguise_effect_record(uint64_t record_id) {
    return server.design_catalogs().set_bonuses.common_effect_for(record_id);
}

std::optional<aoc::net::PartyFrameMember> GameServer::PartyFrameRelay::player_row(const std::string& client_key,
                                                                                  bool for_observer) {
    const auto project_observer = [&](std::optional<aoc::net::PartyFrameMember> out,
                                      const std::optional<std::pair<double, double>>& caps) {
        if (!for_observer || !out || !caps) return out;
        const auto hp = aoc::players::DevObserverDisguise::disguise_vital(out->health, out->max_health, caps->first, true);
        const auto mp = aoc::players::DevObserverDisguise::disguise_vital(out->mana, out->max_mana, caps->second, false);
        out->health = static_cast<double>(hp.current);
        out->max_health = static_cast<double>(hp.maximum);
        out->mana = static_cast<double>(mp.current);
        out->max_mana = static_cast<double>(mp.maximum);
        return out;
    };
    if (indexed) {
        if (const auto cached = rows_by_key.find(client_key); cached != rows_by_key.end()) {
            const auto cap_it = disguised_caps_by_key.find(client_key);
            return project_observer(cached->second, cap_it != disguised_caps_by_key.end()
                                                        ? std::optional<std::pair<double, double>>(cap_it->second)
                                                        : std::nullopt);
        }
    }
    auto* cs = server.clients_.find(client_key);
    if (!cs) {
        if (indexed) rows_by_key.emplace(client_key, std::nullopt);
        return std::nullopt;
    }
    // Read in place, not a whole snapshot: asked for every member of every party, every combat tick.
    aoc::net::PartyFrameMember row;
    bool is_gm = false;
    bool dev_tag_shown = false;
    std::pair<double, double> common_caps{0.0, 0.0};
    const bool seated = server.character_states_.read(client_key, [&](const aoc::world::Character& c) {
        const auto& identity = c.identity();
        row.name = identity.name;
        if (const auto guid = aoc::protocol::emit::CharacterGuidCodec::parse(identity.id)) row.guid = *guid;
        row.cls = identity.class_name;
        row.level = static_cast<int32_t>(identity.level);
        const auto health = c.health(), mana = c.mana();
        row.health = health.current;
        row.max_health = health.maximum;
        row.mana = mana.current;
        row.max_mana = mana.maximum;
        row.alive = health.current > 0;
        is_gm = identity.game_master;
        if (is_gm) {
            dev_tag_shown = c.dev_tag_shown();
            common_caps = {static_cast<double>(c.common_health_max()), static_cast<double>(c.common_mana_max())};
        }
        return true;
    }).has_value();
    if (!seated) {
        if (indexed) rows_by_key.emplace(client_key, std::nullopt);
        return std::nullopt;
    }
    std::optional<std::pair<double, double>> disguised_caps;
    if (is_gm) {
        const bool is_dev = server.development_account_gm(*cs) || server.cached_dev_permission(*cs, "commands.dev");
        if (aoc::players::DevObserverDisguise::active(is_dev, dev_tag_shown,
                                                      server.remote_players_.dev_observer_disguise))
            disguised_caps = common_caps;
    }
    if (cs->position_current) {
        row.x = (*cs->position_current)[0];
        row.y = (*cs->position_current)[1];
        row.z = (*cs->position_current)[2];
    }
    row.heading = cs->facing_deg;
    if (indexed) {
        rows_by_key.emplace(client_key, row);
        if (disguised_caps) disguised_caps_by_key.emplace(client_key, *disguised_caps);
    }
    return project_observer(std::move(row), disguised_caps);
}

void GameServer::PartyFrameRelay::begin_pass() {
    seated_by_key.clear();
    keys_by_character.clear();
    rows_by_key.clear();
    disguised_caps_by_key.clear();
    // Single WorldState lock for the entire combat pass: snapshots (id, name) for every seated connection once,
    // replacing O(2*N) per-connection WorldState locks across begin_pass() and the Players tick loop.
    server.character_states_.for_each_seated_connection(
        [&](const std::string& connection_key, const aoc::world::Character& character) {
            seated_by_key.emplace(connection_key, SeatedIdentity{character.identity().id, character.identity().name});
        });
    if (!server.party_service_.has_parties()) return;
    for (auto& [key, cs] : server.clients_) {
        // Like PartyRelay::key_of: a real, bootstrapped connection whose character is seated (a stale key of a re-login has none).
        if (!cs.char_id.empty() && aoc::net::can_hear_chat(cs, std::string{})
            && seated_by_key.find(key) != seated_by_key.end())
            keys_by_character[cs.char_id] = key;
    }
    indexed = true;
}

std::optional<aoc::net::PartyFrameGroup> GameServer::PartyFrameRelay::group(const std::string& client_key) {
    const auto* cs = server.clients_.find(client_key);
    if (!cs || cs->char_id.empty()) return std::nullopt;
    // The registry's view of the party; each other member's live row comes from its connection (none when offline).
    return server.party_service_.frame_group(cs->char_id, [&](const std::string& member_id) -> std::optional<aoc::net::PartyFrameMember> {
        std::string key;
        if (indexed) {
            if (const auto found = keys_by_character.find(member_id); found != keys_by_character.end()) key = found->second;
        } else {
            key = server.party_relay_.key_of(member_id);
        }
        return key.empty() ? std::nullopt : player_row(key, /*for_observer=*/key != client_key);
    });
}

std::vector<aoc::net::PartyFrameMember> GameServer::PartyFrameRelay::others(const std::string& client_key) {
    std::vector<aoc::net::PartyFrameMember> out;
    // The bot party (a real party's members come from `group()`).
    const auto me_name = server.character_states_.name_of(client_key);
    if (!me_name || !server.bots_.party_viewer(client_key, *me_name)) return out;
    for (const auto& bot : server.bots_.all()) {
        if (!server.bots_.in_party(bot.name)) continue;
        const auto body = server.bot_relay_.body_state(bot.body);
        if (!body) continue;
        aoc::net::PartyFrameMember row;
        row.name = bot.name;
        // The bot's own CharacterGuid, the one its player body carries.
        row.guid = aoc::net::bot_character_guid(bot.name);
        row.cls = bot.cls;
        row.level = bot.level;
        row.health = body->hp;
        row.max_health = body->hp_max;
        row.alive = body->alive;
        row.x = body->x;
        row.y = body->y;
        row.z = body->z;
        out.push_back(row);
    }
    for (const auto& [other_key, cs] : server.clients_) {
        if (other_key == client_key) continue;
        const auto other_name = server.character_states_.name_of(other_key);
        if (!other_name || *other_name == *me_name) continue;
        if (!server.bots_.party_viewer(other_key, *other_name)) continue;
        if (auto row = player_row(other_key)) out.push_back(*row);
    }
    return out;
}

bool GameServer::PartyFrameRelay::send(const std::string& client_key, const aoc::protocol::emit::GroupClientData& group) {
    auto* cs = server.clients_.find(client_key);
    if (!cs) return false;
    return server.send_controller_rpc(*cs, cs->addr, client_key,
                                      aoc::protocol::emit::GroupUpdateCodec::kClientUpdateGroup,
                                      aoc::protocol::emit::GroupUpdateCodec::parameters(group)).has_value();
}

bool GameServer::PartyFrameRelay::member_stats_replaces_periodic_group() const {
    static const bool on = aoc::config::dev_settings::choice("AOC_PARTY_MEMBER_STATS") == "on";
    return on;
}

std::optional<uint64_t> GameServer::PartyFrameRelay::topology_revision(const std::string& client_key) const {
    const auto* me = seated(client_key);
    if (!me) return std::nullopt;
    if (server.bots_.party_viewer(client_key, me->name)) return std::nullopt;
    const uint64_t party_rev = server.party_service_.topology_revision();
    const uint64_t seat_rev = server.character_states_.seat_revision();
    return party_rev ^ (seat_rev * 0x9e3779b97f4a7c15ULL);
}

// PlayerStatsReplication, a custom delta on the player's SocialComponent (docs/party-frame.md, "Where a member is").
bool GameServer::PartyFrameRelay::send_member_stats(const std::string& client_key, const aoc::protocol::emit::MemberStatsDelta& delta) {
    if (!member_stats_replaces_periodic_group()) return false;
    using aoc::protocol::emit::GroupUpdateCodec;
    auto* cs = server.clients_.find(client_key);
    if (!cs || !cs->world_bootstrap_complete || !cs->world_traffic_ready(client_key)) return false;
    const auto component = server.social_component(client_key);
    return component &&
           server.send_reliable_blocks(*cs, cs->addr, client_key, kControllerChannel,
                                       aoc::protocol::emit::MailCodec::component_block(
                                           {component, 0, 0}, GroupUpdateCodec::kPlayerStatsReplicationField,
                                           GroupUpdateCodec::member_stats_delta(delta)));
}

// The [Event] lines: debug, as they come one per strike, effect and heal; `!events` reads EventLog's own memory, not the log.
void GameServer::PartyFrameRelay::log(const std::string& line) { spdlog::debug("{}", line); }

bool GameServer::PartyRelay::send_controller_rpc(const std::string& key, uint32_t field, const aoc::protocol::emit::BunchWriter& parameters) {
    auto* cs = server.clients_.find(key);
    return cs && server.send_controller_rpc(*cs, cs->addr, key, field, parameters).has_value();
}

// The controller's own properties (MarkedTargets), reliably on its channel, as send_combat_settings (combat_settings.inl) sends its block.
bool GameServer::PartyRelay::send_controller_properties(const std::string& key, const aoc::protocol::emit::BunchWriter& block) {
    auto* cs = server.clients_.find(key);
    return cs && server.send_reliable_blocks(*cs, cs->addr, key, kControllerChannel, block);
}

bool GameServer::DestinyRelay::send_controller_rpc(const std::string& key, uint32_t field, const aoc::protocol::emit::BunchWriter& parameters) {
    auto* cs = server.clients_.find(key);
    return cs && server.send_controller_rpc(*cs, cs->addr, key, field, parameters).has_value();
}

std::string GameServer::DestinyRelay::character_id(const std::string& key) {
    const auto* cs = server.clients_.find(key);
    return cs && !cs->bot ? cs->char_id : std::string{};
}

bool GameServer::DestinyRelay::in_world(const std::string& key) {
    const auto* cs = server.clients_.find(key);
    return cs && !cs->bot && cs->world_bootstrap_complete;
}

bool GameServer::DestinyRelay::holds_quest(const std::string& key, const aoc::destinies::QuestGuid& instance) {
    const auto* cs = server.clients_.find(key);
    if (!cs) return false;
    const auto name = aoc::world::commission_guid_hex(instance);
    return cs->quests.ids.count(name) > 0 && cs->quests.variables_only.count(name) == 0;
}

// Fields 2 and 4 of the QuestConsumerComponent for the connection, the way the story quests' are sent (story_quests.inl send_story_items and
// send_story_removed): one FastArray delta against the connection's keys, the replication id of an instance from the same table. `quests_too` false:
// field 4 alone, the variables of quests the client does not hold (a blacklisted Destiny track's, frames 264 and 326 of the ration capture); such an id is
// kept in `variables_only` until the quest itself is sent.
bool GameServer::DestinyRelay::send_items(const std::string& key, const std::vector<aoc::destinies::DestinyQuestItem>& items,
                                          const std::vector<aoc::destinies::QuestGuid>& removed, bool quests_too) {
    namespace emit = aoc::protocol::emit;
    auto* cs = server.clients_.find(key);
    if (!cs) return false;
    emit::QuestFastArray<emit::QuestInstanceWire> quests;
    emit::QuestFastArray<emit::QuestVariablesWire> variables;
    quests.base_key = static_cast<int32_t>(cs->quests.cache_key);
    quests.array_key = cs->quests.cache_key + 1;
    variables.base_key = static_cast<int32_t>(cs->quests.variables_key);
    variables.array_key = cs->quests.variables_key + 1;
    std::vector<std::string> now_held;
    for (const auto& item : items) {
        const auto name = aoc::world::commission_guid_hex(item.instance);
        const bool known = cs->quests.ids.count(name) > 0;
        const auto id = server.quest_replication_id(*cs, item.instance);
        if (quests_too) {
            quests.changed.push_back({id, item.quest});
            now_held.push_back(name);
        } else if (!known) {
            cs->quests.variables_only.insert(name);
        }
        variables.changed.push_back({id, item.variables});
    }
    std::vector<std::string> gone;
    for (const auto& instance : removed) {
        const auto name = aoc::world::commission_guid_hex(instance);
        const auto it = cs->quests.ids.find(name);
        if (it == cs->quests.ids.end()) continue;   // the client never held it
        if (cs->quests.variables_only.count(name) == 0) quests.deleted.push_back(it->second);
        variables.deleted.push_back(it->second);
        gone.push_back(name);
    }
    if (variables.changed.empty() && variables.deleted.empty()) return true;
    const auto f2 = emit::QuestCodec::quest_cache(quests);
    const auto f4 = emit::QuestCodec::variables_array(variables);
    std::vector<std::pair<uint32_t, const emit::BunchWriter*>> fields;
    if (quests_too || !quests.deleted.empty()) fields.push_back({emit::QuestCodec::kQuestCacheField, &f2});
    fields.push_back({emit::QuestCodec::kVariablesField, &f4});
    size_t bits = 0;
    if (!server.send_quest_fields(*cs, key, fields, bits)) return false;
    if (fields.size() == 2) cs->quests.cache_key += 1;
    cs->quests.variables_key += 1;
    for (const auto& name : now_held) cs->quests.variables_only.erase(name);
    for (const auto& name : gone) {
        cs->quests.ids.erase(name);
        cs->quests.variables_only.erase(name);
    }
    return true;
}

bool GameServer::DestinyRelay::send_quest_items(const std::string& key, const std::vector<aoc::destinies::DestinyQuestItem>& items,
                                                const std::vector<aoc::destinies::QuestGuid>& removed) {
    return send_items(key, items, removed, true);
}

bool GameServer::DestinyRelay::send_quest_variables(const std::string& key, const std::vector<aoc::destinies::DestinyQuestItem>& items,
                                                    const std::vector<aoc::destinies::QuestGuid>& removed) {
    return send_items(key, items, removed, false);
}

double GameServer::DestinyRelay::now_seconds() { return server.synchronized_seconds(); }

aoc::destinies::IDestinyRepository* GameServer::DestinyRelay::repository() {
    if (!store && !store_failed) {
        try {
            store.emplace(server.config_.require_database());
        } catch (const std::exception& ex) {
            store_failed = true;
            spdlog::warn("[Destinies] no database ({}); the progress is kept in memory", ex.what());
        }
    }
    return store ? &*store : nullptr;
}

// A Destiny quest's reward table is rolled by the story quests' roll (story_roll: the client's rules, items/loot_tables.h; Glint paid coin-style) with the
// quest's level 1 (the quests' Level) and given by give_story_reward_whole: every item where it belongs, nothing at all when the bags have no room, the
// Adventuring XP through grant_artisan_xp (character_states_.add_experience, x its XPMultiplier). `payment.tracks` / `tasks` are the rows that mark it paid;
// they ride as the inventory save's companion, so the items and the marker commit together or not at all.
std::optional<std::string> GameServer::DestinyRelay::pay(const std::string& key, const aoc::destinies::DestinyPayment& payment) {
    auto* cs = server.clients_.find(key);
    const auto state = server.character_states_.snapshot(key);
    if (!cs || !state) return std::string("the character is not seated");
    if (!repository()) return std::string("no database to store the payment in");
    const auto& tables = server.reward_tables();
    for (const auto table : payment.tables)
        if (!tables.find(table)) return fmt::format("the reward table {:#x} is not in design/reward-tables.json", table);
    server.ensure_stat_design();
    const auto rolled = aoc::world::story_roll(tables, &server.design_catalogs().definitions, server.stat_design_.get(), payment.tables, 1,
                                               static_cast<int32_t>(state->identity.level), server.story_dice_, server.creature_loot().glint_tiers());
    for (const auto& note : rolled.notes) spdlog::info("[Destinies] {}: {}", payment.what, note);
    const std::function<void(aoc::storage::pg::Session&)> stored = [&](aoc::storage::pg::Session& session) {
        aoc::storage::pg::DestinyStore::save_in(session, state->identity.id, payment.tracks, payment.tasks);
    };
    std::string said;
    if (const auto refusal = server.give_story_reward_whole(*cs, key, *state, rolled.reward, said, aoc::drop_log::Kind::Destiny, "wait a moment", nullptr, &stored)) {
        if (payment.tell) server.send_trade_callout(*cs, key, *refusal);
        return *refusal;
    }
    if (server.drop_log_.running()) server.drop_log_.record(aoc::drop_log::Kind::Destiny, state->identity.id, payment.what, "", aoc::drop_log::items_of(rolled.reward.items));
    if (server.telemetry_.on(aoc::telemetry::Family::Progression)) server.telemetry_.progress(state->identity.id, aoc::telemetry::Milestone::Destiny, payment.what);
    spdlog::info("[Destinies] {} is paid for {}: {}", state->identity.name, payment.what, said);
    return std::nullopt;
}

std::optional<aoc::protocol::emit::RewardInstanceWire> GameServer::DestinyRelay::quest_reward(const std::vector<uint64_t>& tables, const aoc::destinies::QuestGuid& seed) {
    const auto& catalog = server.reward_tables();
    for (const auto table : tables)
        if (!catalog.find(table)) return std::nullopt;
    server.ensure_stat_design();
    const auto rolled = aoc::world::story_roll(catalog, &server.design_catalogs().definitions, server.stat_design_.get(), tables, 1, 1, server.story_dice_,
                                               server.creature_loot().glint_tiers());
    aoc::world::StoryTypes types;
    types.reward_table = server.destinies_.catalog().reward_table_type();
    return aoc::world::story_reward_wire(rolled.reward, types, seed, GameServer::fdatetime_now_ticks(),
                                         &server.design_catalogs().definitions);
}

aoc::destinies::ItemFacts GameServer::DestinyRelay::item_facts(uint64_t item, uint32_t quality) {
    aoc::destinies::ItemFacts out;
    try {
        for (auto tag : server.design_catalogs().definitions.at(item).item_type_tags) {
            std::transform(tag.begin(), tag.end(), tag.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            out.tags.push_back(std::move(tag));
        }
        out.rarity = aoc::items::kRarityNames[std::min<size_t>(5, server.item_rarity(item, quality))];
        out.durability = aoc::items::created_durability(server.design_catalogs().definitions, item, quality);
    } catch (const std::exception&) {
        // An item the catalog does not know has no tags: only the rules that ask for none can count it.
    }
    return out;
}

std::vector<std::string> GameServer::DestinyRelay::ability_tags(const aoc::abilities::AbilityDefinition& definition) {
    std::vector<std::string> out;
    for (auto tag : definition.tags) {
        std::transform(tag.begin(), tag.end(), tag.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        out.push_back(std::move(tag));
    }
    return out;
}

uint64_t GameServer::DestinyRelay::profession_of(uint64_t leveling_type) {
    // The four gathering professions design/destinies.json names (Fishing, Mining, Lumberjacking, Herbalism): the one whose leveling type this is.
    for (const uint64_t profession : {0x62e8fa395689ULL, 0x62e8fa39568aULL, 0x62e8fa3a568bULL, 0x62e8fa3a568cULL})
        if (server.gathering_catalog().leveling_type_of(profession) == leveling_type) return profession;
    return 0;
}

void GameServer::DestinyRelay::equipment_changed(const std::string& key, const aoc::items::InventorySnapshot& before,
                                                 const aoc::items::InventorySnapshot& after) {
    for (const auto& [slot, worn] : after.equipment) {
        const auto was = before.equipment.find(slot);
        if (was != before.equipment.end() && was->second.id == worn.id) continue;
        server.destinies_.on_items(key, "Equip", worn.variant.item_id, 1, worn.creation ? worn.creation->quality : 0);
    }
}

std::vector<aoc::destinies::DestinyEvent> GameServer::DestinyRelay::standing(const std::string& key) {
    namespace event = aoc::destinies::event;
    std::vector<aoc::destinies::DestinyEvent> out;
    struct StandingRead {
        std::string id;
        int32_t level = 0;
    };
    const auto read = server.character_states_.read(key, [](const aoc::world::Character& c) {
        return StandingRead{c.identity().id, static_cast<int32_t>(c.identity().level)};
    });
    if (!read) return out;
    const auto& id = read->id;
    out.push_back(event::level(read->level));
    // A certification above Novice in a profession is its Apprentice rule's. The destiny rules name the professions by the English words of the
    // client's own scripts; the leveling types are named for the worker (Alchemist, Chef...). UNVERIFIED mapping by name, one entry per type.
    static const std::map<std::string, std::string> kProfessions{
        {"Alchemist", "Alchemy"}, {"AnimalHusbandry", "AnimalHusbandry"}, {"ArcaneEngineer", "ArcaneEngineering"}, {"Armorsmith", "Armorsmithing"},
        {"Carpenter", "Carpentry"}, {"Chef", "Cooking"}, {"Farmer", "Farming"}, {"Fishing", "Fishing"}, {"Herbalist", "Herbalism"},
        {"Hunter", "Hunting"}, {"Jeweler", "Jeweler"}, {"Leatherworker", "Leatherworking"}, {"Lumberjack", "Lumberjacking"},
        {"Metalworker", "Metalworking"}, {"Miner", "Mining"}, {"Scribe", "Scribe"}, {"Stonemason", "Stonemasonry"}, {"Tailor", "Tailoring"},
        {"Tanner", "Tanning"}, {"Weaponsmith", "Weaponsmithing"}, {"Weaver", "Weaving"}};
    for (const auto& [type, certification] : server.held_certifications(id)) {
        const auto* leveling = server.leveling_catalog().find(type);
        if (!leveling) continue;
        std::string name = leveling->name;
        if (name.rfind("LevelingTypeDef_", 0) == 0) name.erase(0, 16);
        if (const auto it = kProfessions.find(name); it != kProfessions.end()) out.push_back(event::certification(it->second, 1));
    }
    if (server.stored_.node_roles(id).citizen) out.push_back(event::variable("HasBecomeCitizen", 1, true));
    if (server.party_service_.in_party(id)) out.push_back(event::variable("HasJoinedGroup", 1, true));
    // The story quests completed so far count for the retroactive CompleteQuest tasks.
    if (const auto book = server.story_books_.find(id); book != server.story_books_.end() && !book->second.completed().empty())
        out.push_back(event::quest_completed("Quest", static_cast<int32_t>(book->second.completed().size()), true));
    return out;
}

std::optional<aoc::party::IPartySink::Player> GameServer::PartyRelay::player_by_key(const std::string& key) {
    const auto* cs = server.clients_.find(key);
    if (!cs || cs->bot || cs->char_id.empty()) return std::nullopt;
    const auto name = server.character_states_.name_of(key);
    if (!name || name->empty()) return std::nullopt;
    return Player{key, cs->char_id, *name};
}

std::optional<aoc::party::IPartySink::Player> GameServer::PartyRelay::player_by_name(const std::string& name) {
    // Like a whisper's target (chat_routing.h): the ASCII-folded name of a seated character on a real, bootstrapped connection; a bot is skipped.
    const auto wanted = aoc::guilds::GuildRegistry::fold(name);
    for (auto& [key, cs] : server.clients_) {
        if (cs.char_id.empty() || !aoc::net::can_hear_chat(cs, std::string{})) continue;
        const auto seated = server.character_states_.name_of(key);
        if (seated && !seated->empty() && aoc::guilds::GuildRegistry::fold(*seated) == wanted) return Player{key, cs.char_id, *seated};
    }
    return std::nullopt;
}

std::string GameServer::PartyRelay::key_of(const std::string& character_id) {
    for (auto& [key, cs] : server.clients_) {
        if (cs.char_id != character_id || !aoc::net::can_hear_chat(cs, std::string{})) continue;
        // A stale key of a character that logged in again on another connection has no seated character any more.
        if (server.character_states_.name_of(key)) return key;
    }
    return {};
}

std::optional<aoc::net::ConnectionRef> GameServer::NodeMayorRelay::connection_of(const std::string& id) {
    // The party's lookup: a real, bootstrapped connection whose character is seated; a bot or a character still logging in has none
    // (a character still logging in gets the pair from the cache at its login offer).
    const auto key = server.party_relay_.key_of(id);
    if (key.empty()) return std::nullopt;
    auto* cs = server.clients_.find(key);
    if (!cs) return std::nullopt;
    return aoc::net::ConnectionRef{key, cs};
}

aoc::net::world_state::CharacterLookup GameServer::NodeMayorRelay::character_named(const std::string& name) {
    // The characters table only, as `!setgm` looks a name up: every seated character has a row there, an offline one is
    // appointed too, and a second character of the same name in another world makes the name ambiguous whoever is online.
    // The table's lookup yields two rows at most, which is all "ambiguous" needs.
    const auto rows = server.character_repository_.named(name);
    if (rows.size() == 1) return {aoc::net::world_state::MayorCandidate{rows.front().id, rows.front().name}, 1};
    return {std::nullopt, static_cast<int64_t>(rows.size())};
}

bool GameServer::send_stamped_callout(const std::string& key, aoc::protocol::emit::Callout callout) {
    auto* cs = clients_.find(key);
    if (!cs) return false;
    const auto stamp = aoc::net::new_callout_stamp();
    callout.creation_ticks = stamp.ticks;
    callout.key = stamp.key;
    return aoc::net::send_callout(*cs, key, callout, [&](ClientState& to, const std::string& to_key, uint32_t field, const aoc::protocol::emit::BunchWriter& parameters) {
        return send_controller_rpc(to, to.addr, to_key, field, parameters).has_value();
    });
}

bool GameServer::PartyRelay::send_callout(const std::string& key, const aoc::protocol::emit::Callout& callout) {
    return server.send_stamped_callout(key, callout);
}

bool GameServer::DestinyRelay::send_callout(const std::string& key, const aoc::protocol::emit::Callout& callout) {
    return server.send_stamped_callout(key, callout);
}

aoc::protocol::emit::GroupGuid GameServer::PartyRelay::new_guid() {
    // aoc::util::random_seed64: the standard random device returns zero words on some CPUs (util/random_hex.h).
    aoc::protocol::emit::GroupGuid guid{};
    for (auto& word : guid) word = static_cast<uint32_t>(aoc::util::random_seed64());
    return guid;
}

// ---- The player trade (features/player_trade/net/trade_service.h, docs/player-trade.md section 14) ----
// The store and the relay of the trade service. Every body runs with client_mu_ held (docs/player-trade.md:2540-2545): the service is only called from the RPC
// dispatch, the combat pass, the forget of a connection and the Emberspring service's teleport, which all hold it. So no body takes it, and none may reach
// send_bunch_packet, which does; the sends are the controller and pawn sends the rest of the server makes under the lock.

uint64_t GameServer::TradeStore::copper(const std::string& character_id) const { return server.stored_.copper(character_id); }

bool GameServer::TradeStore::in_memory(const std::string& character_id) const {
    // A test bot's session is transient. WorldState::persistent answers true for a character nobody has seated (world_state.cpp:69-73) and in_memory is false for
    // an id nobody knows (trade_settlement.h), so the character has to be seated.
    return server.character_states_.find(character_id).has_value() && !server.character_states_.persistent(character_id);
}

aoc::player_trade::StoreAnswer GameServer::TradeStore::store(const std::vector<aoc::player_trade::StoreSide>& sides) {
    using Stored = aoc::net::CharacterPersistence::TradeStored;
    using Answer = aoc::player_trade::StoreAnswer;
    std::vector<aoc::net::CharacterPersistence::TradeSide> written;
    written.reserve(sides.size());
    for (const auto& side : sides)
        written.push_back(aoc::net::CharacterPersistence::TradeSide{side.character_id, side.inventory, side.copper, side.from});
    // Both inventories and both wallets in one transaction, a test bot's half in memory after it (docs/player-trade.md:3129-3141). It sends nothing to a client.
    switch (server.stored_.store_trade(server.postgres_inventory(), server.inventory_repository(), written)) {
        case Stored::Done: return Answer::Stored;
        case Stored::NoFunds: return Answer::NoFunds;
        case Stored::Stale: return Answer::Stale;
        case Stored::Failed: break;
    }
    return Answer::Failed;
}

bool GameServer::TradeRelay::live(const ClientState& cs) {
    // The test of can_hear_chat (features/players/net/say_routing.h:42), with a bot allowed: a bot is a player in a trade (docs/player-trade.md:2538-2540).
    return cs.phase >= ClientState::CONNECTED && (cs.bot || cs.world_bootstrap_complete);
}

std::optional<aoc::player_trade::ITradeSink::Player> GameServer::TradeRelay::player_by_key(const std::string& client_key) {
    // A bot is a player here, unlike the party's (docs/player-trade.md:2538-2540). The guid is the one the wire names the player by, CharacterGuidCodec::parse of
    // the character id; a character whose id is not an FGuid, or parses to the zero guid, is no player.
    const auto* cs = server.clients_.find(client_key);
    if (!cs || cs->char_id.empty()) return std::nullopt;
    const auto state = server.character_states_.snapshot(client_key);
    if (!state) return std::nullopt;
    const auto guid = aoc::protocol::emit::CharacterGuidCodec::parse(state->identity.id);
    if (!guid || *guid == aoc::player_trade::Guid{}) return std::nullopt;
    return Player{client_key, state->identity.id, state->identity.name, state->identity.class_name, *guid, cs->account};
}

std::optional<aoc::player_trade::ITradeSink::Player> GameServer::TradeRelay::player_by_guid(const aoc::player_trade::Guid& guid) {
    // Every seated connection, a bot's too (docs/player-trade.md:2589-2600). A stale key of a character that logged in again on another connection has no seated
    // character any more, and player_by_key passes over it.
    std::string connected;
    for (auto& [key, cs] : server.clients_) {
        if (cs.char_id.empty() || !live(cs)) continue;
        const auto theirs = aoc::protocol::emit::CharacterGuidCodec::parse(cs.char_id);
        if (theirs && *theirs == guid) {
            if (auto player = player_by_key(key)) return player;
        }
        if (!connected.empty()) connected += ", ";
        connected += fmt::format("{} {}{}", server.character_states_.name_of(key).value_or(std::string("?")),
                                 theirs ? aoc::protocol::emit::guid_text(*theirs) : cs.char_id, cs.bot ? " (bot)" : "");
    }
    // Nobody has it (docs/player-trade.md:2596-2600): the log names the guid asked for and the guid of everyone connected, to show whether the client's guid is another one.
    spdlog::warn("[PlayerTrade] No one connected has the guid {}; connected: {}", aoc::protocol::emit::guid_text(guid),
                 connected.empty() ? std::string("no one") : connected);
    return std::nullopt;
}

bool GameServer::TradeRelay::corrupted(const std::string& client_key) {
    const auto* cs = server.clients_.find(client_key);
    return cs && !cs->char_id.empty() && server.pvp_flags_.state(cs->char_id).tier == aoc::pvp::PvpTier::Corrupted;
}

aoc::player_trade::ITradeSink::Standing GameServer::TradeRelay::standing(const std::string& client_key) {
    // What the checks of a request and of an answer read (docs/player-trade.md:2616-2656, :2677-2698). In combat and dead are the character's own
    // (world::Character::in_combat(), which the server holds and does not replicate, :2630-2634; dead()); the position is the one the server holds for the connection, a
    // bot's included, in cm, and none until the connection has sent or been given one.
    Standing out;
    server.character_states_.read(client_key, [&](const aoc::world::Character& c) {
        out.in_combat = c.in_combat();
        out.dead = c.dead();
        return true;
    });
    if (const auto* cs = server.clients_.find(client_key); cs && cs->position_current) out.position = *cs->position_current;
    return out;
}

void GameServer::TradeRelay::send_controller_rpc(const std::string& client_key, uint32_t field, const aoc::protocol::emit::BunchWriter& parameters) {
    auto* cs = server.clients_.find(client_key);
    if (!cs || cs->bot) return;   // a send to a bot is dropped at the socket (docs/player-trade.md:3182-3184)
    if (!server.send_controller_rpc(*cs, cs->addr, client_key, field, parameters))
        spdlog::warn("[PlayerTrade] The RPC {} could not be sent to {}", field, client_key);
}

void GameServer::TradeRelay::set_trade_flag(const std::string& client_key, bool on) {
    // One moment of the table of docs/player-trade.md section 10 (:1082-1089; trade_service.h): the player's own flag, to the player, and then its partner flag,
    // to every open view of the player (:3186-3224).
    namespace emit = aoc::protocol::emit;
    auto* cs = server.clients_.find(client_key);
    if (!cs) return;
    if (!cs->bot) {   // a bot has no client to send its own flag to (docs/player-trade.md:3182-3184)
        // The own flag (:3188-3199): the stream of section 10 (WorldAttunementsCodec::trade_in_progress), made and sent as the mount cosmetics are.
        // PlayerInfo, stably named at bootstrap: the player block's base + 21 (replicate_mount_cosmetics).
        const auto block = emit::WorldAttunementsCodec::player_info_block(server.allocate_player_block(client_key).base + 21,
                                                                          emit::WorldAttunementsCodec::trade_in_progress(on));
        if (!server.send_pawn_blocks(*cs, cs->addr, client_key, block))
            spdlog::warn("[PlayerTrade] The trade flag ({}) could not be sent to {}", on ? "on" : "off", client_key);
    }
    // The partner flag (derived, :3200-3207): the same bit on this player's body in every other player's view of it (RemotePlayers::trade_flag_changed). A bot is a
    // subject like any other, so a bot's body is sent it; a bot as a viewer never is, and the player's own connection was sent the own flag above. A view opened in
    // the middle of a trade does not draw it (choice).
    if (!cs->char_id.empty()) server.remote_players_.trade_flag_changed(server.clients_, cs->char_id, on);
}

void GameServer::TradeRelay::send_callout(const std::string& client_key, const std::string& text) {
    server.send_player_callout(client_key, text);   // the gathering callout's state: sent now, removed 3033 ms later (docs/player-trade.md:2834-2859)
}

std::optional<std::string> GameServer::TradeRelay::probation(const std::string& client_key) {
    return server.probation_refusal(client_key, "trade");
}

void GameServer::send_player_callout(const std::string& client_key, const std::string& text) {
    auto* cs = clients_.find(client_key);
    if (!cs || cs->bot) return;
    send_expiring_callout(*cs, cs->addr, client_key, text);
}

std::optional<std::string> GameServer::probation_refusal(const std::string& client_key, std::string_view activity) {
    if (!session_watch_ || !session_watch_->probation_enabled()) return std::nullopt;
    const auto* cs = clients_.find(client_key);
    if (!cs || cs->bot) return std::nullopt;
    return session_watch_->probation_refusal(cs->account, activity);
}

std::optional<std::string> GameServer::probation_account_refusal(const std::string& account, std::string_view activity, bool pending_restricts) {
    if (!session_watch_ || !session_watch_->probation_enabled() || account.empty()) return std::nullopt;
    return session_watch_->probation_refusal(account, activity, pending_restricts);
}

// Probation (docs/accounts.md "Probation") for a pick-up: own crates, of the same character or the same account, always may; a crate whose dropper is restricted never changes
// hands; a restricted picker may take a crate laid down on purpose (config/trade.json probation_takes_dropped_crates, Round 18 #9) but not loot (world::crate_is_loot). The picker's
// own text when it is the picker who is refused, the crate's neutral line when it is the dropper. The switch ships on since the owner's yes on 2026-11-07; its code default stays off (docs/accounts.md "Crates").
bool GameServer::crate_pickup_probation(const std::string& client_key, const ClientState& picker, const std::string& picker_character, const aoc::world::DroppedCrate& crate,
                                        std::string& callout) {
    const bool own = crate.dropped_by_id == picker_character || (!picker.account.empty() && crate.dropped_by_account == picker.account);
    if (own) return false;
    const bool loot = aoc::world::crate_is_loot(crate);
    const bool takes_dropped = crate_drop_settings().probation_takes_dropped_crates;
    const auto picker_text = probation_refusal(client_key, loot ? "pick up a crate another player lost" : "pick up another player's crate");
    const bool dropper = probation_account_refusal(crate.dropped_by_account, "pick up that crate").has_value();
    if (!aoc::world::crate_probation_blocks(own, picker_text.has_value(), dropper, loot, takes_dropped)) return false;
    const bool picker_refused = picker_text && (loot || !takes_dropped);
    callout = picker_refused ? *picker_text : std::string(aoc::world::crate_pickup_callout(aoc::world::CratePickupRefusal::Probation));
    return true;
}

std::string GameServer::account_of_character(const std::string& character_id) {
    if (character_id.empty()) return {};
    for (const auto& [key, client] : clients_)
        if (client.char_id == character_id) return client.account;
    try {
        return character_repository_.account_of(character_id).value_or(std::string());
    } catch (const std::exception& error) {
        spdlog::warn("[Probation] the account of character {} could not be read: {}", character_id, error.what());
        return {};
    }
}

void GameServer::TradeRelay::send_wallet(const std::string& client_key) {
    auto* cs = server.clients_.find(client_key);
    const auto state = server.character_states_.snapshot(client_key);
    if (!cs || cs->bot || !state) return;
    server.replicate_wallet(*cs, cs->addr, client_key, *state);   // a send that fails stays owed to the next heartbeat, and says so
}

void GameServer::TradeRelay::tell_phase(const std::string& client_key, const aoc::player_trade::SideDone& done, bool received) {
    namespace emit = aoc::protocol::emit;
    using EventType = emit::ItemStorageEventCodec::EventType;
    auto* cs = server.clients_.find(client_key);
    const auto state = server.character_states_.snapshot(client_key);
    if (!cs || !state) return;
    if (!cs->bot) {
        // P1 is the 266 with minus the copper the player gave and the 236 Removes of the items it gave, the giver as the instigator; P2 is the 266 with plus the
        // copper it got and the 236 Adds of what it got, a zero instigator (docs/player-trade.md:2994-3017). P1 goes out in the tick of the commit, so its Removes are
        // made from the commit's snapshots; P2 goes out kCompletionGap later, and its Adds are made from the bags as they are then. The wallet, the 139 and the flags
        // are the service's.
        const int64_t change = received ? static_cast<int64_t>(done.copper_got) : -static_cast<int64_t>(done.copper_given);
        if (!server.send_controller_rpc(*cs, cs->addr, client_key, emit::VendorCodec::kClientShowCurrencyCallout,
                                        emit::VendorCodec::currency_callout_parameters(emit::VendorCodec::kMoneyTier, change)))
            spdlog::warn("[PlayerTrade] The coin callout could not be sent to {}", client_key);
        bool told = false;
        if (received) {
            // Between the commit and P2 the player can have harvested into a stack the trade joined, or equipped what it was given, and an Add made from done.before and
            // done.after would set the client's stack back to its quantity at the commit, or add an item that is not in the bags any more. So the Adds are made from the bags
            // as they are now (received_now): one Add of the trade's share for each stack it grew, with the live stack in the item. The bags are read as the swap was
            // settled over them (a logged-in character is answered from memory). If they cannot be read no Add is sent, and the containers are delivered whole again below.
            std::optional<aoc::items::InventorySnapshot> bags;
            try {
                bags = server.inventory_repository().load(state->identity.id);
                if (!bags) spdlog::warn("[PlayerTrade] {} has no stored inventory to make the Adds of its trade from", state->identity.name);
            } catch (const std::exception& failure) {
                spdlog::warn("[PlayerTrade] The bags of {} could not be read to make the Adds of its trade from: {}", state->identity.name, failure.what());
            }
            if (bags) {
                const auto basis = aoc::player_trade::received_now(done, *bags);
                for (const auto& id : basis.gone)
                    spdlog::info("[PlayerTrade] The stack {} that {} received is in no bag now (used up or worn since the trade was stored): no Add is sent for it", id,
                                 state->identity.name);
                told = server.send_trade_storage_events(*cs, cs->addr, client_key, *state, basis.before, basis.after, EventType::Add,
                                                        std::optional<std::string>{std::string{}});
            }
        } else {
            told = server.send_trade_storage_events(*cs, cs->addr, client_key, *state, done.before, done.after, EventType::Remove);
        }
        if (!told) cs->equipment_restore_sent = false;   // the containers are delivered whole again (restore_equipment)
    }
    // The equipment sync is P1's alone, as after any stored inventory change (DeconstructionRelay::inventory_changed): from the commit on the bags hold done.after, and P1
    // applies it. P2 would apply the same done.after kCompletionGap later, and put the appearance, the held items, the cargo hold and the worn stats back to the gear of the
    // commit, undoing whatever the player equipped in between. A bot has an inventory like anyone, so its P1 runs the sync too. The quest items are recount_story_items's,
    // once, after P2's 139.
    if (!received)
        aoc::net::world_state::CharacterEquipmentSync{server.character_states_, &server.equipment_service()}.apply(state->identity.id, done.after);
    if (!received && cs) server.reconcile_active_mount(*cs, client_key, done.after, "its mount item was traded");
}

void GameServer::TradeRelay::send_given(const std::string& client_key, const aoc::player_trade::SideDone& done) { tell_phase(client_key, done, false); }

void GameServer::TradeRelay::send_received(const std::string& client_key, const aoc::player_trade::SideDone& done) { tell_phase(client_key, done, true); }

void GameServer::TradeRelay::recount_story_items(const std::string& client_key, const aoc::player_trade::SideDone& done) {
    // The quest items of a player after its trade: once, from TradeService::pay after the player's 139 SUCCESS and after every flag and wallet block, with the items it
    // received as the ones it acquired (the shape DeconstructionRelay::inventory_changed passes its rewards in). A bot has no quests.
    auto* cs = server.clients_.find(client_key);
    if (!cs || cs->bot) return;
    server.story_items_changed(*cs, client_key, "a player trade", done.acquired);
}

const aoc::player_trade::TradeSettlement& GameServer::TradeRelay::settlement() {
    if (!settlement_)
        settlement_.emplace(server.design_catalogs(), server.inventory_repository(), server.trade_store_,
                            [] { return GameServer::random_item_instance_id(); });
    return *settlement_;
}

std::optional<aoc::player_trade::Reason> GameServer::TradeRelay::check_offer(const aoc::player_trade::Side& side) {
    if (const auto key = server.caster_of(side.character_id))
        if (const auto* cs = server.clients_.find(*key))
            for (const auto& offered : side.items)
                if (server.active_mount_uses_item(*cs, offered.instance_id))
                    return aoc::player_trade::Reason::Equipped;
    try {
        return settlement().check_offer(side);
    } catch (const std::exception& failure) {
        spdlog::warn("[PlayerTrade] The offer of {} could not be checked: {}", side.character_id, failure.what());
        return aoc::player_trade::Reason::Inventory;
    }
}

std::optional<aoc::player_trade::Reason> GameServer::TradeRelay::check_lock(const aoc::player_trade::Side& own, const aoc::player_trade::Side& partner) {
    if (const auto key = server.caster_of(own.character_id))
        if (const auto* cs = server.clients_.find(*key))
            for (const auto& offered : own.items)
                if (server.active_mount_uses_item(*cs, offered.instance_id))
                    return aoc::player_trade::Reason::Equipped;
    try {
        return settlement().check_lock(own, partner);
    } catch (const std::exception& failure) {
        spdlog::warn("[PlayerTrade] The LOCK of {} could not be checked: {}", own.character_id, failure.what());
        return aoc::player_trade::Reason::Inventory;
    }
}

std::optional<aoc::player_trade::Reason> GameServer::TradeRelay::check_finalize(const aoc::player_trade::Side& own, const aoc::player_trade::Side& partner) {
    if (const auto key = server.caster_of(own.character_id))
        if (const auto* cs = server.clients_.find(*key))
            for (const auto& offered : own.items)
                if (server.active_mount_uses_item(*cs, offered.instance_id))
                    return aoc::player_trade::Reason::Equipped;
    try {
        return settlement().check_finalize(own, partner);
    } catch (const std::exception& failure) {
        spdlog::warn("[PlayerTrade] The FINALIZE of {} could not be checked: {}", own.character_id, failure.what());
        return aoc::player_trade::Reason::Inventory;
    }
}

aoc::player_trade::Outcome GameServer::TradeRelay::settle(const aoc::player_trade::Side& a, const aoc::player_trade::Side& b) {
    namespace pt = aoc::player_trade;
    const pt::Side* sides[2] = {&a, &b};
    for (size_t i = 0; i < 2; ++i)
        if (const auto key = server.caster_of(sides[i]->character_id))
            if (const auto* cs = server.clients_.find(*key))
                for (const auto& offered : sides[i]->items)
                    if (server.active_mount_uses_item(*cs, offered.instance_id))
                        return pt::Refused{i, pt::Reason::Equipped};
    const pt::TradeSettlement* swap = nullptr;
    try {
        swap = &settlement();
    } catch (const std::exception& failure) {
        spdlog::warn("[PlayerTrade] The swap of {} and {} cannot be settled: {}", a.character_id, b.character_id, failure.what());
        return pt::Refused{0, pt::Reason::Inventory};
    }
    pt::Outcome outcome = pt::NotStored{pt::StoreAnswer::Failed};
    try {
        outcome = swap->settle(a, b);
    } catch (const std::exception& failure) {
        spdlog::error("[PlayerTrade] The swap of {} and {} threw, which settle() is documented never to do: {}", a.character_id, b.character_id, failure.what());
    }
    // Nothing was stored, so nothing was sent; but memory may have moved to what the database holds (a stale inventory, a lost answer), so both players get their
    // containers and wallets again before the service ends the trade (docs/player-trade.md:3139-3141, :3150-3152).
    if (std::holds_alternative<pt::NotStored>(outcome)) {
        resend(a.character_id);
        resend(b.character_id);
    }
    return outcome;
}

void GameServer::TradeRelay::resend(const std::string& character_id) {
    for (auto& [key, cs] : server.clients_) {
        if (cs.char_id != character_id || cs.bot || !live(cs)) continue;
        const auto state = server.character_states_.snapshot(key);
        if (!state) continue;   // a stale key of a character that logged in again on another connection
        cs.equipment_restore_sent = false;
        server.restore_equipment(cs, cs.addr, key);
        server.replicate_wallet(cs, cs.addr, key, *state);
        return;
    }
}

aoc::player_trade::Guid GameServer::TradeRelay::new_guid() {
    // Random words (aoc::util::random_seed64: the standard random device returns zero words on some CPUs, util/random_hex.h) in the shape of a version-4 guid, which
    // all 13 captured trade guids have (docs/player-trade.md:523-528): the 13th hex digit is 4 and the 17th is 8, 9, a or b. It is never the zero guid.
    aoc::player_trade::Guid guid{};
    for (auto& word : guid) word = static_cast<uint32_t>(aoc::util::random_seed64());
    guid[1] = (guid[1] & 0xFFFF0FFFu) | 0x00004000u;
    guid[2] = (guid[2] & 0x3FFFFFFFu) | 0x80000000u;
    return guid;
}

#if AOC_HAS_DEV_API

std::vector<aoc::devtools::PlayerStatus> GameServer::DevToolsRelay::bot_players() {
    std::vector<aoc::devtools::PlayerStatus> out;
    for (const auto& bot : server.bots_.all()) {
        aoc::devtools::PlayerStatus status;
        status.character_id = "bot:" + bot.name;
        status.name = bot.name;
        status.level = static_cast<uint32_t>(bot.level);
        status.class_name = bot.cls;
        status.bot_id = bot.body;
        status.bot_side = bot.side == aoc::net::BotSide::Friend ? "friend" : "enemy";
        status.bot_party = server.bots_.in_party(bot.body);
        status.bot_kind = "body";
        status.online = false;  // a creature, not a connection
        if (const auto* npc = server.npc_combat().find_id(bot.body)) {
            status.health = std::array<float, 2>{static_cast<float>(npc->health),
                                                 static_cast<float>(npc->max_health)};
            status.position = std::array<double, 3>{npc->x, npc->y, npc->z};
            status.dead = !npc->alive();
        }
        out.push_back(std::move(status));
    }
    return out;
}

nlohmann::json GameServer::DevToolsRelay::server_load() {
    // The creatures by tier: one the notice scan asks is idle -- the scan's
    // own answer (`npc_scan_candidates`, `activity.near_players_only`), or
    // every creature with that switch off.
    using Walk = aoc::metrics::CreatureTally::Walk;
    const bool near_only = server.creature_ai().activity.near_players_only;
    std::vector<uint64_t> scanned;
    if (near_only) {
        std::vector<aoc::world::Contender> players;
        for (const auto& [client_key, cs] : server.clients_)
            if (cs.phase >= ClientState::CONNECTED && cs.position_current)
                players.push_back({client_key, (*cs.position_current)[0], (*cs.position_current)[1],
                                   (*cs.position_current)[2]});
        server.npc_scan_candidates(players, scanned);
    }
    aoc::metrics::CreatureTally tally;
    for (const auto& [actor, npc] : server.npc_combat().all()) {
        auto walk = Walk::None;
        if (const auto it = server.npc_walkers_.find(actor); it != server.npc_walkers_.end())
            walk = it->second.home || it->second.leash ? Walk::Returning : Walk::Walking;
        tally.add(npc.alive(), server.npc_aggro_.find(actor) != nullptr, walk,
                  !near_only || std::binary_search(scanned.begin(), scanned.end(), actor));
    }
    auto tiers = tally.tiers();
    tiers.population = server.population_actors_.size();
    return server.server_load_.json(kCombatTick, tiers);
}

std::vector<aoc::devtools::ConsoleConnection> GameServer::DevToolsRelay::connections() {
    std::vector<aoc::devtools::ConsoleConnection> out;
    for (auto& [key, cs] : server.clients_) out.push_back({key, &cs, server.character_states_.snapshot(key)});
    return out;
}

std::optional<std::vector<aoc::devtools::PlayerStatus>> GameServer::DevToolsRelay::player_statuses() {
    std::vector<aoc::devtools::PlayerStatus> players;
    players.reserve(server.clients_.size());
    for (const auto& [key, cs] : server.clients_) {
        if (cs.phase < ClientState::CONNECTED) continue;
        auto status = server.character_states_.read(key, [&](const aoc::world::Character& ch) {
            aoc::devtools::PlayerStatus s;
            const auto& identity = ch.identity();
            s.character_id = identity.id;
            s.name = identity.name;
            s.game_master = identity.game_master;
            s.level = identity.level;
            s.class_name = identity.class_name;
            if (ch.sheet_declared()) {
                const auto h = ch.health();
                const auto m = ch.mana();
                const auto st = ch.stamina();
                s.health = std::array<float, 2>{h.current, h.maximum};
                s.mana = std::array<float, 2>{m.current, m.maximum};
                s.stamina = std::array<float, 2>{st.current, st.maximum};
            }
            s.dead = ch.dead();
            s.gm_tag = ch.gm_tag_wanted();
            s.hidden = ch.gm_hidden();
            s.no_clip = ch.gm_no_clip();
            return s;
        });
        if (!status) continue;
        if (cs.position_current) status->position = *cs.position_current;
        status->god = cs.invulnerable;
        status->chase = cs.chased;
        status->unnoticed = cs.unnoticed;
        if (cs.bot) status->bot_kind = "player";
        uint32_t spawned = 0;
        if (!cs.gm_spawned.empty()) {
            for (const auto& [actor, npc] : server.npc_combat().all()) {
                (void)actor;
                if (npc.alive() && cs.gm_spawned.count(npc.id)) ++spawned;
            }
        }
        status->spawned = spawned;
        players.push_back(std::move(*status));
    }
    for (auto& bot : bot_players()) players.push_back(std::move(bot));
    return players;
}

bool GameServer::DevToolsRelay::authorize_live_request(const aoc::devtools::live::DoorRequest& request) {
    if (!request.by) return false;
    try {
        if (!server.gm_permissions_.session_proof_matches(request.by->account_id, request.by->role,
                                                         request.by->session_proof)) return false;
        const auto policy = server.gm_permissions_.active_policy(request.by->account_id);
        if (!policy || !aoc::stats::ci_equals(policy->username, request.by->username)) return false;
        return server.gm_permissions_.request_allowed(request.by->account_id,
                                                       aoc::devtools::live::route_name(request.route), request.body);
    } catch (const aoc::storage::pg::DatabaseError& error) {
        spdlog::warn("[GM] Live authorization unavailable (SQLSTATE {})", error.sqlstate());
        return false;
    }
}

std::vector<aoc::net::ConsoleReply> GameServer::DevToolsRelay::run_gm_line(ClientState& cs, const std::string& client_key,
                                                const std::string& line) {
    return server.run_gm_line(cs, client_key, line, true);
}

bool GameServer::DevToolsRelay::deliver_gm_replies(ClientState& cs, const std::string& client_key,
                        const std::vector<aoc::net::ConsoleReply>& replies) {
    return server.deliver_gm_replies(cs, cs.addr, client_key, replies);
}

nlohmann::json GameServer::DevToolsRelay::character_edit(const nlohmann::json& request) {
    nlohmann::json out;
    try {
        out = server.character_edits_.execute(request);
    } catch (const std::exception& ex) {
        return {{"ok", false}, {"error", ex.what()}};
    }
    // As a polled edit (connection_upkeep_locked): it may have killed or revived anyone, so every connection is
    // settled on the next heartbeat.
    server.character_edit_settle_ = true;
    return out;
}

nlohmann::json GameServer::DevToolsRelay::inventory_edit(const nlohmann::json& request) {
    // As poll_inventory_edits: the inventory is the restored equipment's, which only that mode keeps.
    if (!server.config_.restore_equipment_at_login)
        return {{"ok", false}, {"error", "inventory edits need a server started with --restore-equipment"}};
    // The door erased the body's "operator" after checking it (LiveDoor::handle_post); the item ledger names who asked, so the checked operator's username goes back in.
    nlohmann::json edit = request;
    if (server.dev_)
        if (const auto* by = server.dev_->live_operator()) edit["operator"] = by->username;
    aoc::net::world_state::InventoryEditInbox::Outcome outcome;
    try {
        outcome = server.inventory_edits().execute(edit);
    } catch (const std::exception& ex) {
        return {{"ok", false}, {"error", ex.what()}};
    }
    if (outcome.changed_character) {
        for (auto& [key, client] : server.clients_)
            if (client.char_id == *outcome.changed_character) client.equipment_restore_sent = false;
        spdlog::info("[Inventory] {} changed; container resend queued", *outcome.changed_character);
    }
    return outcome.result;
}
#endif

std::optional<aoc::net::ResetDone> GameServer::TestStageRelay::reset(const std::string& client_key) {
    auto* cs = server.clients_.find(client_key);
    const auto before = server.character_states_.snapshot(client_key);
    if (!cs || !before) return std::nullopt;
    aoc::net::ResetDone done;
    done.name = before->identity.name;
    if (before->dead && server.revive_player(client_key, "!reset")) {
        server.settle_player_death(*cs, cs->addr, client_key);
        done.revived = true;
    }
    const auto state = server.character_states_.snapshot(client_key);
    if (!state) return done;
    const std::pair<aoc::world::Vital, const char*> vitals[] = {
        {aoc::world::Vital::Health, "Health"}, {aoc::world::Vital::Mana, "Mana"},
        {aoc::world::Vital::Stamina, "Stamina"}};
    for (const auto& [vital, label] : vitals) {
        const auto& pool = vital == aoc::world::Vital::Health ? state->health
                         : vital == aoc::world::Vital::Mana   ? state->mana
                                                              : state->stamina;
        if (pool.current < pool.maximum
            && server.character_states_.set_current(state->identity.id, vital, pool.maximum))
            done.pools.push_back(fmt::format("{} {:.0f}->{:.0f}", label, pool.current, pool.maximum));
    }
    const auto actor = server.character_actor(client_key);
    if (const auto view = server.effect_world_.view(actor)) {
        const auto now = std::chrono::steady_clock::now();
        for (const auto& effect : view->effects) {
            if (effect.granted) {
                ++done.passives_kept;
                continue;
            }
            if (effect.expires.time_since_epoch().count() && effect.expires <= now) continue;
            if (server.effects().take_off(actor, effect, now)) done.effects.push_back(effect.name);
        }
    }
    return done;
}

std::vector<std::string> GameServer::TestStageRelay::cooldowns_back(const std::string& client_key) {
    std::vector<std::string> back;
    auto* cs = server.clients_.find(client_key);
    if (!cs) return back;
    std::vector<uint64_t> cooling;
    for (const auto& [ability, owed] : cs->cooldowns) cooling.push_back(ability);
    for (const auto ability : cooling) {
        const auto label = server.ability_catalog().label(ability);
        server.reset_cooldown(*cs, client_key, ability, label);
        back.push_back(label);
    }
    return back;
}

std::vector<aoc::net::StageSpawn> GameServer::TestStageRelay::spawned(const std::string& client_key) {
    std::vector<aoc::net::StageSpawn> out;
    const auto* cs = server.clients_.find(client_key);
    if (!cs) return out;
    for (const auto& id : cs->gm_spawned) {
        aoc::net::StageSpawn one;
        one.id = id;
        if (const auto* bot = server.bots_.by_body(id)) {
            one.bot = true;
            one.what = bot->name;
        }
        if (const auto* npc = server.npc_combat().find_id(id)) {
            if (!one.bot) one.what = npc->dummy ? "dummy" : npc->archetype;
            if (cs->position_current)
                one.distance_cm = std::hypot(npc->x - (*cs->position_current)[0],
                                             npc->y - (*cs->position_current)[1]);
        }
        out.push_back(std::move(one));
    }
    return out;
}

bool GameServer::TestStageRelay::remove_spawn(const std::string& client_key, const aoc::net::StageSpawn& spawn) {
    const bool gone = server.bot_relay_.remove_body(client_key, spawn.id);
    if (spawn.bot) server.bots_.body_gone(spawn.id);
    return gone || spawn.bot;
}

size_t GameServer::TestStageRelay::end_zones(const std::string& client_key) {
    const auto state = server.character_states_.snapshot(client_key);
    return state ? server.lingering_zones_.cut_owned_by(state->identity.id) : 0;
}

std::optional<aoc::net::StagePoint> GameServer::TestStageRelay::position(const std::string& client_key) {
    const auto* cs = server.clients_.find(client_key);
    if (!cs || !cs->position_current) return std::nullopt;
    const auto& at = *cs->position_current;
    return aoc::net::StagePoint{at[0], at[1], at[2], cs->facing_deg};
}

void GameServer::TestStageRelay::log(const std::string& line) { spdlog::info("{}", line); }

void GameServer::EventRelay::log(const std::string& line) { spdlog::info("{}", line); }

std::optional<aoc::net::ActorEvent> GameServer::event_on(uint64_t actor, const char* kind) {
    aoc::net::ActorEvent event;
    event.kind = kind;
    if (const auto* npc = npc_combat_.find(actor)) {
        if (const auto* bot = bots_.by_body(npc->id)) {
            event.actor = bot->name;
            event.aliases = {npc->id};
        } else {
            event.actor = npc->id;
            event.aliases = {npc->archetype};
        }
        return event;
    }
    const auto character = character_effects_.character_of(actor);
    const auto name = character ? character_states_.read_id(*character, [](const aoc::world::Character& c) {
        return c.identity().name;
    }) : std::nullopt;
    if (!name) return std::nullopt;
    event.actor = *name;
    return event;
}

std::string GameServer::event_name_of(const std::string& owner_key) {
    if (owner_key.empty()) return {};
    if (auto name = character_states_.name_of(owner_key)) return std::move(*name);
    if (const auto* bot = bots_.by_body(owner_key)) return bot->name;
    return owner_key;
}

void GameServer::note_event(uint64_t actor, const char* kind, const std::string& from, const std::string& ability,
                std::optional<double> value) {
    auto event = event_on(actor, kind);
    if (!event) return;
    event->from = from;
    event->ability = ability;
    event->value = value;
    record_event(std::move(*event));
}

void GameServer::note_event(const std::string& character, const char* kind, const std::string& from,
                const std::string& ability, std::optional<double> value) {
    aoc::net::ActorEvent event;
    event.actor = character;
    event.kind = kind;
    event.from = from;
    event.ability = ability;
    event.value = value;
    record_event(std::move(event));
}

void GameServer::note_blow(const std::string& character, float absorbed, float taken, const std::string& from,
               const std::string& ability) {
    if (absorbed > 0) note_event(character, "shield", from, ability, absorbed);
    if (taken > 0) note_event(character, "damage", from, ability, taken);
}

void GameServer::note_strike(uint64_t actor, const aoc::world::NpcStrike& strike, const std::string& from,
                 const std::string& ability) {
    if (strike.damage > 0) note_event(actor, "damage", from, ability, strike.damage);
    if (strike.killed) note_event(actor, "death", from, ability);
}

void GameServer::note_effect(uint64_t actor, const aoc::world::NpcEffect& effect, std::optional<double> seconds) {
    const bool on = seconds.has_value();
    struct ClearExtension {
        std::optional<std::pair<double, double>>& slot;
        ~ClearExtension() { slot.reset(); }
    } clear_extension{pending_extension_};
    if (const auto* record = effect_records().find_by_id(effect.record); record && record->hidden()) {
        // Hidden is a UI category, not an exemption from the owner's
        // gameplay CurrentEffects. Never publish these entries to viewers
        // or the public effect event list.
        std::string key;
        auto* const client = connected_client_of_actor(actor, key);
        if (!client || !effect.item || !client->character_replication.ready()
            || client->effect_array_key >= 0x7fffffff) return;
        const auto component = character_actor(key) + kStatsComponentOffset;
        const auto array_key = ++client->effect_array_key;
        try {
            const auto block = seconds
                ? aoc::protocol::emit::EffectInstanceCodec::current_effect(
                    component, array_key, effect.item, effect_entry(effect, *seconds))
                : aoc::protocol::emit::EffectInstanceCodec::effect_ended(component, array_key, effect.item);
            if (!send_pawn_blocks(*client, client->addr, key, block))
                spdlog::warn("[Combat] Owner effect {} could not be sent to {}", effect.name, key);
        } catch (const std::exception& ex) {
            spdlog::warn("[Combat] Owner effect {} could not be built: {}", effect.name, ex.what());
        }
        return;
    }
    const auto* locks = triggering_crowd_control(effect);
    for (const char* kind : {on ? "effect_on" : "effect_off", on ? "cc_on" : "cc_off"}) {
        if (kind[0] == 'c' && !locks) break;
        auto event = event_on(actor, kind);
        if (!event) return;
        event->from = event_name_of(effect.instigator);
        if (effect.source_ability) event->ability = ability_catalog().label(effect.source_ability);
        event->effect = effect.name;
        if (on) {
            event->stacks = effect.stacks;
            event->seconds = seconds;
            if (kind[0] == 'e' && pending_extension_) {
                event->extended_by = pending_extension_->first;
                event->remaining_before = pending_extension_->second;
            }
        }
        record_event(std::move(*event));
    }
}

std::vector<aoc::net::ConnectionRef> GameServer::NodeLevelRelay::connections() {
    std::vector<aoc::net::ConnectionRef> out;
    for (auto& [key, cs] : server.clients_) out.push_back({key, &cs});
    return out;
}

bool GameServer::NodeLevelRelay::send_game_state_blocks(ClientState& cs, const sockaddr_in& addr, const std::string& client_key,
                            const aoc::protocol::emit::BunchWriter& blocks) {
    return server.send_reliable_blocks(cs, addr, client_key, kGameStateChannel, blocks);
}

bool GameServer::NodeLevelRelay::send_controller_rpc(ClientState& cs, const sockaddr_in& addr, const std::string& client_key,
                         uint32_t field_index, const aoc::protocol::emit::BunchWriter& parameters) {
    return server.send_controller_rpc(cs, addr, client_key, field_index, parameters).has_value();
}

void GameServer::NodeLevelRelay::log_unhandled_rpc(ClientState& cs, const std::string& client_key, uint32_t field,
                       const uint8_t* data, size_t data_len, size_t pos, uint64_t payload_bits) {
    server.log_unhandled_rpc(cs, client_key, /*channel=*/3, field, data, data_len, pos, payload_bits);
}

std::vector<aoc::protocol::emit::NodeSummaryPlot> GameServer::NodeLevelRelay::plot_overview(int64_t node, uint8_t level) {
    return server.node_plots_ ? server.node_plots_->overview(node, level)
                              : std::vector<aoc::protocol::emit::NodeSummaryPlot>{};
}

std::string GameServer::NodeLevelRelay::plot_name(int64_t plot) {
    const auto* record = server.node_plots_ ? server.node_plots_->layouts().plot(plot) : nullptr;
    return record ? record->name : std::string{};
}

// The name the game shows when the record has one (Smithy), else the record's own; `!nodeplot` takes either.
std::string GameServer::NodeLevelRelay::building_name(int64_t building) {
    const auto* record = server.node_plots_ ? server.node_plots_->layouts().building(building) : nullptr;
    if (!record) return {};
    return record->display_name.empty() ? record->name : record->display_name;
}

std::optional<aoc::world::MayorMessage> GameServer::NodeLevelRelay::mayor_message(int64_t node) {
    const auto* message = server.mayor_messages_ ? server.mayor_messages_->get(node) : nullptr;
    return message ? std::optional<aoc::world::MayorMessage>(*message) : std::nullopt;
}

void GameServer::NodeLevelRelay::fill_relics(aoc::protocol::emit::NodeSummary& summary) {
    if (server.node_relics_)
        server.node_relics_->fill_summary(summary, server.node_has_construction_house_relic_slot(summary.node));
}

std::vector<aoc::protocol::emit::NodeSummarySkillPoints> GameServer::NodeLevelRelay::skill_points(int64_t node) {
    std::vector<aoc::protocol::emit::NodeSummarySkillPoints> out;
    if (!server.building_node_mods_) return out;
    for (const auto& point : aoc::world::settlement_skill_points(*server.building_node_mods_, server.settlement_plots(node)))
        out.push_back({static_cast<int64_t>(point.type), point.quantity});
    return out;
}

int64_t GameServer::NodeLevelRelay::next_maintenance(int64_t) {
    return server.node_maintenance_ ? server.node_maintenance_->next_due(static_cast<int64_t>(server.synchronized_seconds()) + aoc::world::GameClock::kEpoch) : 0;
}

std::string GameServer::NodeLevelRelay::maintenance_note(int64_t node) {
    return server.node_maintenance_ ? server.node_maintenance_->note(node) : std::string{};
}

std::vector<aoc::world::SettlementPlot> GameServer::settlement_plots(int64_t node) const {
    std::vector<aoc::world::SettlementPlot> out;
    if (!node_plots_) return out;
    auto* self = const_cast<GameServer*>(this);
    const auto* node_record = self->city_node_catalog().record(node);
    if (!node_record) return out;
    const auto& layouts = self->catalogs_.node_layouts(config_.design_directory);
    for (const auto plot : layouts.plots(*node_record, node_levels_.level_if_loaded(node))) {
        const auto state = node_plots_->state(node, plot);
        if (!state.building) continue;
        out.push_back({static_cast<uint64_t>(state.building), state.state, node_plots_->enabled_expansions(node, plot), plot});
    }
    return out;
}

aoc::world::CaravanNodeBoons GameServer::caravan_node_boons_at(double x, double y, double z) {
    if (!building_node_mods_) return {};
    const auto node = static_cast<int64_t>(zone_node_at(x, y, z));
    if (!node) return {};
    return aoc::world::caravan_node_boons(node, aoc::world::settlement_zoi_effects(*building_node_mods_, settlement_plots(node)),
                                          effect_records());
}

size_t GameServer::push_node_inventory(int64_t node) {
    if (!node_plots_) return 0;
    const auto reply = node_plots_->inventory_reply(node);
    if (!reply) return 0;
    size_t sent = 0;
    for (auto& [client_key, cs] : clients_) {
        if (cs.phase < ClientState::CONNECTED || cs.bot || cs.char_id.empty() || stored_.node_roles(cs.char_id).mayor != node) continue;
        if (send_controller_rpc(cs, cs.addr, client_key, aoc::protocol::emit::NodeInventoryCodec::kReplyField, *reply)) {
            ++sent;
            spdlog::info("[NodeInventory] {:#x} -> {} (the stockpile changed)", static_cast<uint64_t>(node), client_key);
        } else {
            spdlog::warn("[NodeInventory] {:#x} to {} could not be sent", static_cast<uint64_t>(node), client_key);
        }
    }
    return sent;
}

bool GameServer::node_has_construction_house_relic_slot(int64_t node) const {
    if (!node_plots_ || !node_relics_) return false;
    const uint64_t exp = node_relics_->catalog().defaults().construction_house_slot_expansion;
    if (!exp) return false;
    auto* self = const_cast<GameServer*>(this);
    const auto* node_record = self->city_node_catalog().record(node);
    if (!node_record) return false;
    const auto& layouts = self->catalogs_.node_layouts(config_.design_directory);
    for (const auto plot : layouts.plots(*node_record, node_levels_.level_if_loaded(node))) {
        if (node_plots_->enabled_expansions(node, plot).count(exp) > 0) return true;
    }
    return false;
}

int32_t GameServer::relic_instances_available(const std::string& relic_name) const {
    if (!node_relics_ || !node_relics_->available()) return 0;
    const auto* def = node_relics_->catalog().by_name(relic_name);
    if (!def) return 1;
    try {
        uint64_t carried = 0;
        if (def->item_id != 0) {
            // Includes offline owners and all existing durable cargo locations. Runtime
            // corpses, ground crates and transient test inventories are counted below.
            carried = node_relic_store_.item_count(def->item_id);
            carried += runtime_relic_item_count(def->item_id);
        }
        return node_relics_->instances_available(
            relic_name, static_cast<int32_t>(std::min<uint64_t>(carried, std::numeric_limits<int32_t>::max())));
    } catch (const std::exception& ex) {
        spdlog::warn("[NodeRelics] available instances of {} could not be read: {}", relic_name, ex.what());
        return 0;
    }
}

uint64_t GameServer::runtime_relic_item_count(uint64_t item) const {
    uint64_t carried = 0;
    if (item) {
        for (const auto& [actor, corpse] : mob_corpses_) {
            (void)actor;
            for (const auto& [slot_idx, slot] : corpse.slots) {
                (void)slot_idx;
                if (slot.item.variant.item_id == item)
                    carried += std::max<uint32_t>(1, slot.item.quantity);
            }
        }
        for (const auto& [actor, dropped] : dropped_crates_.all()) {
            (void)actor;
            if (dropped.item.variant.item_id == item) carried += std::max(1u, dropped.item.quantity);
        }
        for (const auto& [key, cs] : clients_) {
            (void)key;
            // Real character inventories were counted by the durable query already.
            if (cs.char_id.empty() || !transient_inventories_ ||
                !transient_inventories_->holds(cs.char_id)) continue;
            if (const auto inv = const_cast<GameServer*>(this)->inventory_repository().load(cs.char_id)) {
                if (const auto it = inv->equipment.find(aoc::items::EquipSlot::CargoHold);
                    it != inv->equipment.end() && it->second.variant.item_id == item) {
                    carried += std::max(1u, it->second.quantity);
                }
                inv->for_each_carried([&](const aoc::items::ItemInstance& stack) {
                    if (stack.variant.item_id == item)
                        carried += std::max<uint32_t>(1, stack.quantity);
                });
            }
        }
        carried += relic_world_spawns_.pending_item_count(item);
    }
    return carried;
}

// A caravan carrying a relic stands in a node that will not take it: its owner is told why, once per wagon and node
// (our own message; retail's is stripped, docs/node-relic-wire.md). Kept out of deliver_caravan_relics, whose chat
// line is the delivery's own and follows its transaction (test_atomic_call_sites). No refusal: forgets the wagon.
void GameServer::tell_relic_refusal(const std::array<uint32_t, 4>& owner, const std::string& vehicle_guid,
                                    const std::optional<aoc::net::RelicCaravanRefusal>& refusal) {
    if (!refusal) {
        relic_refusal_told_.erase(vehicle_guid);
        return;
    }
    const auto told = std::to_string(refusal->node) + ":" + std::to_string(static_cast<int>(refusal->why));
    if (relic_refusal_told_[vehicle_guid] == told) return;
    relic_refusal_told_[vehicle_guid] = told;
    const auto name = city_node_catalog().label(static_cast<int64_t>(refusal->node));
    using Why = aoc::net::RelicCaravanRefusal::Why;
    const auto line = refusal->why == Why::NoCaravans
        ? fmt::format("{} takes no caravans: its Reliquary can't take your relic", name)
        : refusal->why == Why::LevelUnknown
        ? fmt::format("{}'s level isn't known yet: your relic waits on the caravan", name)
        : fmt::format("{} is {}: a relic is taken in from {} up, so it stays on your caravan", name,
                      aoc::world::node_level_name(refusal->level), aoc::world::node_level_name(refusal->needed));
    spdlog::info("[NodeRelics] caravan {} carries a relic in {}: {}", vehicle_guid, name, line);
    for (auto& [key, cs] : clients_) {
        const auto played = aoc::protocol::emit::CharacterGuidCodec::parse(cs.char_id);
        if (played && *played == owner) send_chat_line(cs, cs.addr, key, line);
    }
}

aoc::net::CaravanRelicDelivery GameServer::deliver_caravan_relics(
    const std::array<uint32_t, 4>& owner, const aoc::net::StabledVehicle& vehicle,
    const std::array<double, 3>& at, bool recover_only) {
    aoc::net::CaravanRelicDelivery out;
    if (!config_.native_mode || is_relay_mode()) return out;
    const std::string id = caravan_turn_in_character(owner);
    try {
    if (id.empty()) {
        out.unresolved = recover_only;
        return out;
    }
    if (recover_only) {
        // Recovery never replays an exchange, even if the wagon has moved to
        // another node. Full vehicle authority also reopens the cached gate.
        // The row is read first and without a Reliquary: it is what a wreck's
        // crates are laid from, so a missing or unreadable Reliquary must not
        // hold it (caravan_relic_recovery.h).
        aoc::net::CaravanRelicRecoverySteps steps;
        steps.read_vehicles = [&] { return stored_.reread_vehicles(id); };
        steps.vehicle_crates = [&] { return stored_.vehicle_crates(id, vehicle.guid); };
        steps.vehicles = [&] { return stored_.vehicles(id); };
        steps.mark_vehicles_unread = [&] { stored_.mark_vehicle_crates_unread(id); };
        // The destination of an uncertain earlier transfer is not inferred
        // from the wagon's new position; refresh every subscribed node.
        if (node_relics_) steps.refresh_reliquaries = [this] {
            node_relics_->reload();
            for (const auto node : city_node_catalog().keys_on_map(aoc::net::world_state::NodeLevelService::kMap))
                notify_node_relics_changed(node);
        };
        return aoc::net::recover_relic_delivery(id, steps);
    }
    if (!node_relics_) return out;
    bool carries_relic = false;
    for (const auto& slot : vehicle.crates.slots)
        if (slot && node_relics_->catalog().by_item_id(slot->variant.item_id)) carries_relic = true;
    if (!carries_relic) return out;
    const auto minimum = node_relics_->catalog().defaults().min_node_level;
    if (minimum < 0 || minimum > 6) return out;
    const auto nodes = caravan_turn_in_nodes();
    const auto destination = aoc::net::find_relic_caravan_destination(
        nodes, at, vehicle.type, static_cast<uint8_t>(minimum));
    if (!destination) {
        // Standing in a node that will not take it: the owner is told why (tell_relic_refusal, above). On its way: nothing.
        tell_relic_refusal(owner, vehicle.guid,
                           aoc::net::explain_no_relic_destination(nodes, at, vehicle.type, static_cast<uint8_t>(minimum)));
        return out;
    }
    relic_refusal_told_.erase(vehicle.guid);
    const aoc::net::CaravanPartStatLookup part_stat = [this](uint64_t item_id, uint32_t quality, uint64_t stat_id) {
        return caravan_part_stat(item_id, quality, stat_id);
    };
    aoc::storage::pg::StabledVehicleStore cargo_store(config_.require_database(), part_stat);
    aoc::net::NodeRelicDelivery delivery(
        *node_relics_,
        [&](const aoc::world::NodeRelicSnapshot& candidate, const aoc::net::NodeRelicDelivery::Request& request,
            aoc::net::CrateStore& after) {
            return node_relic_store_.transfer_from_caravan(
                candidate, request.owner, request.vehicle, request.slot, request.expected, after, {}, part_stat);
        },
        [&](const std::string& owner_id, const std::string& vehicle_id) {
            return cargo_store.load_crates(owner_id, vehicle_id);
        });
    bool attempted = false;
    // Every offered identity comes from the wagon's store. The store checks
    // that exact current row under lock and preserves all other cargo.
    for (size_t slot = 0; slot < vehicle.crates.slots.size(); ++slot) {
        const auto& crate = vehicle.crates.slots[slot];
        if (!crate || !node_relics_->catalog().by_item_id(crate->variant.item_id)) continue;
        const auto result = delivery.deposit({static_cast<int64_t>(destination->node), id, vehicle.guid,
                                              slot, *crate, "Delivered by caravan"});
        attempted = attempted || result.attempted;
        out.done = out.done || result.committed;
        out.unresolved = result.unresolved;
        if (result.after) {
            out.store = *result.after;
            stored_.adopt_vehicle_crates(id, vehicle.guid, *result.after);
        }
        if (!result.committed) {
            out.why = result.error;
            if (result.unresolved) stored_.mark_vehicle_crates_unread(id);
            break;
        }
        const auto* definition = node_relics_->catalog().by_item_id(crate->variant.item_id);
        for (auto& [key, cs] : clients_) {
            const auto played = aoc::protocol::emit::CharacterGuidCodec::parse(cs.char_id);
            if (played && *played == owner)
                send_chat_line(cs, cs.addr, key, fmt::format("Delivered {} to {}'s Reliquary",
                    item_display_name(definition->item_id), city_node_catalog().label(destination->node)));
        }
    }
    if (attempted && node_relics_->available()) notify_node_relics_changed(destination->node);
    return out;
    } catch (const std::exception& error) {
        out.store.reset();
        out.recovered_vehicles.reset();
        out.unresolved = true;
        out.why = error.what();
        if (!id.empty()) stored_.mark_vehicle_crates_unread(id);
        return out;
    }
}

std::optional<aoc::items::InventorySnapshot> GameServer::reconcile_relic_inventory(
    ClientState& cs, const std::string& client_key, const aoc::world::CharacterSnapshot& state) {
    cs.equipment_restore_sent = false;
    try {
        postgres_inventory().resync(state.identity.id);
        auto fresh = inventory_repository().load(state.identity.id);
        if (fresh) {
            aoc::net::world_state::CharacterEquipmentSync{character_states_, &equipment_service()}.apply(state.identity.id, *fresh);
            sync_trader_sell_crate(cs, client_key, trader_back_of(*fresh));
        }
        return fresh;
    } catch (const std::exception& ex) {
        spdlog::warn("[NodeRelics] inventory reconciliation for {} could not be read: {}", state.identity.name, ex.what());
        return std::nullopt;
    }
}

void GameServer::notify_node_relics_changed(int64_t node) {
    node_levels_.push_summary(node, "");
    if (plot_actors_) {
        for (auto& [key, cs] : clients_) {
            (void)key;
            plot_actors_->refresh_node_stations(cs, node);
        }
    }
    if (mayor_node_boons_) mayor_node_boons_->tick();
}

namespace {
std::string humanize_zone_record_name(std::string raw) {
    if (raw.empty()) return {};
    if (const auto pos = raw.rfind('_'); pos != std::string::npos && pos + 1 < raw.size()) {
        raw = raw.substr(pos + 1);
    }
    std::string spaced;
    spaced.reserve(raw.size() + 8);
    for (size_t i = 0; i < raw.size(); ++i) {
        const char ch = raw[i];
        if (i > 0 && std::isupper(static_cast<unsigned char>(ch)) &&
            std::islower(static_cast<unsigned char>(raw[i - 1]))) {
            spaced.push_back(' ');
        }
        spaced.push_back(ch);
    }
    return spaced;
}
}  // namespace

GameServer::ResolvedRelicZone GameServer::resolve_relic_zone(
    double x_cm, double y_cm, double z_cm,
    std::optional<aoc::items::CreatureZone> known_zone) {
    ResolvedRelicZone out;
    const auto zone = known_zone ? *known_zone : creature_loot().zone_at(x_cm, y_cm, z_cm);
    out.zoi_id = zone.zoi_id;
    out.poi_id = zone.poi_id;
    if (war_zoi_nodes_.empty()) {
        const auto zois_path = config_.design_directory / "zois.json";
        if (std::filesystem::exists(zois_path)) {
            war_zoi_nodes_ = aoc::wars::load_zoi_nodes(zois_path);
        }
    }
    std::string zoi_label;
    if (out.zoi_id != 0) {
        if (const auto it = war_zoi_nodes_.find(out.zoi_id); it != war_zoi_nodes_.end()) {
            if (const auto* record = city_node_catalog().record(it->second)) zoi_label = record->label();
        }
        if (zoi_label.empty() && zone.zoi) zoi_label = humanize_zone_record_name(zone.zoi->name);
    } else {
        // Fallback when creature-zones.json has no voxel painted at the exact point: pick the nearest
        // Verra_World_Master settlement that owns a ZOI so client toast RPCs 276/277 still receive a valid ZOIRecordId.
        double best_d2 = std::numeric_limits<double>::infinity();
        int64_t best_node = 0;
        for (const auto key : city_node_catalog().keys_on_map(aoc::net::world_state::NodeLevelService::kMap)) {
            const auto* record = city_node_catalog().record(key);
            if (!record || !record->settlement()) continue;
            const double dx = x_cm - record->location[0];
            const double dy = y_cm - record->location[1];
            const double d2 = dx * dx + dy * dy;
            if (d2 < best_d2) {
                best_d2 = d2;
                best_node = key;
            }
        }
        if (best_node != 0) {
            if (const auto* record = city_node_catalog().record(best_node)) zoi_label = record->label();
            for (const auto& [zoi, node] : war_zoi_nodes_) {
                if (node == best_node) {
                    out.zoi_id = zoi;
                    break;
                }
            }
        }
    }
    const std::string poi_label = zone.poi ? humanize_zone_record_name(zone.poi->name) : std::string{};
    if (!poi_label.empty() && !zoi_label.empty() && poi_label != zoi_label) {
        out.label = poi_label + " (" + zoi_label + ")";
    } else if (!poi_label.empty()) {
        out.label = poi_label;
    } else {
        out.label = zoi_label;
    }
    return out;
}

bool GameServer::start_relic_world_rally(const aoc::world::NodeRelicDef& relic, uint32_t quality,
                                         double x_cm, double y_cm, double z_cm, double yaw_deg,
                                         const std::string& source_label,
                                         std::optional<aoc::items::CreatureZone> known_zone) {
    if (!relic.relic_id || !relic.item_id) return false;
    double spawn_z = z_cm;
    if (const auto floor = aoc::world::crate_floor_z(
            z_cm, aoc::world::kMuleCrateSameFloorCm, terrain().ground(x_cm, y_cm), structure_floors(x_cm, y_cm))) {
        spawn_z = *floor + aoc::world::TerrainHeights::kCapsuleMiddleAboveGroundCm;
    }
    const auto resolved = resolve_relic_zone(x_cm, y_cm, spawn_z, std::move(known_zone));
    aoc::net::PendingRelicSpawn pending;
    pending.relic_id = relic.relic_id;
    pending.item_id = relic.item_id;
    pending.quality = std::max(1u, quality);
    pending.relic_name = relic.name;
    pending.display_name = !relic.display_name.empty() ? relic.display_name : item_display_name(relic.item_id);
    pending.x_cm = x_cm;
    pending.y_cm = y_cm;
    pending.z_cm = spawn_z;
    pending.yaw_deg = yaw_deg;
    pending.zoi_id = resolved.zoi_id;
    pending.poi_id = resolved.poi_id;
    pending.zone_label = resolved.label;
    pending.source_label = source_label;
    pending.start_sync_seconds = synchronized_seconds();
    const auto& started = relic_world_spawns_.start_rally(std::move(pending), std::chrono::steady_clock::now());
    spdlog::info("[NodeRelics] Relic rally started (#{}): {} ({:#x}, item {:#x}) at ({:.1f}, {:.1f}, {:.1f}) in '{}' from '{}'; spawns in {} s",
                 started.id, started.display_name, started.relic_id, started.item_id,
                 started.x_cm, started.y_cm, started.z_cm, started.zone_label, started.source_label,
                 relic_world_spawns_.rules().rally_seconds);
    dynamic_event_sync_global();
    broadcast_relic_discovered(started);
    return true;
}

void GameServer::broadcast_relic_system_chat(const std::string& text) {
    for (auto& [key, cs] : clients_) {
        if (cs.phase < ClientState::CONNECTED || !cs.world_bootstrap_complete || cs.bot) continue;
        send_chat_line(cs, cs.addr, key, text, aoc::protocol::emit::ChatCategory::SysBroadcast);
    }
}

void GameServer::broadcast_relic_discovered(const aoc::net::PendingRelicSpawn& spawn) {
    const std::string title = aoc::net::RelicWorldSpawns::event_title(
        spawn.display_name.empty() ? spawn.relic_name : spawn.display_name);
    const std::string where = spawn.zone_label.empty() ? std::string{} : " near " + spawn.zone_label;
    const auto secs = relic_world_spawns_.rules().rally_seconds;
    const std::string wait = secs <= 0 ? std::string("momentarily")
                           : (secs % 60 == 0) ? fmt::format("in {} minute(s)", secs / 60)
                                              : fmt::format("in {} second(s)", secs);
    const std::string line = fmt::format("{} has been found{}! It will spawn {}.", title, where, wait);
    for (auto& [key, cs] : clients_) {
        if (cs.phase < ClientState::CONNECTED || !cs.world_bootstrap_complete || cs.bot) continue;
        send_gm_callout(cs, key, line);
    }
    broadcast_relic_system_chat(line);
}

void GameServer::broadcast_relic_spawned(const aoc::net::GroundRelicCrate& crate) {
    namespace emit = aoc::protocol::emit;
    const auto payload = emit::RelicToastCodec::encode({
        static_cast<int64_t>(crate.zoi_id),
        static_cast<int64_t>(crate.poi_id),
        static_cast<int64_t>(crate.relic_id),
    });
    for (auto& [key, cs] : clients_) {
        if (cs.phase < ClientState::CONNECTED || !cs.world_bootstrap_complete || cs.bot) continue;
        send_controller_rpc(cs, cs.addr, key, emit::RelicToastCodec::kClientShowRelicSpawnToastField, payload);
    }
    const std::string title = aoc::net::RelicWorldSpawns::event_title(
        crate.display_name.empty() ? crate.relic_name : crate.display_name);
    const std::string where = crate.zone_label.empty() ? std::string{} : " near " + crate.zone_label;
    broadcast_relic_system_chat(
        fmt::format("{} has spawned{}! Bring a caravan to collect it.", title, where));
}

void GameServer::broadcast_relic_picked_up_by_caravan(const aoc::net::GroundRelicCrate& crate) {
    namespace emit = aoc::protocol::emit;
    const auto payload = emit::RelicToastCodec::encode({
        static_cast<int64_t>(crate.zoi_id),
        static_cast<int64_t>(crate.poi_id),
        static_cast<int64_t>(crate.relic_id),
    });
    for (auto& [key, cs] : clients_) {
        if (cs.phase < ClientState::CONNECTED || !cs.world_bootstrap_complete || cs.bot) continue;
        send_controller_rpc(cs, cs.addr, key, emit::RelicToastCodec::kClientShowRelicPickedUpByCaravanToastField, payload);
    }
    const std::string title = aoc::net::RelicWorldSpawns::event_title(
        crate.display_name.empty() ? crate.relic_name : crate.display_name);
    const std::string where = crate.zone_label.empty() ? std::string{} : " near " + crate.zone_label;
    broadcast_relic_system_chat(
        fmt::format("{} has been loaded onto a caravan{}!", title, where));
}

void GameServer::handle_relic_rpc(ClientState& cs, const sockaddr_in& addr, const std::string& client_key,
                                  uint32_t field, const uint8_t* data, size_t data_len, size_t pos, uint64_t payload_bits) {
    using Codec = aoc::protocol::emit::NodeSummaryCodec;
    if (!node_relics_) {
        log_unhandled_rpc(cs, client_key, 3, field, data, data_len, pos, payload_bits);
        return;
    }
    const auto state = character_states_.snapshot(client_key);
    const size_t bit_end = pos + static_cast<size_t>(payload_bits);
    if (field == Codec::kTakeNodeRelicActionField) {
        const auto req = Codec::decode_take_node_relic_action(data, bit_end, pos);
        if (!req) {
            log_unhandled_rpc(cs, client_key, 3, field, data, data_len, pos, payload_bits);
            return;
        }
        const auto mayor = stored_.node_roles(cs.char_id).mayor;
        const bool is_gm = state && state->identity.game_master;
        if (!state || cs.char_id.empty() || (mayor != req->node_id && !is_gm)) {
            spdlog::warn("[NodeRelics] {} refused ServerTakeNodeRelicAction on {:#x} (mayor of {:#x})",
                         client_key, req->node_id, mayor);
            return;
        }
        std::string err;
        if (!node_relics_->take_node_relic_action(
                req->node_id, req->relic_guid_a, req->relic_guid_b, req->relic_guid_c, req->relic_guid_d,
                req->slot, node_levels_.level_if_loaded(req->node_id),
                node_has_construction_house_relic_slot(req->node_id), &err)) {
            spdlog::info("[NodeRelics] {} ServerTakeNodeRelicAction on {:#x} slot {} refused: {}",
                         client_key, req->node_id, req->slot, err);
            return;
        }
        spdlog::info("[NodeRelics] {} ServerTakeNodeRelicAction on {:#x} slot {}", client_key, req->node_id, req->slot);
        notify_node_relics_changed(req->node_id);
        return;
    }
    const auto rpc_name = aoc::net::rpc::NetFunctionTable::describe(field);
    if (!state || !state->identity.game_master) {
        spdlog::warn("[GM] {} from {} refused: not a game master", rpc_name, client_key);
        return;
    }
    if (!development_account_gm(cs) && !gm_permissions_.rpc_allowed(cs.account, field)) {
        spdlog::warn("[GM] {} from {} denied: missing permission", rpc_name, aoc::anticheat::escape_log_text(state->identity.name));
        send_chat_line(cs, addr, client_key, "Your account does not have permission for that GM command");
        return;
    }
    if (field == Codec::kGMAddActiveRelicSlotsField) {
        const auto req = Codec::decode_gm_add_active_relic_slots(data, bit_end, pos);
        if (!req) return;
        std::string err;
        if (!node_relics_->add_active_relic_slots(req->node_id, req->amount, &err)) {
            send_chat_line(cs, addr, client_key, "Could not add relic slots: " + err);
            return;
        }
        notify_node_relics_changed(req->node_id);
        send_chat_line(cs, addr, client_key, fmt::format("Added {} active relic slot(s) to {:#x}", req->amount, req->node_id));
    } else if (field == Codec::kGMGiveNodeARelicField) {
        const auto req = Codec::decode_gm_give_node_a_relic(data, bit_end, pos);
        if (!req) return;
        std::string err;
        const auto given = node_relics_->give_node_relic(req->node_id, static_cast<uint64_t>(req->item_record_id),
                                                       req->force, state->identity.name, {}, &err);
        if (!given) {
            send_chat_line(cs, addr, client_key, fmt::format("Could not give relic {:#x} to {:#x}: {}", req->item_record_id, req->node_id, err));
            return;
        }
        notify_node_relics_changed(req->node_id);
        send_chat_line(cs, addr, client_key, fmt::format("Gave relic {:#x} to {:#x}", given->relic_record_id, req->node_id));
    } else if (field == Codec::kGMRemoveAllRelicsField) {
        const auto node = Codec::requested_node(data, bit_end, pos);
        if (!node) return;
        std::string err;
        const auto removed = node_relics_->remove_all_relics(*node, &err);
        if (!err.empty()) {
            send_chat_line(cs, addr, client_key, "Could not remove relics: " + err);
            return;
        }
        notify_node_relics_changed(*node);
        send_chat_line(cs, addr, client_key, fmt::format("Removed {} relic(s) from {:#x}", removed, *node));
    } else if (field == Codec::kGMRemoveRelicTypeField) {
        const auto req = Codec::decode_gm_remove_relic_type(data, bit_end, pos);
        if (!req) return;
        std::string err;
        const auto removed = node_relics_->remove_relic_type(req->node_id, static_cast<uint64_t>(req->relic_id), &err);
        if (!err.empty()) {
            send_chat_line(cs, addr, client_key, "Could not remove relics: " + err);
            return;
        }
        notify_node_relics_changed(req->node_id);
        send_chat_line(cs, addr, client_key, fmt::format("Removed {} relic(s) of {:#x} from {:#x}", removed, req->relic_id, req->node_id));
    } else if (field == Codec::kGMRequestSpawnRelicOrCrateField) {
        const auto item_id = Codec::requested_node(data, bit_end, pos);
        if (!item_id) return;
        const auto err = give_story_crate(cs, client_key, *state, static_cast<uint64_t>(*item_id), 1, 1, {aoc::storage::pg::ItemReason::GmGive, state->identity.id});
        if (!err.empty()) send_chat_line(cs, addr, client_key, err);
        else send_chat_line(cs, addr, client_key, fmt::format("Spawned {} onto your back", item_display_name(static_cast<uint64_t>(*item_id))));
    }
}

void GameServer::NodeLevelRelay::level_changed(int64_t node_guid, uint8_t new_level) {
    if (server.mayor_elections_) server.mayor_elections_->level_changed(node_guid, new_level);  // Village opens one
    if (server.node_layouts_) server.node_layouts_->level_changed(node_guid, new_level);
    if (server.plot_actors_) server.plot_actors_->node_changed(node_guid);
    // After the plot actors, as NodePlots' subscription: a level that changes stands the node's plots again, and the Marketplace asks them.
    if (server.marketplace_) server.marketplace_->node_changed(node_guid);
    server.node_foliage_level_changed(node_guid, new_level);
    // Its roads take the new level's appearance, and a mount on one its buff, at once (docs/mounts.md "Roads").
    server.roads_level_changed(node_guid, new_level);
    if (server.gatherable_spawn_runtime_)
        server.gatherable_spawn_runtime_->service().node_level_changed(node_guid, new_level);
}

std::string GameServer::NodeLevelRelay::settlement_note(int64_t node_guid) {
    const auto showing = server.node_layouts_ ? server.node_layouts_->showing(node_guid) : std::nullopt;
    if (!showing) return {};
    // A starting area or outpost: the level is real (the map, the settlement window, idx 26/28/29), the world does not
    // change -- test_node_layout_catalog, "no settlement at any level".
    if (!showing->ever) return " (no settlement at any level here: the world does not change)";
    return fmt::format(" ({} piece{} in the world, seen within {} m of the node)", showing->pieces,
                       showing->pieces == 1 ? "" : "s",
                       static_cast<int>(aoc::net::NodeLayoutReplicators::kNetCullDistanceCm / 100.0));
}

// The node's LISTED and EXPIRED marketplace listings (migration 200's node.marketplace_nodes: one read on a pooled session, a node it
// does not name has none), for the guard on `!nodelevel <node> 0` (NodeLevelService::level, a server choice of 2026-11-18: "Refuse unless
// forced", a fall that would touch the listings). Only where a fall does touch them: with AOC_MARKETPLACE=off no Marketplace runs, and with the mail
// off it does nothing at a fall (Marketplace::acts_on_fall), so the listings stay in their table as they were and nothing is refused, as before
// the guard; that answer is 0 and the database is not read. nullopt when the database cannot answer: the guard refuses then too. Called under
// client_mu_ by a typed or inbox `!nodelevel`, once per node it asks about.
std::optional<size_t> GameServer::NodeLevelRelay::market_listings_at(int64_t node) {
    if (!server.marketplace_ || !server.marketplace_->acts_on_fall()) return size_t{0};
    try {
        auto session = server.config_.require_database().session();
        for (const auto& [at, count] : aoc::storage::pg::MarketplaceStore::listing_nodes(session))
            if (at == node) return static_cast<size_t>(count);
        return size_t{0};
    } catch (const std::exception& ex) {
        spdlog::warn("[Nodes] The marketplace listings at node {:#x} could not be counted ({}); a fall to Wilderness is refused unless forced",
                     static_cast<uint64_t>(node), ex.what());
        return std::nullopt;
    }
}

std::vector<aoc::net::ConnectionRef> GameServer::FreeholdRelay::connections() {
    std::vector<aoc::net::ConnectionRef> out;
    for (auto& [key, cs] : server.clients_) out.push_back({key, &cs});
    return out;
}

bool GameServer::FreeholdRelay::send_game_state_blocks(ClientState& cs, const sockaddr_in& addr, const std::string& client_key,
                                                       const aoc::protocol::emit::BunchWriter& blocks) {
    return server.send_reliable_blocks(cs, addr, client_key, kGameStateChannel, blocks);
}

aoc::freeholds::FreeholdCharacter GameServer::FreeholdRelay::describe(const std::string& client_key,
                                                                      const aoc::world::CharacterSnapshot& state) {
    aoc::freeholds::FreeholdCharacter who;
    who.id = state.identity.id;
    who.name = state.identity.name;
    who.level = state.identity.level;
    who.game_master = state.identity.game_master;
    if (const auto* cs = server.clients_.find(client_key)) who.position = cs->position_current;
    // No copper until the wallet was read this session: a price set against a purse that failed to load would be set against
    // nothing (CharacterPersistence::wallet_restored).
    if (server.stored_.wallet_restored(who.id)) {
        const auto held = state.currencies.find(server.copper_currency());
        who.copper = held == state.currencies.end() ? int64_t{0} : static_cast<int64_t>(held->second);
    }
    return who;
}

std::optional<aoc::freeholds::FreeholdCharacter> GameServer::FreeholdRelay::character(const std::string& client_key) {
    const auto state = server.character_states_.snapshot(client_key);
    if (!state) return std::nullopt;
    return describe(client_key, *state);
}

std::optional<aoc::freeholds::FreeholdCharacter> GameServer::FreeholdRelay::online_character(const std::string& name) {
    for (const auto& [client_key, cs] : server.clients_) {
        const auto state = server.character_states_.snapshot(client_key);
        if (state && aoc::stats::ci_equals(state->identity.name, name)) return describe(client_key, *state);
    }
    return std::nullopt;
}

std::optional<uint8_t> GameServer::FreeholdRelay::node_level_at(double x, double y, double z) {
    // A spot in no zone, or in one no node owns, is in no node: Wilderness, 0, which the service refuses like any level below
    // Village (the dialogue's Wilderness case). A node's level is only known once NodeLevelService has loaded the table
    // (levels_loaded; level_if_loaded would answer Wilderness for every node before that): nullopt, and the service refuses
    // with a reason of its own rather than as "below Village".
    const auto node = server.zone_node_at(x, y, z);
    if (!node) return uint8_t{0};
    if (!server.node_levels_.levels_loaded()) return std::nullopt;
    return server.node_levels_.level_if_loaded(static_cast<int64_t>(node));
}

std::optional<aoc::freeholds::FreeholdPrice> GameServer::FreeholdRelay::purchase_price() {
    // Freehold_PurchaseCost is the equation "100" (design/stat-equations.json:936-938; docs/freeholds.md "Price"). All 244
    // estates cost it once, in Gold. The number goes on as it was read: FreeholdService decides whether it can be a price and turns
    // it into copper. An equation that is missing or is no plain number gives none, and the purchase is refused then.
    constexpr std::string_view kEquation = "Freehold_PurchaseCost";
    server.ensure_stat_design();
    const auto* equation = server.stat_design_ ? server.stat_design_->equation_named(kEquation) : nullptr;
    if (!equation) return std::nullopt;
    const auto gold = aoc::stats::literal_bound(equation->equation);
    if (!gold) return std::nullopt;
    aoc::freeholds::FreeholdPrice price;
    price.currency = server.copper_currency();
    price.gold = *gold;
    return price;
}

void GameServer::FreeholdRelay::adopt_balance(const std::string& client_key, uint64_t currency, int64_t balance) {
    // As GuildBankRelay::transfer does after its commit: the purse takes the stored balance, then the wallet goes out.
    const auto state = server.character_states_.snapshot(client_key);
    auto* cs = server.clients_.find(client_key);
    if (!state || !cs) return;
    server.stored_.apply_adjusted(state->identity.id, currency, balance);
    if (const auto now = server.character_states_.snapshot(client_key)) server.replicate_wallet(*cs, cs->addr, client_key, *now);
}

void GameServer::FreeholdRelay::reread_wallet(const std::string& client_key) {
    const auto state = server.character_states_.snapshot(client_key);
    auto* cs = server.clients_.find(client_key);
    if (state && cs) server.reread_purse(*cs, client_key, *state);
}

std::optional<double> GameServer::FreeholdRelay::standing_z_at(double x, double y) {
    // The landscape's own ground under (x, y) -- the lookup a GM spawn stands on (gm_spawn_height_cm, npc_movement.inl) -- and a
    // character's z is the middle of its capsule, TerrainHeights::kCapsuleMiddleAboveGroundCm over that ground (world/
    // terrain_heights.h; !gatherable and !kraken take the same figure off a player's z to find the ground). That is the z a
    // character standing there has, and the one `here` and `buy` judge an estate's box at; the clearance `!freehold tp` puts on
    // top of it, so that a rock or a structure the heights file does not know cannot hold the character, is the service's
    // (FreeholdService::kLandingClearanceCm). No ground under (x, y) -- off the landscape, or no heights file -- is not known:
    // nullopt, and the service puts the character just under the top of the estate's box.
    const auto ground = server.terrain().ground(x, y);
    if (!ground) return std::nullopt;
    return *ground + aoc::world::TerrainHeights::kCapsuleMiddleAboveGroundCm;
}

bool GameServer::FreeholdRelay::open_purchase_dialogue(const std::string& client_key,
                                                       const aoc::protocol::emit::FIntrepidNetworkGUID& well_actor,
                                                       int32_t top_choice, const std::string& estate_name) {
    using aoc::freeholds::FreeholdPurchaseDialogue;
    auto* cs = server.clients_.find(client_key);
    if (!cs) return false;
    // The node the TOP's choice leads to (the TOP itself is never walked: FreeholdPurchaseDialogue). The window opens on it as an
    // NPC's dialogue does, the well as its speaker and the dialogue's own reach (open_npc_dialogue's start node). A catalog written
    // before the dialogue was listed has no such node: nothing opens, and the service tells the player in a callout.
    const auto node = FreeholdPurchaseDialogue::node_after(server.dialogue_catalog(), top_choice);
    if (!node) {
        spdlog::warn("[Freeholds] design/dialogues.json lacks the freehold dialogue (zLegacy_Freehold_Purchase_Dialog, choice {} of "
                     "its TOP); no purchase window opens", top_choice);
        return false;
    }
    const auto state = server.character_states_.snapshot(client_key);
    const std::string who = state ? state->identity.name : client_key;
    return server.open_npc_dialogue(*cs, client_key, who, well_actor, estate_name + " well", FreeholdPurchaseDialogue::kRoot, "",
                                    FreeholdPurchaseDialogue::kWellReachCm, 0, *node);
}

bool GameServer::FreeholdRelay::callout(const std::string& client_key, const std::string& text) {
    // How the Caravan Master's refusals are told (caravan_master_callout): the controller's callout queue, there being no known wire
    // form for EFreeholdPurchaseErrorType.
    auto* cs = server.clients_.find(client_key);
    return cs && server.send_trade_callout(*cs, client_key, text);
}

uint64_t GameServer::FreeholdRelay::node_at(double x, double y, double z) {
    // The lookup node_level_at makes, the node and not its level: the story catalog's node for the zone under the spot, 0 where the
    // zone maps are not loaded, no zone is painted there or no node owns the zone.
    return server.zone_node_at(x, y, z);
}

bool GameServer::FreeholdRelay::open_storage(const std::string& client_key, const aoc::protocol::emit::WarehouseId& id,
                                             int64_t gate_node, const aoc::protocol::emit::FIntrepidNetworkGUID& chest_actor) {
    return server.freehold_open_storage(client_key, id, gate_node, chest_actor);
}

bool GameServer::FreeholdRelay::put_effect(const std::string& client_key, uint64_t effect_id) {
    // The way the engine puts its other self-effects on a caster by id (EffectEngine::put_on_caster, as the consumables do): on the
    // character's own actor, the effect belonging to no ability, and with no duration given, so that the record's own stands.
    const auto now = std::chrono::steady_clock::now();
    return server.effects().put_on_caster(client_key, server.character_actor(client_key), 0, effect_id, "", now);
}

std::vector<std::string> GameServer::FreeholdRelay::upkeep_command(const aoc::net::ChatCommandInvocation& in) {
    return server.handle_freehold_upkeep_command(in);
}

const aoc::freeholds::FreeholdEstateCatalog& GameServer::FreeholdUpkeepRelay::estates() {
    return server.freehold_relay_.estates();
}

double GameServer::FreeholdUpkeepRelay::live_rate_factor() {
    return aoc::live_rates::factor(aoc::live_rates::Rate::FreeholdUpkeep);
}

uint64_t GameServer::FreeholdUpkeepRelay::gold_currency() {
    return server.copper_currency();
}

int64_t GameServer::FreeholdUpkeepRelay::now_seconds() {
    return std::chrono::duration_cast<std::chrono::seconds>(
               std::chrono::system_clock::now().time_since_epoch()).count();
}

int64_t GameServer::FreeholdUpkeepRelay::now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch()).count();
}

double GameServer::FreeholdUpkeepRelay::steady_seconds() {
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

void GameServer::FreeholdUpkeepRelay::adopt_balance(const std::string& character_id, uint64_t currency, int64_t balance) {
    for (auto& [client_key, cs] : server.clients_) {
        const auto state = server.character_states_.snapshot(client_key);
        if (!state || state->identity.id != character_id) continue;
        server.stored_.apply_adjusted(character_id, currency, balance);
        if (const auto now = server.character_states_.snapshot(client_key))
            server.replicate_wallet(cs, cs.addr, client_key, *now);
        break;
    }
}

bool GameServer::FreeholdUpkeepRelay::send_mail(const std::string& character_id, const std::string& title,
                                                const std::string& body) {
    return server.mail_deliver(GameServer::system_mail(character_id, title, body, now_ms()));
}

void GameServer::FreeholdUpkeepRelay::notify_mail_delivered(const std::string& character_id) {
    if (server.mail_) server.mail_->delivered(character_id);
}

void GameServer::FreeholdUpkeepRelay::on_evicted(int64_t estate_id, const std::string& owner_character,
                                                 const std::string& estate_name, int32_t items_returned) {
    server.freeholds_.evicted(estate_id);
    for (auto& [client_key, cs] : server.clients_) {
        const auto state = server.character_states_.snapshot(client_key);
        if (!state || state->identity.id != owner_character) continue;
        if (auto* wh = server.warehouse()) wh->on_close(client_key);
        const std::string text = items_returned > 0
            ? fmt::format("Your freehold {} was evicted for unpaid upkeep. {} chest item(s) were returned via mail.",
                          estate_name, items_returned)
            : fmt::format("Your freehold {} was evicted for unpaid upkeep.", estate_name);
        server.send_trade_callout(cs, client_key, text);
        break;
    }
}

std::vector<std::string> GameServer::handle_freehold_upkeep_command(const aoc::net::ChatCommandInvocation& in) {
    if (!freehold_upkeep_) return {"Freehold upkeep is not initialized in this server mode."};
    const std::string sub = in.size() < 2 ? std::string("status") : aoc::world::fold_name(in.arguments[1]);
    if (sub == "status") {
        return freehold_upkeep_->status_lines(in.size() >= 3 ? in.join(2) : std::string());
    }
    if (sub == "tick") {
        const auto summary = freehold_upkeep_->tick(true);
        if (!summary) return {"Freehold upkeep tick did not run."};
        return {"Freehold upkeep tick: " + aoc::freeholds::FreeholdUpkeep::format_summary(*summary)};
    }
    if (sub == "set") {
        if (in.size() < 4 || in.size() > 5) {
            return {"Usage: !freehold upkeep set <estate> <hours> [grace_hours]"};
        }
        const auto due_hours = in.decimal(3);
        if (!due_hours) return {"Usage: !freehold upkeep set <estate> <hours> [grace_hours]"};
        std::optional<double> grace_hours;
        if (in.size() == 5) {
            grace_hours = in.decimal(4);
            if (!grace_hours) return {"Usage: !freehold upkeep set <estate> <hours> [grace_hours]"};
        }
        return {freehold_upkeep_->set_due_hours(in.arguments[2], *due_hours, grace_hours)};
    }
    return {"Usage: !freehold upkeep [status [text] | tick | set <estate> <hours> [grace_hours]]"};
}

// ---- the freehold buildings' relay ---------------------------------------------------------------------------------------
// FreeholdBuildings (features/freeholds/net/freehold_buildings.h) decides what stands; these are its ten asks of the server. Six
// are the channel pool, the open sequence, the sends, the reclaim and the NetGUID blocks, forwards of the kind MeshActorRelay and
// CaravanRelay make; four are this relay's own, which are not a population user's.

const aoc::freeholds::FreeholdEstateCatalog& GameServer::FreeholdBuildingRelay::estates() {
    // The catalog FreeholdService reads, through the same lookup: one place decides where design/freehold-estates.json is found.
    return server.freehold_relay_.estates();
}

bool GameServer::FreeholdBuildingRelay::owned(int64_t estate) {
    // The owners FreeholdService caches, and never the store: the buildings ask it for every estate in view on every tick. It is
    // false until the owners are loaded, which is also what the map a connection is sent before then shows.
    return server.freeholds_.owned(estate);
}

std::optional<aoc::freeholds::FreeholdWellInputs> GameServer::FreeholdBuildingRelay::well_inputs() {
    // The two values the quest objects fill a well with: the class default IC's one input and the family's class checksum
    // (FreeholdOpenCodec::well_open). A catalog nobody filled -- QuestObjectCatalog::load gives an empty one when there is no
    // design/quest-objects.json -- has zero for both, and a well opened with them would carry a zero input and a zero checksum:
    // then there is none to give, and no well is opened. quest_object_catalog() reads the file on first use, as the population
    // load and initialize_quest_objects do.
    const auto& quest_objects = server.quest_object_catalog();
    if (quest_objects.default_pid() == 0 || quest_objects.class_checksum() == 0) return std::nullopt;
    aoc::freeholds::FreeholdWellInputs inputs;
    inputs.pid = quest_objects.default_pid();
    inputs.class_checksum = quest_objects.class_checksum();
    return inputs;
}

std::optional<std::array<uint32_t, 4>> GameServer::FreeholdBuildingRelay::viewer(const std::string& client_key) {
    // The character's id read as the FGuid it is, the words the quest objects write their visibility maps for (tick_quest_objects);
    // none for a connection that plays no character or whose id is no guid.
    const auto state = server.character_states_.snapshot(client_key);
    if (!state) return std::nullopt;
    return aoc::protocol::emit::CharacterGuidCodec::parse(state->identity.id);
}

uint32_t GameServer::FreeholdBuildingRelay::acquire_channel(ClientState& cs, uint64_t actor) {
    return server.acquire_channel(cs, actor);
}

uint32_t GameServer::FreeholdBuildingRelay::open_sequence(ClientState& cs, uint32_t channel) {
    bool reopen = false;
    return server.next_open_sequence(cs, channel, reopen);
}

bool GameServer::FreeholdBuildingRelay::deliver(ClientState& cs, const std::string& client_key, uint32_t channel,
                                                aoc::net::PopulationDelivery& delivery) {
    return server.deliver_population_view(cs, client_key, delivery, channel);
}

bool GameServer::FreeholdBuildingRelay::close_and_release(ClientState& cs, const std::string& client_key, uint32_t channel,
                                                          uint64_t actor) {
    return server.close_or_abandon_population_channel(cs, client_key, channel, actor);
}

void GameServer::FreeholdBuildingRelay::reclaim_channels(ClientState& cs) {
    server.reclaim_channels(cs);
}

aoc::protocol::PlayerNetGuidBlock GameServer::FreeholdBuildingRelay::allocate_block(const std::string& key) {
    return server.allocate_player_block(key);
}

std::optional<aoc::storage::pg::NodeRoles> GameServer::CitizenshipRelay::store_roles_with_vouchers(
        const std::string& key, int64_t join_node, int32_t count,
        const std::function<aoc::storage::pg::NodeRoles(int64_t)>& build) {
    return server.citizenship_store_roles_with_vouchers(key, join_node, count, build);
}

bool GameServer::CitizenshipRelay::send_controller_rpc(const std::string& key, uint32_t field_index,
                         const aoc::protocol::emit::BunchWriter& parameters) {
    return server.citizenship_send_rpc(key, field_index, parameters);
}

std::optional<aoc::enchanting::EnchantingInventory> GameServer::EnchantingRelay::inventory_snapshot(const std::string& key) {
    const auto state = server.character_states_.snapshot(key);
    if (!state) return std::nullopt;
    const auto held = server.inventory_repository().load(state->identity.id);
    if (!held) return std::nullopt;
    return aoc::enchanting::EnchantingInventory{*held, &server.design_catalogs().definitions};
}

std::optional<uint64_t> GameServer::EnchantingRelay::copper(const std::string& key) {
    return server.caravan_master_copper(key);
}

std::optional<aoc::enchanting::EnchantingSave> GameServer::EnchantingRelay::save(
        const std::string& key, int64_t cost, const std::string& item_id, const std::string& scroll_id,
        const std::optional<std::string>& charm_id, uint32_t new_level, bool remove_item) {
    const auto state = server.character_states_.snapshot(key);
    if (!state) return std::nullopt;
    const auto& id = state->identity.id;
    std::vector<aoc::items::InventorySession::Take> takes{{scroll_id, 1}};
    if (charm_id) takes.push_back({*charm_id, 1});
    aoc::items::EquipmentService::EnchantResult changed;
    const auto goods = [&] {
        server.postgres_inventory().with_reason({aoc::storage::pg::ItemReason::Enchant}, [&] {
            changed = server.equipment_service().enchant(id, state->identity.class_name,
                kBackpackStorage.capacity, takes, item_id, new_level, remove_item);
        });
    };
    if (cost == 0)
        server.stored_.store_with_money(server.postgres_inventory(), id,
            std::vector<aoc::net::CharacterPersistence::MoneyChange>{}, goods);
    else
        server.stored_.store_with_money(server.postgres_inventory(), id, server.copper_currency(), -cost, {aoc::storage::pg::MoneyReason::Enchant}, goods);
    aoc::net::world_state::CharacterEquipmentSync{server.character_states_, &server.equipment_service()}.apply(id, changed.inventory);
    return aoc::enchanting::EnchantingSave{std::move(changed.before), std::move(changed.inventory), changed.slot};
}

bool GameServer::EnchantingRelay::send_controller_rpc(const std::string& key, uint32_t field,
        const aoc::protocol::emit::BunchWriter& parameters) {
    auto* cs = server.clients_.find(key);
    return cs && server.send_controller_rpc(*cs, cs->addr, key, field, parameters).has_value();
}

bool GameServer::EnchantingRelay::send_stack_change(const std::string& key,
        const aoc::enchanting::EnchantingSave& saved, const std::string& instance_id) {
    auto* cs = server.clients_.find(key);
    const auto state = server.character_states_.snapshot(key);
    if (!cs || !state) return false;
    auto before = saved.before;
    auto after = saved.after;
    for (auto it = before.backpack.begin(); it != before.backpack.end(); ) {
        if (it->second.id != instance_id) it = before.backpack.erase(it);
        else ++it;
    }
    for (auto it = after.backpack.begin(); it != after.backpack.end(); ) {
        if (it->second.id != instance_id) it = after.backpack.erase(it);
        else ++it;
    }
    return server.send_consumed_storage_events(*cs, key, *state, before, after);
}

aoc::protocol::emit::ObjectReference GameServer::EnchantingRelay::backpack_reference(const std::string& key) {
    return server.boat_backpack_container(key);
}

bool GameServer::EnchantingRelay::send_purse(const std::string& key) {
    auto* cs = server.clients_.find(key);
    const auto state = server.character_states_.snapshot(key);
    return cs && state && server.replicate_wallet(*cs, cs->addr, key, *state);
}

void GameServer::EnchantingRelay::redeliver_purse_and_containers(const std::string& key) {
    auto* cs = server.clients_.find(key);
    const auto state = server.character_states_.snapshot(key);
    if (!cs || !state) return;
    server.reread_purse(*cs, key, *state);
    if (const auto now = server.character_states_.snapshot(key)) server.replicate_wallet(*cs, cs->addr, key, *now);
    cs->equipment_restore_sent = false;
}

std::optional<std::string> GameServer::WarehouseRelay::character(const std::string& key) {
    const auto id = server.warehouse_character_id(key);
    return id.empty() ? std::nullopt : std::optional(id);
}

bool GameServer::WarehouseRelay::send_controller_rpc(const std::string& key, uint32_t field, const aoc::protocol::emit::BunchWriter& p) {
    auto* cs = server.clients_.find(key);
    return cs && server.send_controller_rpc(*cs, cs->addr, key, field, p).has_value();
}

bool GameServer::WarehouseRelay::send_pawn_rpc(const std::string& key, uint32_t field, const aoc::protocol::emit::BunchWriter& p) {
    auto* cs = server.clients_.find(key);
    return cs && server.send_pawn_rpc(*cs, cs->addr, key, field, p);
}

bool GameServer::WarehouseRelay::send_payload(const std::string& key, uint64_t component,
                  const aoc::protocol::emit::PlainStorageWireState& state) {
    return server.warehouse_send_payload(key, component, state);
}

std::optional<std::string> GameServer::teleport_player(const std::string& client_key, double x, double y, double z,
                                            std::optional<double> yaw_deg) {
    auto* cs = clients_.find(client_key);
    if (!cs) return std::string("No such connection");
    return emberspring_.teleport_player(*cs, client_key, x, y, z, yaw_deg);
}

bool GameServer::cancel_teleport(const std::string& client_key) {
    auto* cs = clients_.find(client_key);
    return cs && emberspring_.cancel_teleport(*cs, client_key);
}

bool GameServer::send_move_correction(ClientState& cs, const sockaddr_in& addr, const std::string& client_key,
                          const aoc::net::EmberspringService::TeleportMoves::Answer& answer) {
    return emberspring_.send_move_correction(cs, addr, client_key, answer);
}

void GameServer::offer_respawn_choices(ClientState& cs, const sockaddr_in& addr, const std::string& client_key,
                           bool previous_choice_invalid) {
    emberspring_.offer_respawn_choices(cs, addr, client_key, previous_choice_invalid);
}

void GameServer::take_respawn_choice(ClientState& cs, const sockaddr_in& addr, const std::string& client_key,
                         uint64_t choice, const char* via) {
    emberspring_.take_respawn_choice(cs, addr, client_key, choice, via);
}

bool GameServer::respawn_at_server_pick(ClientState& cs, const sockaddr_in& addr, const std::string& client_key,
                                        const char* via) {
    const auto state = character_states_.snapshot(client_key);
    if (!state || !state->dead) return false;
    // Nothing offered for this death yet -- the client's timer can outrun a
    // lost 147, and the server's own timer needs no window at all: the offer
    // goes out now, and is what names the pick.
    if (!cs.respawn.offer(state->died_at)) offer_respawn_choices(cs, addr, client_key);
    const auto pick = cs.respawn.announced(state->died_at);
    if (!pick) return false;
    take_respawn_choice(cs, addr, client_key, pick, via);
    return cs.respawn.under_way(state->died_at, std::chrono::steady_clock::now());
}

void GameServer::handle_shrine_interact(ClientState& cs, const sockaddr_in& addr, const std::string& client_key,
                            const uint8_t* data, size_t data_len, size_t pos, uint64_t payload_bits) {
    emberspring_.handle_shrine_interact(cs, addr, client_key, data, data_len, pos, payload_bits);
}

void GameServer::handle_set_home_attunement(ClientState& cs, const sockaddr_in& addr, const std::string& client_key,
                                const uint8_t* data, size_t pos, uint64_t payload_bits) {
    emberspring_.handle_set_home_attunement(cs, addr, client_key, data, pos, payload_bits);
}

std::string GameServer::addr_key(const sockaddr_in& a) {
    // One implementation: the handshake signs its cookie over the same text (net/connection/handshake_service.h).
    char buf[24];
    return std::string(buf, aoc::net::format_endpoint(a, buf));
}

void GameServer::maybe_dispatch_nmt_to_live_world(const std::string& client_key,
                                       uint8_t nmt_type,
                                       const std::vector<uint8_t>& nmt_payload) {
    if (!live_world_) return;

    aoc::net::DispatchPacket dp;
    dp.op         = aoc::net::dispatch_op_for_nmt(nmt_type);
    dp.client_key = client_key;
    dp.payload    = nmt_payload;

    // Populate str_arg so handle_nmt_login's "empty player name" check
    // passes — the full Login URL parse lands in H.2.  For now it is the name of
    // this connection's own character (its ticket's), "unknown" without one.
    if (dp.op == aoc::net::DispatchOp::NMT_LOGIN) {
        dp.str_arg = profile_for(client_key).name;
        if (dp.str_arg.empty()) dp.str_arg = "unknown";
    }

    aoc::net::DispatchResult r = live_world_->on_packet(dp);
    if (r.accepted) {
        if (r.phase_changed) {
            spdlog::info("[H.1/dispatch] NMT {} ({}): {} -> {} for {}",
                          nmt_type, aoc::net::nmt_name(nmt_type),
                          aoc::net::to_string(r.old_phase),
                          aoc::net::to_string(r.new_phase),
                          client_key);
        } else {
            spdlog::debug("[H.1/dispatch] NMT {} ({}) accepted (no phase change) for {}",
                           nmt_type, aoc::net::nmt_name(nmt_type), client_key);
        }
    } else {
        // Rejected — most commonly "wrong phase" because of initial
        // race between legacy handshake + LiveWorld registration.
        // Log at debug to avoid log-spam once H.2 resolves this.
        spdlog::debug("[H.1/dispatch] NMT {} ({}) REJECTED for {}: {}",
                       nmt_type, aoc::net::nmt_name(nmt_type), client_key, r.error);
    }
}

#endif  // AOC_GS_IN(1)
// ---- region 2: send_channel_close .. charge_held_damage
#if AOC_GS_IN(2)

bool GameServer::send_channel_close(ClientState& cs, const sockaddr_in& addr, const std::string& client_key,
                        uint32_t channel, uint32_t reason,
                        bool paused, bool remember) {
    const auto seq = cs.last_outgoing_reliable_chseq.find(channel);
    if (seq == cs.last_outgoing_reliable_chseq.end()) return false;
    aoc::protocol::emit::BunchWriter bunch;
    // With the header's own default reason, Destroyed, as retail writes
    // for an actor put away (NpcEmitter::write_close_header); no caller
    // here has needed another yet.
    aoc::net::NpcEmitter::write_close_header(
        bunch, channel, static_cast<uint32_t>((seq->second + 1) & 1023), reason, paused);
    // The tracker mirrors the client's InReliable[channel], which survives
    // the channel it belongs to. Dropping it here made the next open
    // restart at 954 and be discarded as outdated. Only a new handshake
    // clears these, where the client's array is genuinely fresh.
    if (remember)
        return send_kept(cs, addr, client_key, channel, std::span<const aoc::protocol::emit::BunchWriter>(&bunch, 1));
    return send_bunch_packet_locked(cs, client_key, addr, bunch.data(), bunch.bit_pos()).has_value();
}

bool GameServer::send_channel_close(ClientState& cs, const sockaddr_in& addr, const std::string& client_key,
                        uint32_t channel, CloseKept kept) {
    return send_channel_close(cs, addr, client_key, channel, aoc::net::NpcEmitter::kCloseReasonDestroyed,
                              /*paused=*/false, /*remember=*/kept == CloseKept::Kept);
}

bool GameServer::close_or_abandon_population_channel(ClientState& cs, const std::string& client_key, uint32_t channel,
                                         uint64_t actor,
                                         uint32_t reason) {
    if (channel && send_channel_close(cs, cs.addr, client_key, channel, reason, /*paused=*/false,
                                      /*remember=*/true)) {
        release_channel(cs, actor);
        return true;
    }
    cs.population_channels.abandon(actor);
    return false;
}

bool GameServer::send_pawn_blocks(ClientState& cs, const sockaddr_in& addr, const std::string& client_key,
                      const aoc::protocol::emit::BunchWriter& blocks) {
    return send_reliable_blocks(cs, addr, client_key, kPawnChannel, blocks);
}

bool GameServer::send_unreliable_block(ClientState& cs, const sockaddr_in& addr, const std::string& client_key,
                           uint32_t channel, const aoc::protocol::emit::BunchWriter& body) {
    // The header and the body into a writer kept per thread, not a fresh 512-byte one: the remote players' pass sends
    // one of these per viewer and subject (docs/remote-players.md "Movement cost"). Emptied, it keeps its capacity
    // and the writes start from zeroed bytes, as a new writer's do.
    thread_local aoc::protocol::emit::BunchWriter bunch;
    aoc::protocol::emit::CharacterReplicationCodec::unreliable_bunch(bunch, channel, body);
    return send_bunch_packet_locked(cs, client_key, addr, bunch.data(), bunch.bit_pos(), /*read_back=*/false)
        .has_value();
}

void GameServer::remember_reliable(ClientState& cs, const std::string& client_key, uint16_t packet_seq,
                              uint32_t channel, const uint8_t* bits, size_t bit_count) {
    cs.reliable_resend.sent(packet_seq, aoc::net::ReliableFragment::of(channel, bits, bit_count));
    warn_forgotten_reliable(cs, client_key);
}

void GameServer::warn_forgotten_reliable(ClientState& cs, const std::string& client_key) {
    if (cs.reliable_resend.evicted().empty()) return;
    // A bot (net/test_player.h) never acknowledges anything it is sent
    // -- there is no client to do it -- so its record fills and evicts
    // like clockwork; that is expected, not a loss, and is drained
    // silently rather than warned about every ten seconds.
    if (cs.bot) { cs.reliable_resend.take_evicted(); return; }
    const auto now = std::chrono::steady_clock::now();
    if (cs.reliable_resend_warned_at != std::chrono::steady_clock::time_point{} &&
        now - cs.reliable_resend_warned_at < std::chrono::seconds(10))
        return;
    cs.reliable_resend_warned_at = now;
    const auto forgotten = cs.reliable_resend.take_evicted();
    std::string channels;
    for (const auto& [channel, count] : forgotten.channels)
        channels += fmt::format("{}ch {} x{}", channels.empty() ? "" : ", ", channel, count);
    spdlog::warn("[Net] {} reliable bunch(es) in {} packet(s) to {} were forgotten unacknowledged "
                 "({}): the resend record was full, an acknowledgement jumped too far ahead to read, "
                 "or a lost bunch could not be sent again, and a loss reported for them now stalls "
                 "their channel", forgotten.fragments, forgotten.packets, client_key, channels);
}

void GameServer::resend_lost_bunches(ClientState& cs, const sockaddr_in& addr, const std::string& client_key,
                         uint16_t previous_ack, uint16_t acked, const std::vector<uint32_t>& history) {
    const bool trace_on = aoc::net::reliable_trace::enabled();
    std::vector<std::pair<uint16_t, bool>> trace;
    auto lost = cs.reliable_resend.lost(previous_ack, acked, history, trace_on ? &trace : nullptr);
    if (trace_on)
        for (const auto& [seq, had_record] : trace)
            spdlog::info("[ReliableTrace] loss report client={} seq={} recorded={} (acked {} after {})",
                         client_key, seq, had_record, acked, previous_ack);
    // A report too far ahead to read hands nothing back and forgets the
    // record; said here, not at the next reliable send.
    warn_forgotten_reliable(cs, client_key);
    if (lost.empty()) return;
    // The loop is aoc::net::resend_lost (net/reliable_resend.h), where it
    // is tested: each bunch in a packet of its own, kept again under it;
    // markers collected, not sent; the first send that fails gives up it
    // and everything after it, forgotten unacknowledged and said so like
    // the bound's evictions -- a population index they were on is retired
    // rather than handed out again (PopulationChannelPool). Sent without
    // being read back by the chSeq scanner (`read_back`, at
    // send_bunch_packet_locked): a resend teaches the tracker nothing.
    //
    // ── Step 5 of the outgoing-burst plan — a loss report's resends
    // share packets ─────────────────────────────────────────────────
    // Every send_bunch_packet_locked call below appends to this batch
    // (cs.active_batch, game_server_send.inl) instead of framing
    // immediately. ConnectionBatchScope (net/connection/outgoing_packet.h)
    // flushes and clears it when it goes out of scope at the end of this
    // function -- GameServer only forwards, so the bookkeeping lives
    // there, not here. The caller (game_server_receive.inl) already
    // holds client_mu_ for this whole call, same as combat_loop's own
    // batch scope.
    aoc::net::ConnectionBatchScope resend_batch(cs, [this, &cs](const uint8_t* data, size_t len) {
        return send_to_client_impl(data, len, cs.addr);
    });
    const auto outcome = aoc::net::resend_lost(cs.reliable_resend, std::move(lost),
        [&](const aoc::net::ReliableFragment& fragment) -> std::optional<uint16_t> {
            const auto packet_seq = send_bunch_packet_locked(cs, client_key, addr, fragment.bits.data(),
                                                             fragment.bit_count, /*read_back=*/false);
            if (!packet_seq) return std::nullopt;
            // AOC_RELIABLE_TRACE: `read_back=false` above means the
            // scanner in send_bunch_packet_locked never sees this bunch,
            // so the ordinary "[ReliableTrace] send ..." line
            // (game_server_send.inl) is silent for every resend -- a
            // hole in the trace this server's own resends left. Reading
            // `fragment.bits` back here, the same shape the tracker's
            // scanner reads, changes nothing about what was sent; it is
            // the trace, not the send, that was missing.
            if (aoc::net::reliable_trace::enabled()) {
                const auto bunches = aoc::net::parse_outgoing_bunches(
                    fragment.bits.data(), (fragment.bit_count + 7) / 8, fragment.bit_count, 0);
                if (!bunches.empty()) {
                    const auto& b = bunches.front();
                    spdlog::info("[ReliableTrace] resend seq={} (was {}) ch={} chSeq={} bits={} "
                                 "open={} close={} partial={} t={}ms",
                                 *packet_seq, fragment.packet_seq, b.channel, b.ch_seq, b.bunch_data_bits,
                                 b.open, b.close, b.partial, aoc::net::reliable_trace::now_ms());
                }
            }
            return packet_seq;
        },
        // A bunch that cannot fit a packet by itself is a datagram the
        // client drops unread however often it goes: given up instead of
        // sent again on every report (the Aven's End trainers' opens,
        // 2026-10-01: 38,688 resends in 21 minutes, every one dropped).
        aoc::net::kMaxAppendBits);
    for (const auto& [channel, count] : outcome.undeliverable)
        spdlog::error("[Net] {} lost reliable bunch(es) on ch {} to {} are longer than one packet carries "
                      "({} bits at most): alone in a datagram past the client's {}-byte MaxPacket, which it "
                      "drops unread (AOC.log 'Received Packet with bytes > max MTU'); given up instead of "
                      "sent again, counted as forgotten (a population index is retired)",
                      count, channel, client_key, aoc::net::kMaxAppendBits, ue5::kMaxPacketBytes);
    // A spliced captured packet is kept only as a marker (send_captured_packet):
    // said, not sent again. What the client makes of the loss of one is
    // not known; this line is where it would first show.
    if (!outcome.captured.empty()) {
        std::string captured;
        for (const auto index : outcome.captured)
            captured += fmt::format("{}{}", captured.empty() ? "" : ", ", index);
        spdlog::warn("[Net] {} spliced captured packet(s) to {} reported lost (replay_idx {}); they are not "
                     "sent again -- their bunches cannot be taken apart yet", outcome.captured.size(),
                     client_key, captured);
    }
    if (outcome.failed_on)
        spdlog::warn("[Net] A lost reliable bunch on ch {} could not be sent again to {}; it and the {} after "
                     "it are given up", *outcome.failed_on, client_key, outcome.abandoned - 1);
    // The resent bunches may have made the bound forget some, and what
    // was given up is counted with the forgotten.
    warn_forgotten_reliable(cs, client_key);
    if (!outcome.bunches) return;
    // What went again, by channel, as warn_forgotten_reliable tallies it:
    // the line below is where a channel's first live resend shows (channel
    // 3's is not yet seen, docs/open-defects.md), so it names them.
    std::string channels;
    for (const auto& [channel, count] : outcome.sent)
        channels += fmt::format("{}ch {} x{}", channels.empty() ? "" : ", ", channel, count);
    spdlog::info("[Net] {} of {} reliable bunch(es) sent again to {} ({}): the client reported their packets "
                 "lost (acknowledged {} after {})", outcome.sent_count(), outcome.bunches, client_key, channels,
                 acked, previous_ack);
}

void GameServer::deliver_resource_bags(ClientState& cs, const sockaddr_in& addr, const std::string& client_key,
                           const aoc::items::InventorySnapshot& inventory, const char* tag, bool all_payloads) {
    namespace emit = aoc::protocol::emit;
    using aoc::items::EquipSlot;
    using aoc::items::resource_bag_index;
    for (const auto slot : aoc::items::kResourceBagSlots)
        if (inventory.has_resource_bag(slot) && !equipment_service().resource_bag(inventory, slot))
            spdlog::warn("[{}] Bag in slot {} of {} has no decoded grid definition; container not delivered", tag,
                         static_cast<unsigned>(slot), inventory.owner_id);
    const auto bags = equipment_service().resource_bags(inventory);
    // Every bag component carries its bag's stack modifiers so the client's
    // stack limits match the server's (items/stack_size_rule.h).
    const auto modifiers_of = [&](EquipSlot slot) {
        std::vector<emit::ResourceStorageReplicationCodec::StackModifier> modifiers;
        for (const auto& modifier : equipment_service().stack_modifiers(inventory, slot))
            modifiers.push_back({modifier.tag, modifier.multiply, modifier.value});
        return modifiers;
    };
    const auto location_of = [](EquipSlot slot) {
        return static_cast<emit::ResourceStorageReplicationCodec::Location>(
            static_cast<uint8_t>(emit::ResourceStorageReplicationCodec::Location::Resource0) + resource_bag_index(slot));
    };
    // The bag item worn in a slot now, empty for none.
    const auto worn_item = [&](EquipSlot slot) {
        const auto it = inventory.equipment.find(slot);
        return it == inventory.equipment.end() ? std::string{} : it->second.id;
    };
    // Components of bags no longer worn are destroyed on the client, so the
    // Materials tab drops them; the OwnerInfo array then lists worn bags only.
    // A bag swapped straight for another in its slot goes the same way: its
    // component was made for the old bag (grid, contents), and the new bag gets
    // a component of its own below. Kept, the client turned the slot back to
    // the old bag (player report and video, live 2026-10-12: a Simple Rucksack
    // picked over a Novice Mining Satchel only stuck after unequipping first).
    for (const auto slot : aoc::items::kResourceBagSlots) {
        const auto guid = resource_bag_storage_guid(cs, slot);
        const auto& made_for = cs.resource_bag_component_item[resource_bag_index(slot)];
        const bool same_bag = made_for.empty() || made_for == worn_item(slot);
        if (!guid || (same_bag && std::any_of(bags.begin(), bags.end(), [&](const auto& b) { return b.slot == slot; })))
            continue;
        if (!send_pawn_blocks(cs, addr, client_key, emit::ResourceStorageReplicationCodec::destroy_block(*guid))) {
            spdlog::warn("[{}] Destroying the bag component of slot {} for {} failed", tag, static_cast<unsigned>(slot), client_key);
            return;
        }
        cs.resource_bag_component[resource_bag_index(slot)].reset();
        cs.resource_bag_component_item[resource_bag_index(slot)].clear();
        cs.resource_bag_modifiers_sent[resource_bag_index(slot)].reset();
        spdlog::info("[{}] Resource bag component {} of slot {} destroyed on the Pawn", tag, *guid, static_cast<unsigned>(slot));
    }
    // One reliable bunch per created component, as retail does, then the
    // OwnerInfo array in its own bunch.
    std::vector<aoc::items::EquipmentService::ResourceBagContainer> created;
    for (const auto& bag : bags) {
        if (resource_bag_storage_guid(cs, bag.slot)) continue;
        if (!cs.resource_bag_class_exported) {
            std::vector<emit::ExportEntry> entries;
            entries.push_back(emit::ResourceStorageReplicationCodec::class_export());
            emit::BunchWriter exports;
            emit::PackageMapExporter::write_export_section(exports, entries);
            if (!send_export_bunch(cs, addr, client_key, kPawnChannel, exports)) {
                spdlog::warn("[{}] Resource storage class export to {} failed; bags not delivered", tag, client_key);
                return;
            }
            cs.resource_bag_class_exported = true;
        }
        const auto guid = mint_resource_bag_storage_guid(cs, client_key);
        if (!guid) { spdlog::warn("[{}] No component GUID left for the bags of {}", tag, client_key); return; }
        const auto modifiers = modifiers_of(bag.slot);
        const auto creation = emit::ResourceStorageReplicationCodec::creation_block(*guid, location_of(bag.slot), modifiers);
        if (!send_pawn_blocks(cs, addr, client_key, creation)) {
            spdlog::warn("[{}] Resource bag creation for slot {} of {} could not be sent; not retried this connection", tag,
                         static_cast<unsigned>(bag.slot), client_key);
            return;
        }
        cs.resource_bag_component[resource_bag_index(bag.slot)] = *guid;
        cs.resource_bag_component_item[resource_bag_index(bag.slot)] = worn_item(bag.slot);
        cs.resource_bag_modifiers_sent[resource_bag_index(bag.slot)] = modifiers;
        created.push_back(bag);
        spdlog::info("[{}] Resource bag component {} created on the Pawn for slot {} ({}x{} grid, {} stack modifiers)", tag,
                     *guid, static_cast<unsigned>(bag.slot), bag.grid.width, bag.grid.height, modifiers.size());
    }
    // Worn items changed a bag's modifiers: its component gets them again.
    for (const auto& bag : bags) {
        if (std::any_of(created.begin(), created.end(), [&](const auto& c) { return c.slot == bag.slot; })) continue;
        const auto modifiers = modifiers_of(bag.slot);
        auto& sent = cs.resource_bag_modifiers_sent[resource_bag_index(bag.slot)];
        if (sent && *sent == modifiers) continue;
        const auto update = emit::ResourceStorageReplicationCodec::creation_block(*resource_bag_storage_guid(cs, bag.slot), location_of(bag.slot), modifiers);
        if (!send_pawn_blocks(cs, addr, client_key, update)) {
            spdlog::warn("[{}] Stack modifiers for the bag of slot {} of {} could not be sent", tag, static_cast<unsigned>(bag.slot), client_key);
            return;
        }
        sent = modifiers;
        spdlog::info("[{}] Resource bag component {} of slot {}: {} stack modifiers updated", tag,
                     *resource_bag_storage_guid(cs, bag.slot), static_cast<unsigned>(bag.slot), modifiers.size());
    }
    // Worn bags by component; a slot whose bag went since the last array
    // is written as a null reference so the client's OnRep sees the change.
    emit::OwnerInfoCodec::ResourceContainers containers{};
    for (const auto& bag : bags) containers[resource_bag_index(bag.slot)] = resource_bag_storage_guid(cs, bag.slot);
    if (cs.owner_info_containers_sent)
        for (size_t i = 0; i < containers.size(); ++i)
            if (!containers[i] && (*cs.owner_info_containers_sent)[i].value_or(0)) containers[i] = 0;
    if (!cs.owner_info_containers_sent || *cs.owner_info_containers_sent != containers) {
        const auto owner = emit::OwnerInfoCodec::resource_containers_block(owner_info_guid(client_key), containers);
        if (!send_pawn_blocks(cs, addr, client_key, owner)) {
            spdlog::warn("[{}] OwnerInfo containers to {} could not be sent; not retried this connection", tag, client_key);
            return;
        }
        // Remembered without the null markers: a cleared slot is clear until a bag is worn there again.
        cs.owner_info_containers_sent = containers;
        for (auto& element : *cs.owner_info_containers_sent) if (element && !*element) element.reset();
        spdlog::info("[{}] OwnerInfo resource containers of {}: [{}, {}, {}]", tag, inventory.owner_id,
                     containers[0].value_or(0), containers[1].value_or(0), containers[2].value_or(0));
    }
    for (const auto& bag : bags) {
        const bool fresh = std::any_of(created.begin(), created.end(), [&](const auto& c) { return c.slot == bag.slot; });
        if (!all_payloads && !fresh) continue;
        emit::PlainStorageWireState state{static_cast<uint16_t>(bag.capacity()), {}, "", {bag.grid.width, bag.grid.height}};
        if (bag.grid.custom) state.override_matrix = bag.grid.matrix; // the shape of a profession bag
        for (const auto& [slot, item] : bag.items)
            if (item.creation) state.occupied_slots.emplace(slot, emit::ItemInstanceCodec::from_owned(item));
            else spdlog::warn("[{}] Bag slot {} of {} has no creation state; not delivered", tag, slot, inventory.owner_id);
        if (!send_storage_payload(cs, addr, client_key, *resource_bag_storage_guid(cs, bag.slot), "Resource bag", state, tag))
            spdlog::warn("[{}] Resource bag delivery failed for {}", tag, inventory.owner_id);
    }
}

uint32_t GameServer::pawn_field(std::string_view name) {
    const auto index = aoc::net::rpc::NetFunctionTable::index_of(name, aoc::net::rpc::NetFunctionTable::Cache::Pawn);
    return index.value_or(0);
}

uint32_t GameServer::ability_field(std::string_view name) {
    const auto index = aoc::net::rpc::NetFunctionTable::index_of(name, aoc::net::rpc::NetFunctionTable::Cache::AbilityComponent);
    return index.value_or(0);
}

bool GameServer::is_respawn_request(uint32_t field) {
    return field && (field == kRequestServerRespawnChoices || field == kRespawn ||
                     field == kSendServerRespawnChoice || field == kServerTeleportToNearestSpawn ||
                     field == aoc::players::PhaseOutCodec::kServerClientIsReadyToPhaseInField);
}

void GameServer::handle_respawn_request(ClientState& cs, const sockaddr_in& addr, const std::string& client_key,
                            uint32_t field, const uint8_t* data, size_t pos, uint64_t payload_bits) {
    const auto name = aoc::net::rpc::NetFunctionTable::describe(
        field, aoc::net::rpc::NetFunctionTable::Cache::Pawn);
    const std::string why = fmt::format("{} ({} bits)", name, payload_bits);
    // ServerClientIsReadyToPhaseIn, ABaseCharacter's and so not in the pawn table's names (features/players/wire/phase_out_codec.h).
    if (field == aoc::players::PhaseOutCodec::kServerClientIsReadyToPhaseInField) {
        emberspring_.client_ready_to_phase_in(cs, client_key);
        return;
    }
    if (field == kSendServerRespawnChoice) {
        const auto choice = aoc::protocol::emit::RespawnChoicesCodec::read_choice(data, pos, payload_bits);
        if (!choice) {
            spdlog::warn("[RPC] {} sends {}, and its choice cannot be read; refused", client_key, why);
            return;
        }
        spdlog::info("[RPC] {} sends {}, choice {:#x}", client_key, why, *choice);
        take_respawn_choice(cs, addr, client_key, *choice, "SendServerRespawnChoice");
        return;
    }
    spdlog::info("[RPC] {} sends {}", client_key, why);
    if (field == kRequestServerRespawnChoices) {
        offer_respawn_choices(cs, addr, client_key);
        return;
    }
    const auto state = character_states_.snapshot(client_key);
    if (state && state->dead && cs.respawn.under_way(state->died_at, std::chrono::steady_clock::now())) {
        // A revive in place now would stand the player up at the old
        // place a moment before the move to the shrine arrives.
        spdlog::info("[Respawn] {} sends {} while the Emberspring it chose is on its way; nothing more is done",
                     state->identity.name, name);
        return;
    }
    if (field == kRespawn && state && state->dead) {
        // The argless Respawn: where to is the server's pick (respawn_at_server_pick). In place only when the
        // offer for this death went out empty -- nowhere to go -- which the gate below allows.
        if (respawn_at_server_pick(cs, addr, client_key, "Respawn, the server's pick")) return;
        // A pick it could not be moved to, or no offer at all (the 147 could not go out): not the client's
        // doing, so no report -- the timer stands them up. Only an offer that went out empty goes on to the gate.
        if (!cs.respawn.offer(state->died_at) || cs.respawn.announced(state->died_at)) return;
    }
    // A revive in place of a player who is down: allowed when the window's own offer of Emberspring locations went out empty (143 then
    // "finds nothing announced", docs/moving-a-player.md:1035-1041), or after the auto-revive timer. Any other 143 or 148 is a client asking
    // for a revive its death has not granted -- standing up at once, at the place it fell, with whatever it died to still there
    // (docs/anticheat.md "Revive"). The timer (a few lines up in the heartbeat) revives on its own.
    if (state && state->dead && anticheat_tuning_.revive.enabled) {
        const auto now = std::chrono::steady_clock::now();
        const bool offered_nothing = cs.respawn.offer(state->died_at) && cs.respawn.announced(state->died_at) == 0;
        if (!aoc::anticheat::revive_in_place_allowed(offered_nothing, std::chrono::duration<double>(now - state->died_at).count(),
                                                     config_.player_revive_seconds)) {
            aoc::anticheat::report(aoc::anticheat::Kind::revive, client_key,
                                   fmt::format("{} asks to be revived in place before its death allows it", why));
            return;
        }
    }
    if (revive_player(client_key, why)) settle_player_death(cs, addr, client_key);
}

bool GameServer::is_gm_rpc(uint32_t field) {
    return field == kServerShowGMTag || field == kServerNoClip || field == kServerSetCanFly || field == kServerSetSpeed ||
           field == kServerToggleGMChat || field == kServerGiveItemToPlayer ||
           aoc::net::rpc::NetFunctionTable::is_gm_command(field);
}

aoc::protocol::emit::ChatLine GameServer::server_line(std::string text,
                                                 aoc::protocol::emit::ChatCategory category) {
    return {std::move(text), "", static_cast<uint8_t>(category), "", false};
}

bool GameServer::send_chat_line(ClientState& cs, const sockaddr_in& addr, const std::string& client_key, const std::string& text,
                    aoc::protocol::emit::ChatCategory category) {
    return send_controller_rpc(cs, addr, client_key, kClientReceiveChatMessages,
                               aoc::protocol::emit::ChatMessageCodec::receive_messages({server_line(text, category)})).has_value();
}

#include "features/gm_tools/net/gm_chat_runtime.inl"

std::optional<size_t> GameServer::send_component_rpc(ClientState& cs, const sockaddr_in& addr,
                                         const std::string& client_key, uint32_t channel,
                                         const aoc::protocol::emit::FIntrepidNetworkGUID& component,
                                         uint32_t field_index, uint32_t field_bound,
                                         const aoc::protocol::emit::BunchWriter& parameters) {
    namespace emit = aoc::protocol::emit;
    emit::BunchWriter fields;
    fields.write_serialize_int(field_index, field_bound);
    fields.write_sip(parameters.bit_pos());
    fields.write_bit_range(parameters.data(), 0, parameters.bit_pos());
    emit::BunchWriter block;
    block.write_bit(0);                 // not a rep layout stream: an RPC
    block.write_bit(0);                 // addressed to a sub-object
    write_intrepid_guid(block, component);
    block.write_bit(1);                 // stably named, exported with the actor
    block.write_sip(fields.bit_pos());
    block.write_bit_range(fields.data(), 0, fields.bit_pos());
    return send_reliable_blocks(cs, addr, client_key, channel, block)
               ? std::optional<size_t>(1) : std::nullopt;
}

aoc::protocol::emit::BunchWriter GameServer::controller_rpc_block(
        uint32_t field_index, const aoc::protocol::emit::BunchWriter& parameters,
        uint32_t field_max) {
    return aoc::protocol::emit::actor_content_block({{field_index, &parameters, field_max}});
}

std::optional<size_t> GameServer::send_controller_rpc(ClientState& cs, const sockaddr_in& addr, const std::string& client_key,
                                          uint32_t field_index, const aoc::protocol::emit::BunchWriter& parameters) {
    namespace emit = aoc::protocol::emit;
    // find(), not at(): channel 3's count is gone on a record whose
    // ClientRestart chain (which reopens it through send_partial_open_chain)
    // has not run yet -- a brand-new connection before its PlayerController
    // opens, or a same-port restart between init_sequences and the next
    // ClientRestart -- and every caller here already treats nullopt as
    // "could not be sent" (docs/open-defects.md, "A restart on the same
    // port reuses the record").
    const auto seq = cs.last_outgoing_reliable_chseq.find(3);
    if (seq == cs.last_outgoing_reliable_chseq.end()) return std::nullopt;
    const auto payload = controller_rpc_block(field_index, parameters);
    const auto fragments=emit::ReliableActorFragments::encode(payload,3,
        (seq->second+1)&1023);
    // Kept for resending (send_kept), since 2026-09-22. Before, these
    // were sent and never recorded, and they are most of what channel 3
    // carries -- hit confirmations, chat, the action bar, storage
    // payloads and events, ClientSetTime, the mount's ClientRestart: one
    // of them lost left a gap in channel 3's sequence and the client held
    // every later RPC behind it
    // (docs/open-defects.md, "A lost packet stalled a channel"). The
    // resend itself is the pawn channel's, measured there
    // (docs/wire-format.md section 18); on channel 3 it is not yet seen
    // live.
    if (!send_kept(cs,addr,client_key,3,fragments)) return std::nullopt;
    return fragments.size();
}

bool GameServer::send_pawn_rpc(ClientState& cs, const sockaddr_in& addr, const std::string& client_key,
                   uint32_t field_index, const aoc::protocol::emit::BunchWriter& parameters) {
    if (!field_index) return false;
    return send_pawn_blocks(cs, addr, client_key,
                            aoc::protocol::emit::PawnRpcCodec::block(field_index, parameters));
}

bool GameServer::names_creature_ic_without_carcass(const uint8_t* data, size_t data_len, size_t pos,
                                       uint64_t payload_bits) {
    const size_t end = pos + static_cast<size_t>(payload_bits);
    if (pos >= end || !ue5::read_bits(data, data_len, pos, 1)) return false;  // no Interactable sent
    if (pos + 128 > end) return false;
    const uint64_t ic = aoc::protocol::emit::read_intrepid_guid(data, data_len, pos).ObjectId;
    if (ic < kHuntingInteractableOffset) return false;
    const auto pop = population_actors_.find(ic - kHuntingInteractableOffset);
    return pop != population_actors_.end() && pop->second.guids.interactable.ObjectId == ic &&
           !pop->second.placement.hunting_interactable_component_def;
}

bool GameServer::plot_station_request(uint32_t field, const uint8_t* data, size_t pos, uint64_t payload_bits) const {
    namespace emit = aoc::protocol::emit;
    static_assert(emit::CraftingCodec::kServerStartCraft == emit::CraftingStationCodec::kStartCraftField);
    static_assert(emit::CraftingCodec::kServerInterruptStationCraft == aoc::net::StationCraft::kInterruptField);
    static_assert(emit::CraftStateCodec::kServerSendProcessingStationRequest ==
                  emit::CraftItemStateCodec::kProcessingRequestField);
    if (!plot_actors_) return false;
    const size_t end = pos + static_cast<size_t>(payload_bits);
    try {
        if (field == emit::CraftingStationCodec::kStartCraftField) {
            // A commodity crate's 943 carries TagResources, which the plot reader does not model: the whole reader names its station.
            if (const auto whole = emit::CraftingCodec::read_start_craft(data, (end + 7) / 8, pos, payload_bits); whole && whole->station)
                return plot_actors_->station_for_actor(*whole->station).has_value();
            return plot_actors_->station_for_actor(emit::CraftingStationCodec::read_start_craft(data, end, pos).station).has_value();
        }
        if (field == emit::CraftItemStateCodec::kProcessingRequestField)
            return plot_actors_
                ->station_for_actor(emit::CraftItemStateCodec::read_processing_request(data, end, pos).station)
                .has_value();
    } catch (const std::exception&) {
    }
    return false;
}

bool GameServer::loot_pile_request(bool single, const uint8_t* data, size_t data_len, size_t pos, uint64_t payload_bits) {
    namespace emit = aoc::protocol::emit;
    const size_t end = std::min(data_len * 8, pos + static_cast<size_t>(payload_bits));
    try {
        if (single)
            return find_loot_pile_by_container(emit::ItemStorageEventCodec::decode(data, end, pos).source.storage.ObjectId) !=
                   nullptr;
        for (const auto& event : emit::ItemStorageEventCodec::decode_loot_request(data, end, pos))
            if (find_loot_pile_by_container(event.source.storage.ObjectId)) return true;
    } catch (const std::exception&) {
    }
    return false;
}

bool GameServer::loot_pile_close(const ClientState& cs, const uint8_t* data, size_t data_len, size_t pos,
                     uint64_t payload_bits) const {
    const size_t end = pos + static_cast<size_t>(payload_bits);
    if (pos >= end || !ue5::read_bits(data, data_len, pos, 1)) return false;  // no target
    if (pos + 128 > end) return false;
    return cs.loot_pile_views.count(aoc::protocol::emit::read_intrepid_guid(data, data_len, pos).ObjectId) != 0;
}

void GameServer::dispatch_client_rpcs(ClientState& cs, const sockaddr_in& addr, const std::string& client_key,
                          uint32_t channel, const uint8_t* data, size_t data_len, size_t begin, size_t end) {
    // Without `--restore-equipment` the server answers none of the client's calls but one kind: the death window's
    // (RequestServerRespawnChoices, Respawn, SendServerRespawnChoice, ServerTeleportToNearestSpawn). A dead player
    // gets up only by asking, as on retail (net/character/player_death.h), so those always get through; every other
    // block on the pawn channel is skipped by its own length.
    const bool respawn_only = !config_.restore_equipment_at_login;
    if (respawn_only && channel != kPawnChannel) return;
    const uint32_t field_max = channel == kPawnChannel ? aoc::protocol::emit::PawnRpcCodec::kFieldMax
                                                       : kControllerFieldMax;
    // The class net cache an actor block's field is named against when its handler fails (a pet's calls are ABaseCharacter's).
    using RpcTable = aoc::net::rpc::NetFunctionTable;
    const auto rpc_cache = channel == kPawnChannel || aoc::net::is_pet_channel(channel) ? RpcTable::Cache::Pawn
                                                                                         : RpcTable::Cache::Controller;
    size_t pos = begin;
    const auto& transport = anticheat_tuning_.transport;
    while (pos + 18 <= end) {
        // Every block is a call the client asked for, and some of them cost a database read or a broadcast (the foliage
        // interaction loads the inventory): over the connection's budget the rest of the bunch is dropped, and counted
        // once per bunch (docs/anticheat.md, "Transport"). Without `--restore-equipment` only the pawn channel gets here.
        if (!cs.anticheat.rpc.take(steady_seconds(std::chrono::steady_clock::now()), transport.rpc_per_s, transport.rpc_burst)) {
            aoc::anticheat::report(aoc::anticheat::Kind::flood, client_key,
                                   fmt::format("more than {} calls/s (burst {}) on channel {}; the rest of the bunch is dropped",
                                               transport.rpc_per_s, transport.rpc_burst, channel));
            return;
        }
        const bool has_rep_layout = ue5::read_bits(data, data_len, pos, 1) != 0;
        const bool is_actor = ue5::read_bits(data, data_len, pos, 1) != 0;
        if (has_rep_layout) return;
        // A block addressed to a component, not the actor: the ability
        // RPCs of combat live on UAoCAbilityComponent. Their field
        // indices are not anchored yet, so the block is dumped for
        // offline decoding (docs/abilities.md) and then skipped by its
        // own length, not by abandoning the bunch -- a reliable ch3 bunch
        // packs one content block per ~100ms controller update ahead of
        // whatever RPC the player actually triggered (e.g. field 945,
        // ServerStartInteractionWithFoliage), and returning here dropped
        // every block after the first component block, silently losing
        // the harvest request behind it (docs/gathering-wire.md).
        if (!is_actor && respawn_only) {
            const size_t block_end = aoc::net::rpc::skip_subobject_block(data, data_len, pos, end);
            if (block_end <= pos) return;
            pos = block_end;
            continue;
        }
        if (!is_actor) {
            // A mount's own components answer here: its ability
            // component is where the client triggers the mount's Sprint.
            // A trade wagon's ability component, while its driver drives
            // it, is where the vehicle bar's buttons arrive (Convert to
            // Raft and Convert to Wagon: docs/caravans.md M7.7).
            // Answered or not, the block is then skipped like any other; a
            // handler that throws loses only this block (run_guarded, #1224).
            aoc::net::rpc::run_guarded([&] {
                if (!(config_.native_mode && channel == kControllerChannel &&
                      tutorials_.on_block(client_key, data, data_len, pos, end, std::chrono::steady_clock::now())) &&
                    !handle_certification_rpc(cs, client_key, channel, data, data_len, pos, end) &&  // certifications.inl
                    !handle_guild_component_rpc(client_key, data, pos, end) &&  // guild.inl
                    !handle_mail_component_rpc(client_key, data, pos, end) &&   // mail.inl
                    !handle_mount_component_rpc(cs, client_key, channel, data, data_len, pos, end) &&
                    !handle_boat_component_rpc(cs, client_key, channel, data, data_len, pos, end) &&  // boats.inl
                    !handle_caravan_component_rpc(cs, client_key, channel, data, data_len, pos, end))
                    log_subobject_rpc(cs, addr, client_key, channel, data, data_len, pos, end);
            }, [&](std::string_view what) { aoc::net::rpc::component_handler_failed(client_key, channel, what); });
            const size_t block_end = aoc::net::rpc::skip_subobject_block(data, data_len, pos, end);
            if (block_end <= pos) return; // malformed; cannot trust what follows
            pos = block_end;
            continue;
        }
        // An actor block on a mount, boat, or trade wagon channel is its rider's or driver's ServerMovePacked, which
        // the move gate reads (game_server_inbound.cpp) and nothing here answers. Skipped by its length: read with the
        // controller's field bound it would be named some other field and, logged, spend this connection's budget of
        // unhandled-RPC lines in seconds.
        if (aoc::net::is_mount_channel(channel) || aoc::net::is_boat_channel(channel) ||
            channel >= aoc::net::kPopulationFirstChannel) {
            const auto block_bits = ue5::read_sip(data, data_len, pos);
            if (block_bits == 0 || pos > end || block_bits > end - pos) return;
            pos += static_cast<size_t>(block_bits);
            continue;
        }
        // `block_bits` and `payload_bits` are SIP-decoded straight off
        // the wire and can be up to ~2^64; adding either to `pos` before
        // comparing lets a crafted value wrap `size_t` back to a
        // position at or before the block it names, which turns
        // `pos = block_end` below into a loop that never reaches `end`
        // -- the receive thread spins forever under `client_mu_` and the
        // server hangs for everyone (docs/open-defects.md, "A crafted
        // RPC block length wrapped size_t and hung the server").
        // `read_rpc_block_bounds` checks both lengths by subtraction
        // instead, so nothing here can wrap; test_dispatch_rpc_bounds.cpp
        // calls this same function.
        size_t block_end = 0;
        uint32_t field = 0;
        uint64_t payload_bits = 0;
        // What this block's handlers throw (run_guarded, below) is logged under its field and counted.
        const auto handler_failed = [&](std::string_view what) {
            aoc::net::rpc::actor_handler_failed(client_key, channel, field, rpc_cache, what);
        };
        if (aoc::net::is_pet_channel(channel)) {
            // The pet bar calls ServerSendPetCommand on the pet itself
            // (client protocol-ref -> protocol-ref), so its press arrives here,
            // ABaseCharacter's field 81 against the pet class's own bound.
            unsigned field_bits = 0;
            if (!aoc::net::rpc::read_rpc_block_bounds_unknown_max(data, data_len, pos, end, block_end, field,
                                                                  payload_bits, field_bits)) {
                spdlog::info("[Pet] pet channel {} RPC block from {} fits no field width", channel, client_key);
                return;
            }
            if (field == kServerSendPetCommand) {
                const auto via = fmt::format("ServerSendPetCommand on the pet (ch {})", channel);
                aoc::net::rpc::run_guarded(
                    [&] { handle_server_send_pet_command(cs, client_key, data, pos, payload_bits, via.c_str()); },
                    handler_failed);
            } else {
                spdlog::info("[Pet] pet channel {} RPC field {} ({} bits wide), {} parameter bits from {}", channel,
                             field, field_bits, payload_bits, client_key);
            }
            pos = block_end;
            continue;
        }
        if (!aoc::net::rpc::read_rpc_block_bounds(data, data_len, pos, end, field_max,
                                                   block_end, field, payload_bits))
            return;
        if (respawn_only) {
            if (is_respawn_request(field))
                aoc::net::rpc::run_guarded([&] { handle_respawn_request(cs, addr, client_key, field, data, pos, payload_bits); },
                                           handler_failed);
            pos = block_end;
            continue;
        }
        // Each block's handlers run on their own (net/rpc/rpc_handler_failure.h, #1224): one that throws is counted and
        // logged, and the walk goes on with the next block, so the rest of the bunch and of the packet still run and the
        // server's failure is not filed as a malformed packet.
        aoc::net::rpc::run_guarded([&] {
            if (channel == 3 && field == kServerRequestStorageEvent) {
                // One stack dragged out of a world event's reward window is the reward's (dynamic_event_chests.inl);
                // anything else, the player's own storage.
                if (!dynamic_event_reward_request(cs, client_key, data, data_len, pos, payload_bits, /*single=*/true))
                    handle_storage_event(cs, addr, client_key, data, pos + payload_bits, pos);
            }
            else if (channel == kPawnChannel && field == kServerActivateItem)
                handle_item_activation(cs, addr, client_key, data, pos + payload_bits, pos);
            else if (channel == kPawnChannel && field == kServerItemUsed)
                handle_item_used(cs, client_key, data, pos + payload_bits, pos);
            // The client's cancel of a deploy item's placement preview, never captured: a Rooting Ball's while one of its ghosts is up (docs/freeholds.md "Planting",
            // FreeholdPlanting::cancel_from_wire), else a ship's deed's or the Rowboat's while one of the boats' is up (boats.inl, docs/boats.md 4.2), else the caravan
            // deploy item's while one of its previews is (docs/caravans.md M7.4 slice 4, caravan_deploy.inl), answered as a cancel. With none up it is the boats' again,
            // which sends the 136 anyway (`preview_cancel`): the client may still show a preview this server has forgotten.
            else if (channel == kPawnChannel && field == kServerCancelDeployFromItem) {
                if (freehold_planting_.has_preview(client_key)) freehold_planting_.cancel_from_wire(cs, client_key, data, pos + payload_bits, pos);
                else if (cs.boats.pending_deploy || !caravan_deploy_.has_preview(client_key)) handle_cancel_deploy(cs, client_key, data, pos + payload_bits, pos);   // boats.inl
                else handle_deploy_cancel(cs, client_key, data, pos + payload_bits, pos);
            }
            else if (channel == kPawnChannel && field == kServerSetUseRangedWeapon)
                handle_ranged_weapon_toggle(cs, addr, client_key, data, data_len, pos, payload_bits);
            else if (channel == kPawnChannel && field == kServerPurchaseSkillBuild)
                handle_skill_purchase(cs, addr, client_key, data, pos, payload_bits);
            else if (channel == kPawnChannel && field == kServerSetActiveTarget)
                handle_active_target(cs, client_key, data, data_len, pos, payload_bits);
            else if (channel == kPawnChannel && field == kServerSetHoverTargetGuid)
                handle_hover_target(cs, client_key, data, data_len, pos, payload_bits);
            else if (channel == kPawnChannel && field == kServerRequestStorageData)
                handle_storage_data_request(cs, client_key, data, data_len, pos, payload_bits);
            else if (channel == kPawnChannel && is_respawn_request(field))
                handle_respawn_request(cs, addr, client_key, field, data, pos, payload_bits);
            else if (channel == kPawnChannel && field == kServerInteractWithInteractableComponent) {
                // One 78, several owners; two separate branches here meant the
                // second never ran (develop-sync, decisions D2 and D3). A loot
                // pile's, a gatherable node's or a hunting carcass's
                // InteractableComponent answers first (loot_piles.inl), then a
                // node town's plot station (PlotActors), then a node's
                // commission board or drop box (NodeBoardInteraction), then a
                // construction scaffold's crate delivery (ConstructionDelivery). Everything else is
                // `handle_interact`'s (trading.inl): the player's own mount, a
                // trader, a vendor, a starting-area character, a pick-up, a
                // quest object, a crate on the ground, a corpse's loot, a
                // starting place's own station, a commission board, and last a
                // shrine or a standing mount (EmberspringService). A creature's
                // own component that is no carcass goes straight there:
                // develop's carcass path claims every population creature's and
                // ignores one without carcass ids, and the corpse or the trader
                // behind it is ours (`names_creature_ic_without_carcass`).
                //
                // Issue #666 (1-2 s lag opening a crafting station or the Marketplace): nothing has measured this branch, so
                // `slow` says one [Slow] line when it takes kSlowInteractThreshold or longer, by whichever way it ends (a
                // return, a throw), and names who took the call. Each `&& slow.handled_by(...)` follows a handler's claim and
                // answers true, so the chain decides exactly as it did. A market open, a vendor and a starting place's own
                // station are all `handle_interact`'s (marketplace.inl), and are told apart by the [Marketplace] lines beside.
                aoc::net::SlowHandlerTimer slow(client_key, "handle_interact", aoc::net::kSlowInteractThreshold,
                                                [](const std::string& line) { spdlog::info("{}", line); });
                // Retail APlayerCharacter::ServerInteractWithInteractableComponent_Implementation (protocol-ref)
                // calls ABaseCharacter::BreakStealth (protocol-ref) at protocol-ref whenever InteractableComponent
                // is non-null and !IsMounted() (protocol-ref), before UInteractableComponent::OnInteract (protocol-ref).
                if (!(cs.active_mount && cs.active_mount->ridden) &&
                    aoc::protocol::emit::HomeAttunementCodec::read_interact(data, data_len, pos, payload_bits)) {
                    break_stealth(cs, addr, client_key);
                }
                if (names_creature_ic_without_carcass(data, data_len, pos, payload_bits) ||
                    (!(handle_loot_pile_interact(cs, addr, client_key, data, data_len, pos, payload_bits) && slow.handled_by("loot_pile")) &&
                     !(plot_actors_ &&
                       station_interaction_->interact(cs, addr, client_key, data, data_len, pos, payload_bits) &&
                       slow.handled_by("plot_station")) &&
                     !(plot_actors_ &&
                       node_board_interaction_->interact(cs, client_key, data, data_len, pos, payload_bits) &&
                       slow.handled_by("node_board")) &&
                     !(construction_delivery_ &&
                       construction_delivery_->interact(cs, client_key, data, data_len, pos, payload_bits,
                                                        std::chrono::steady_clock::now()) &&
                       slow.handled_by("construction_delivery"))))
                    handle_interact(cs, addr, client_key, data, data_len, pos, payload_bits);
            }
            else if (channel == kPawnChannel && field == kServerInterruptChannel) {
                // game_server_gathering.inl; logged either way, it has never been seen. A clue's channel the row chose
                // goes with it too (quest_objects.inl, client_cancels_quest_object_use).
                if (!interrupt_gathering(cs, addr, client_key, "the client stopped the channel") &&
                    !client_cancels_quest_object_use(cs, client_key))
                    spdlog::info("[Gathering] {} sent ServerInterruptChannel (pawn 80) with no harvest running",
                                 client_key);
            }
            else if (channel == kPawnChannel && field == kServerSendPetCommand)
                handle_server_send_pet_command(cs, client_key, data, pos, payload_bits);
            else if (channel == kPawnChannel && field == kRequestServerSetHomeAttunement)
                handle_set_home_attunement(cs, addr, client_key, data, pos, payload_bits);
            // 530 is develop's NodeTaxes' (below), the node's own table and a
            // mayor's overrides: playtest's captured 259 for every node is
            // gone (develop-sync).
            else if (channel == 3 && config_.native_mode && !is_relay_mode() &&
                     field == aoc::protocol::emit::VendorCodec::kServerOpenVendor)
                handle_server_open_vendor(cs, client_key, data, data_len, pos, payload_bits); // citizenship.inl
            else if (channel == 3 && field == aoc::protocol::emit::VendorCodec::kServerHandleVendorPurchase)
                handle_vendor_purchase(cs, addr, client_key, data, data_len, pos, payload_bits); // trading.inl
            else if (channel == 3 && field == aoc::protocol::emit::VendorCodec::kServerHandleVendorTransaction)
                handle_vendor_transaction(cs, addr, client_key, data, data_len, pos, payload_bits); // trading.inl
            else if (channel == 3 && field == aoc::protocol::emit::DialogueCodec::kServerSelectDialogueChoice)
                handle_dialogue_response(cs, client_key, data, data_len, pos, payload_bits); // dialogue.inl
            // 943, 696 and 842: a starting place's own station's
            // (crafting_stations.inl, processing_jobs.inl) or a node town's
            // plot station's (StationCraft, ProcessingJobs), by the station
            // the request names (develop-sync D2, `plot_station_request`).
            else if (channel == 3 && field == aoc::protocol::emit::CraftingCodec::kServerStartCraft) {
                if (plot_station_request(field, data, pos, payload_bits))
                    station_craft().start(cs, client_key, data, pos + payload_bits, pos, std::chrono::steady_clock::now());
                else
                    handle_start_craft(cs, addr, client_key, data, data_len, pos, payload_bits); // crafting_stations.inl
            }
            else if (channel == 3 && field == aoc::protocol::emit::CraftingCodec::kServerInterruptStationCraft) {
                // A 696 is the craft running: a plot station's when that is
                // the only one.
                if (plot_actors_ && cs.crafting.pending && !cs.station_craft)
                    station_craft().interrupt(cs, client_key);
                else
                    handle_interrupt_station_craft(cs, client_key, data, data_len, pos, payload_bits); // crafting_stations.inl
            }
            else if (channel == 3 && field == aoc::protocol::emit::CraftStateCodec::kServerSendProcessingStationRequest) {
                if (plot_station_request(field, data, pos, payload_bits))
                    processing_jobs().claim(cs, client_key, data, pos + payload_bits, pos);
                else
                    handle_processing_request(cs, client_key, data, data_len, pos, payload_bits); // processing_jobs.inl
            }
            else if (channel == 3 && field == aoc::protocol::emit::CommissionBoardCodec::kServerNCSBoardAcceptCommission)
                handle_accept_commission(cs, client_key, data, data_len, pos, payload_bits); // commissions.inl
            // 382: a card of the Mayoral board's 229 (C3, docs/mayor-commissions.md "The Mayoral board").
            else if (channel == 3 && field == aoc::protocol::emit::MayorCommissionCodec::kActivateField)
                handle_activate_mayoral_commission(cs, client_key, data, data_len, pos, payload_bits); // commissions.inl
            else if (channel == 3 && field == aoc::protocol::emit::CommissionBoardCodec::kServerNCSCompleteCommission)
                handle_complete_commission(cs, client_key, data, data_len, pos, payload_bits); // commissions.inl
            else if (channel == 3 && field == aoc::protocol::emit::CommissionBoardCodec::kServerAbandonQuests)
                handle_abandon_quests(cs, client_key, data, data_len, pos, payload_bits); // commissions.inl
            else if (channel == 3 && field == aoc::protocol::emit::CommissionBoardCodec::kServerTurnInItems)
                handle_turn_in_items(cs, client_key, data, data_len, pos, payload_bits); // commissions.inl
            else if (channel == 3 && field == aoc::protocol::emit::RewardSelectionCodec::kServerSelectReward)
                handle_select_reward(cs, client_key, data, data_len, pos, payload_bits); // consumables.inl
            else if (channel == 3 && field == aoc::protocol::emit::RewardSelectionCodec::kServerCancelSelectReward)
                handle_cancel_select_reward(cs, client_key); // consumables.inl
            // 462: a Deconstruction Kit used on gear. The service answers every request it can read with a 243 and logs the rest.
            else if (channel == 3 && field == aoc::protocol::emit::DeconstructionCodec::kServerDeconstructItem)
                deconstruction().request(client_key, data, pos + payload_bits, pos); // features/deconstruction/net/deconstruction_service.h
            // 797, 796 and 439: one loot router (develop-sync). A ground loot
            // pile's (loot_piles.inl) when the request names one; anything
            // else is a corpse's (mob_loot.inl), which also answers a take it
            // cannot read from the window the client has open (41b51503).
            else if (channel == 3 && (field == kServerRequestLootStorageEvents ||
                                     field == kServerRequestLootStorageEvent)) {
                const bool single = field == kServerRequestLootStorageEvent;
                if (!loot_pile_request(single, data, data_len, pos, payload_bits))
                    handle_corpse_take(cs, client_key, data, data_len, pos, payload_bits, single); // mob_loot.inl
                else if (single)
                    handle_loot_request_single(cs, addr, client_key, data, data_len, pos, payload_bits);
                else
                    handle_loot_request(cs, addr, client_key, data, pos + payload_bits, pos);
            }
            // 809 ServerRequestStorageEvents: a world event's reward window's Take All (dynamic_event_chests.inl).
            else if (channel == 3 && field == aoc::protocol::emit::ItemStorageEventCodec::kServerRequestStorageEvents)
                dynamic_event_reward_request(cs, client_key, data, data_len, pos, payload_bits, /*single=*/false);
            else if (channel == 3 && field == kServerCloseLoot) {
                if (loot_pile_close(cs, data, data_len, pos, payload_bits))
                    handle_loot_close(cs, client_key, data, data_len, pos, payload_bits); // loot_piles.inl
                else
                    handle_close_loot(cs, client_key, data, data_len, pos, payload_bits); // mob_loot.inl
            }
            // 944 and 827: a party's Need / Greed / Pass on an item of its kill's corpse (mob_loot.inl; docs/mob-drops.md "Party loot").
            else if (channel == 3 && field == kServerStartGroupRollForLoot)
                handle_group_roll_start(cs, client_key, data, data_len, pos, payload_bits); // mob_loot.inl
            else if (channel == 3 && field == kServerRollForItem)
                handle_group_roll_choice(cs, client_key, data, data_len, pos, payload_bits); // mob_loot.inl
            else if (channel == 3 && (field == kServerSetCharacterHelmetVisibility ||
                                     field == kServerSetCharacterCapeVisibility))
                handle_appearance_toggle(client_key, field, data, data_len, pos, payload_bits);
            else if (channel == 3 && field == kServerUpdateLevelVisibility)
                // Still streaming levels in: a teleport holds the player until
                // this goes quiet (PlayerTeleport::kStreamingQuiet).
                cs.level_visibility_at = std::chrono::steady_clock::now();
            else if (channel == 3 && field == kSendChatMessage)
                handle_chat_message(cs, addr, client_key, data, data_len, pos, payload_bits);
            else if (channel == 3 && field == kServerSetActionbarSlot) {
                log_controller_rpc(cs, client_key, "ServerSetActionbarSlotUseData", data, data_len, pos, payload_bits);
                handle_actionbar_slot(cs, addr, client_key, data, pos, payload_bits);
            }
            else if (channel == 3 && field == kServerSummonMount)
                handle_summon_mount(cs, client_key, data, data_len, pos, payload_bits);
            else if (channel == 3 && field == kServerPlayEmote)
                handle_play_emote(client_key, data, pos, payload_bits);
            else if (channel == 3 && field == kServerDesummonMount) {
                cs.pending_mount_use.reset();
                boat_preview_desummon(cs, client_key);   // boats.inl: a deploy preview up goes too
                desummon_mount(cs, client_key, "the player dismissed it");
            }
            else if (channel == 3 && field == kServerDismountInteraction) {
                cs.pending_mount_use.reset();
                // Whether the server knows of anything this player rides, asked before the getting off below changes it.
                const bool rode_mount = cs.active_mount && cs.active_mount->ridden;
                const bool drove_wagon = caravans_.drives_a_wagon(client_key);
                const bool left_boat = boat_dismount(cs, client_key, "the player got off");   // boats.inl; false: no boat ridden
                if (!left_boat)
                    dismount_mount(cs, client_key, "the player got off");
                // The same button gets a driver off a trade wagon (docs/caravans.md M7.2); nothing unless it drives one.
                caravans_.dismount(cs, client_key, "the player got off");
                // A client that asks to get off what the server has no rider on: said, so a player left in a saddle the
                // server forgot is in the log (Discord bug R2-4, a mount dissolved under its rider; settle_mount_effects).
                // Not the server's own dismount coming back: the client sends this only while it rides, and before
                // anything else that takes it off -- retail's dismiss from the saddle carries it and ServerDesummonMount
                // in one bunch, this first (mount_dismiss_raptor 2.298), its get-off it alone, the dismount ability
                // after (mount_unmounting_raptor 4.570, 4.672) -- so the 467 and the trigger find nobody on and say
                // nothing (docs/mounts.md, "A dismissed mount that stayed").
                if (!rode_mount && !drove_wagon && !left_boat)
                    spdlog::info("[Mount] {} asks to get off, but rides nothing the server knows of ({}); nothing is sent",
                                 client_key, cs.active_mount ? "its " + cs.active_mount->name + " has nobody on it"
                                                             : std::string("no mount is out"));
            }
            // The player placed the preview of a conversion its wagon showed it (docs/caravans.md M7.7, caravans.inl).
            else if (channel == 3 && field == aoc::protocol::emit::CaravanConversionCodec::kServerHandleStateChangeFromDeployable)
                handle_deployable_state_change(cs, client_key, data, data_len, pos, payload_bits);
            // The player placed the preview of the Unstuck its wagon showed it (docs/caravans.md M7.7b, caravans.inl), or the deploy item's (M7.4 slice 4: the wagon's
            // Unstuck first, then the item's placement, caravan_deploy.inl). A 735 that is neither -- a connection that drives no wagon and has no item's preview up -- is
            // the boats' placement while the boats are on (boats.inl, docs/boats.md 4.2): a ship's deed's or the Rowboat's preview, or none, which `boat_place` answers with
            // the 136 that takes down a preview the client may still show, as it did before the caravans merged. With the boats off it is logged like every field it has
            // no answer for.
            else if (channel == 3 && field == aoc::protocol::emit::DeployableCodec::kServerPlaceDeployable) {
                if (!handle_deployable_placement(cs, client_key, data, data_len, pos, payload_bits)) {
                    if (cs.boats.pending_deploy || boat_settings().enabled) handle_boat_controller_rpc(cs, addr, client_key, field, data, data_len, pos, payload_bits);   // boats.inl
                    else log_unhandled_rpc(cs, client_key, channel, field, data, data_len, pos, payload_bits);
                }
            }
            // The crate window of a trade wagon is closed (docs/caravans.md M7.3, caravans.inl); failing that, the Caravan Master's window
            // (M7.4 slice 1, caravan_master.inl): the wagon's window first, as it was before the Caravan Master's existed. A 438 with
            // neither open is the Harbor Master's when one was opened (boats.inl), else a warehouse's: it is logged like every field it has no answer for.
            else if (channel == 3 && field == aoc::protocol::emit::StabledVehicleWindowCodec::kServerCloseCaravansary) {
                if (!caravans_.close_cargo(cs, client_key) && !caravan_master_.close_window(client_key)) {
                    if (cs.boats.window_node) handle_boat_controller_rpc(cs, addr, client_key, field, data, data_len, pos, payload_bits);   // boats.inl
                    else log_unhandled_rpc(cs, client_key, channel, field, data, data_len, pos, payload_bits);
                }
            }
            // The client's 507 after the F window of its wagon (docs/caravans.md M7.3, "The 507's answer"): the 235 of its active wagons -- or the empty
            // list -- which the window's menu takes in its HandleReceiveStabledVehiclesAtNode. The wagon service's own, asked BEFORE the Caravan Master's
            // handler below: that one answers the 510, the 752 and the 700 of the Caravan type and the 695 of a caravan, and is never offered the 507 (caravan_master.inl, handles_caravan_master_controller_rpc).
            // The pawn's 156 and 157 that follow it get no answer in retail (L__Equip_Crate_onto_Wagon pkt343) and none here: they reach the log of
            // unhandled RPCs, the 157 first the Caravan Master's handler, which takes it only for a node it opened a window for -- never a GM wagon's node, none.
            else if (channel == 3 && field == aoc::protocol::emit::CaravanCargoCodec::kServerFetchDeployedVehicles)
                caravans_.fetch_deployed_vehicles(cs, client_key);
            // The client's pick of a crate of the list Collect Cargo sent (docs/caravans.md M7.3 "Collect Cargo", caravans.inl): the controller's 990
            // ServerTryAddNearbyCrateToActiveVehicleStorage names the crate by its CrateGuid. The wagon service's own: it answers every 990 that reads, a connection that drives no wagon
            // being refused with a line in the log; one that does not read is logged like every field nothing answers.
            else if (channel == 3 && field == aoc::protocol::emit::CaravanCollectCodec::kServerTryAddNearbyCrateToActiveVehicleStorage) {
                if (!handle_caravan_collect_request(client_key, data, data_len, pos, payload_bits))
                    log_unhandled_rpc(cs, client_key, channel, field, data, data_len, pos, payload_bits);
            }
            // The caravan event's join and leave (docs/caravans-event-offer.md, caravans.inl): the controller's 950 ServerSubmitAcceptedQuestJoinRequests and 951 ...LeaveRequests are CaravanEvent's, which refuses a request for an
            // instance or a side it does not know with a line in the log. A parameter that does not read is logged like every field nothing answers.
            else if (channel == 3 && config_.native_mode && !is_relay_mode() &&
                     field == aoc::protocol::emit::CaravanEventCodec::kServerSubmitAcceptedQuestJoinRequests) {
                if (!handle_caravan_event_join(client_key, data, data_len, pos, payload_bits))
                    log_unhandled_rpc(cs, client_key, channel, field, data, data_len, pos, payload_bits);
            }
            else if (channel == 3 && config_.native_mode && !is_relay_mode() &&
                     field == aoc::protocol::emit::CaravanEventCodec::kServerSubmitAcceptedQuestLeaveRequests) {
                if (!handle_caravan_event_leave(client_key, data, data_len, pos, payload_bits))
                    log_unhandled_rpc(cs, client_key, channel, field, data, data_len, pos, payload_bits);
            }
            // The Caravan Master's window asks for its caravans (docs/caravans.md M7.4 slice 1, caravan_master.inl): the 510 of the Caravan
            // type is answered with the empty list. A 510 of another type -- the boats lane's -- or one that does not read is not this
            // component's: it falls through to the handlers after it and, in the end, to the log of the RPCs nothing answers
            // (docs/caravans-master.md F.1: one router, by the vehicle's type). The pawn's 157 is the same window's: answered with nothing
            // while the window is open for its node, and left to the next handler otherwise.
            else if (channel == 3 && handles_caravan_master_controller_rpc(field) &&
                     handle_caravan_master_controller_rpc(field, client_key, data, data_len, pos, payload_bits)) {
                // answered: nothing more to do
            }
            else if (channel == kPawnChannel && field == aoc::protocol::emit::StabledVehicleCodec::kServerFetchStabledVehicleInventoriesAtNode &&
                     handle_caravan_master_inventories_fetch(client_key, data, pos, payload_bits)) {
                // answered: nothing is sent
            }
            // The boats' window and deploy (boats.inl, docs/boats.md): the Boat's 510, 752 and 700 the Caravan Master's entry above passed on, the 695
            // of a vehicle that is not one of the character's caravans (a caravan's 695 is answered above with the 217), and 991 (its 735 and 438 are routed above), then the pawn's 157 of a Harbor Master's window (docs/caravans-master.md F.1: one
            // router, by the vehicle's type -- the caravans' handlers answer only the Caravan's and pass on everything else).
            else if (channel == 3 && handles_boat_controller_rpc(field))
                handle_boat_controller_rpc(cs, addr, client_key, field, data, data_len, pos, payload_bits); // boats.inl
            else if (channel == kPawnChannel && field == kServerFetchStabledVehicleInventoriesAtNode)
                handle_stabled_inventories_fetch(cs, client_key, data, data_len, pos, payload_bits); // boats.inl
            // A plot station's 943, 696 and 842 are routed above, with the
            // starting places' own (develop-sync D2).
            else if (channel == 3 && field == kServerSetActionbar) {
                if (config_.native_mode && !is_relay_mode())
                    handle_actionbar_slot(cs, addr, client_key, data, pos, payload_bits, true);
                else
                    log_controller_rpc(cs, client_key, "ServerSetActionbarMultiSlotUseData", data, data_len, pos, payload_bits);
            }
            else if (channel == 3 && field == aoc::protocol::emit::NodeSummaryCodec::kRequestField)
                node_levels_.answer_summary_request(cs, addr, client_key, data, data_len, pos, payload_bits);
            else if (channel == 3 && field == aoc::protocol::emit::SiegeSummaryCodec::kCooldownsRequestField)
                node_levels_.answer_siege_cooldowns_request(cs, addr, client_key);
            else if (channel == 3 && field == aoc::protocol::emit::SiegeSummaryCodec::kSummaryRequestField)
                node_levels_.answer_siege_summary_request(cs, addr, client_key, data, data_len, pos, payload_bits);
            // Node wars (node_wars.inl, docs/node-wars.md): a mayor's declaration and surrender on the controller, the war list on
            // the pawn. Parameters that do not read are logged like every field nothing answers.
            else if (channel == 3 && node_wars_ && (field == aoc::wars::WarCodec::kDeclareNodeWarField ||
                                                    field == aoc::wars::WarCodec::kSurrenderWarField)) {
                const auto end = pos + static_cast<size_t>(payload_bits);
                const bool read = field == aoc::wars::WarCodec::kDeclareNodeWarField
                    ? node_wars_->handle_declare(client_key, data, end, pos)
                    : node_wars_->handle_surrender(client_key, data, end, pos);
                if (!read) log_unhandled_rpc(cs, client_key, channel, field, data, data_len, pos, payload_bits);
            }
            else if (channel == kPawnChannel && node_wars_ && field == aoc::wars::WarCodec::kGetActiveWarsField) {
                if (!node_wars_->handle_get_active(client_key, data, pos + static_cast<size_t>(payload_bits), pos))
                    log_unhandled_rpc(cs, client_key, channel, field, data, data_len, pos, payload_bits);
            }
            else if (channel == 3 && node_plots_ && aoc::protocol::emit::NodePlotRpcCodec::handles(field)) {
                // The sender's own mayor node (protocol notes,
                // "The mayor gate"): NodePlots itself refuses when it is 0 or
                // does not resolve to a known node, so no separate "not a
                // mayor" check is needed here. Replay/relay (node_plots_
                // null) falls through this whole chain to its own final
                // log_unhandled_rpc below, the same as any other field this
                // dispatch does not know. node_layouts_ is set whenever
                // node_plots_ is (start(), the same native-mode gate both
                // emplace under), so a change here always has a layout view
                // to reopen.
                const auto mayor = stored_.node_roles(cs.char_id).mayor;
                // level_if_loaded(), not a load: this dispatch runs on the
                // receive thread under client_mu_ (review finding #2, round
                // 2, feature/mayor-buildings) -- see its own comment.
                // A change reaches the layout view and the plot actors through
                // NodePlots' own listeners (subscribe(), start()).
                node_plots_->handle_rpc(field, data, pos + payload_bits, pos, mayor,
                                        node_levels_.level_if_loaded(mayor),
                                        static_cast<int64_t>(synchronized_seconds()));
            }
            else if (channel == 3 && construction_delivery_ &&
                     field == aoc::protocol::emit::ConstructionCodec::kProgressRequestField)
                construction_delivery_->answer_progress(cs, client_key, data, pos + payload_bits, pos);
            else if (channel == 3 && node_taxes_ && field == aoc::protocol::emit::NodeTaxCodec::kRequestField)
                node_taxes_->answer_request(cs, addr, client_key, data, pos + payload_bits, pos);
            else if (channel == 3 && node_taxes_ && aoc::config::dev_settings::flag("AOC_VENDOR_TAX_PUSH") &&
                     field == aoc::protocol::emit::NodeTaxCodec::kDetailsRequestField)
                node_taxes_->answer_details_request(cs, addr, client_key, data, pos + payload_bits, pos);
            else if (channel == 3 && node_taxes_ && field == aoc::protocol::emit::NodeTaxCodec::kSetOverrideField)
                node_taxes_->set_override(client_key, stored_.node_roles(cs.char_id).mayor, data, pos + payload_bits, pos);
            else if (channel == 3 && mayor_messages_ && field == aoc::protocol::emit::MayorMessageCodec::kSetField)
                mayor_messages_->set(client_key, stored_.node_roles(cs.char_id).mayor, data, pos + payload_bits, pos);
            else if (channel == 3 && mayor_commissions_ && field == aoc::protocol::emit::MayorCommissionCodec::kRequestField)
                mayor_commissions_->request_hand(cs, addr, client_key, stored_.node_roles(cs.char_id).mayor);
            else if (channel == 3 && mayor_commissions_ && field == aoc::protocol::emit::MayorCommissionCodec::kPurchaseField)
                mayor_commissions_->purchase(client_key, stored_.node_roles(cs.char_id).mayor, data, pos + payload_bits, pos);
            else if (channel == 3 && node_relics_ && aoc::protocol::emit::NodeSummaryCodec::handles_relic_rpc(field))
                handle_relic_rpc(cs, addr, client_key, field, data, data_len, pos, payload_bits);
            else if (channel == 3 && buy_orders_ && field == aoc::protocol::emit::BuyOrderCodec::kOrdersRequestField)
                buy_orders_->request(client_key, cs.char_id, data, pos + payload_bits, pos);
            else if (channel == 3 && buy_orders_ && field == aoc::protocol::emit::BuyOrderCodec::kAddOrderField)
                buy_orders_->add_order(client_key, cs.char_id, stored_.node_roles(cs.char_id).mayor, data, pos + payload_bits, pos);
            else if (channel == 3 && buy_orders_ && field == aoc::protocol::emit::BuyOrderCodec::kFulfilField)
                buy_orders_->fulfil(client_key, cs.char_id, data, pos + payload_bits, pos);
            else if (channel == 3 && marketplace_ && aoc::protocol::emit::MarketplaceCodec::is_request_field(field))
                handle_marketplace_rpc(cs, client_key, field, data, pos + payload_bits, pos);  // 798-803 and 832 (marketplace.inl)
            else if (channel == 3 && node_plots_ && field == aoc::protocol::emit::NodeInventoryCodec::kRequestField) {
                // 805 -> 256 (protocol notes, "805/256
                // layout"): nullopt (not a mayor, or an unknown node) falls
                // through to the same log_unhandled_rpc every other unmet
                // field gets. No push after a 751 -- whichever window the
                // player already has open "re-requests it, or does not,
                // independently" (protocol notes:275-282).
                const auto mayor = stored_.node_roles(cs.char_id).mayor;
                const auto reply = node_plots_->inventory_reply(mayor);
                if (!reply)
                    log_unhandled_rpc(cs, client_key, channel, field, data, data_len, pos, payload_bits);
                else if (!send_controller_rpc(cs, addr, client_key, aoc::protocol::emit::NodeInventoryCodec::kReplyField, *reply))
                    spdlog::warn("[NodeInventory] Reply for {:#x} to {} could not be sent", mayor, client_key);
                else
                    spdlog::info("[NodeInventory] {:#x} -> {}", mayor, client_key);
            }
            else if (channel == 3 && config_.native_mode && !is_relay_mode() && is_warehouse_rpc(field))
                handle_warehouse_rpc(cs, client_key, field, data, pos + payload_bits, pos); // warehouse.inl
            else if (channel == kPawnChannel && config_.native_mode && !is_relay_mode() &&
                     field == aoc::protocol::emit::WarehouseRpcCodec::kFetchWarehouse)
                handle_warehouse_fetch(client_key, data, pos + payload_bits, pos); // warehouse.inl
            else if (config_.native_mode && !is_relay_mode() && is_guild_storage_rpc(channel, field))
                handle_guild_storage_rpc(client_key, field, data, pos + payload_bits, pos); // guild.inl
            else if (channel == 3 && config_.native_mode && !is_relay_mode() &&
                     (field == aoc::protocol::emit::CitizenshipRpcCodec::kSendApplication ||
                      field == aoc::protocol::emit::CitizenshipRpcCodec::kRemoveCitizen ||
                      field == aoc::protocol::emit::CitizenshipRpcCodec::kFulfillDues))
                handle_citizenship_rpc(cs, client_key, field, data, pos + payload_bits, pos); // citizenship.inl
            else if (channel == 3 && config_.native_mode && !is_relay_mode() && mayor_elections_ &&
                     (field == aoc::protocol::emit::MayorElectionRpcCodec::kAddCandidate ||
                      field == aoc::protocol::emit::MayorElectionRpcCodec::kRankedVote))
                handle_mayor_election_rpc(cs, client_key, field, data, pos + payload_bits, pos); // elections.inl
            else if (channel == 3 && config_.native_mode && !is_relay_mode() &&
                     field == aoc::enchanting::EnchantingRpcCodec::kServerEnchantItem)
                enchanting()->on_enchant_request(client_key, data, pos + payload_bits, pos);
            // config_.native_mode && !is_relay_mode(), not node_plots_: 862
            // has nothing to do with plots, and node_plots_ was only ever a
            // proxy for "native mode" here -- the same condition that builds
            // node_plots_ in the first place (start(), above), spelled out
            // directly so replay/relay stays untouched without borrowing an
            // unrelated optional's truthiness to prove it.
            else if (channel == 3 && config_.native_mode && !is_relay_mode() &&
                    field == aoc::protocol::emit::CitizenshipWindowCodec::kRequestField) {
                // 862 -> 209: CitizenshipWindowCodec::own_mayor_window owns
                // the whole decision (mayor == citizen != 0, the id-parse
                // fallback), a citizen gets the dues window, and either has
                // its node's election filled in (citizenship_window_for,
                // elections.inl) -- nullopt falls through to log_unhandled_rpc,
                // same as a non-citizen's 862 always has (docs/re-mayor-and-
                // buildings.md, "862/209 layout").
                const auto roles = stored_.node_roles(cs.char_id);
                const auto window = citizenship_window_for(cs, client_key);
                if (!window)
                    log_unhandled_rpc(cs, client_key, channel, field, data, data_len, pos, payload_bits);
                else if (!send_controller_rpc(cs, addr, client_key, aoc::protocol::emit::CitizenshipWindowCodec::kReplyField,
                                              aoc::protocol::emit::CitizenshipWindowCodec::encode(*window)))
                    spdlog::warn("[Citizenship] Reply to {} could not be sent", client_key);
                else
                    spdlog::info("[Citizenship] {:#x} -> {}", roles.mayor, client_key);
            }
            else if (channel == 3 && field == kServerStartInteractionWithFoliage)
                handle_foliage_interaction(cs, addr, client_key, data, data_len, pos, payload_bits);
            // 1006: the account combat settings the client saved (auto-attack
            // among them), echoed as the controller's CharacterInGameSettings
            // (combat_settings.inl). A relay's server answers its own.
            else if (channel == 3 && config_.native_mode && !is_relay_mode() &&
                     field == kServerUpdateAccountCombatSettings)
                handle_account_combat_settings(cs, client_key, data, data_len, pos, payload_bits);
            else if (channel == 3 && config_.native_mode && !is_relay_mode() && field == kServerSetPvpFlag) {
                if (payload_bits == 1 && pos / 8 < data_len) {
                    aoc::protocol::emit::RpcParameterReader parameters(data, pos + 1, pos);
                    capture_pvp_force(cs, client_key, std::chrono::steady_clock::now());
                    cs.pvp_force_flag = parameters.boolean();
                    cs.pvp_force_sent = false;
                }
            }
            // A ground loot pile's 797, 796 and 439 are routed above, with a
            // corpse's (develop-sync).
            // The group RPCs (features/party/wire/party_rpc_codec.h): the party registry's invite, accept, decline, promote, kick, leave and disband (features/party/net/party_service.h). Native only.
            else if (channel == 3 && config_.native_mode && !is_relay_mode() && aoc::protocol::emit::PartyRpcCodec::handles(field))
                party_service_.on_rpc(client_key, field, data, pos + payload_bits, pos);
            // Modern Ignore/Unignore updates the character-loaded OwnerInfo list; the retail client filters its chat.
            else if (channel == kControllerChannel && config_.native_mode && !is_relay_mode() &&
                     aoc::chat_ignore::ChatIgnoreCodec::handles(field))
                chat_ignore_.on_rpc(client_key, field, data, data_len, pos, pos + static_cast<size_t>(payload_bits),
                                    std::chrono::steady_clock::now());
            // The friend RPCs (features/friends/net/friends_service.h, docs/friends.md): a request, its answer, a removal and the
            // ignore switch. Parameters that do not read are logged like every field nothing answers. Native only.
            else if (channel == 3 && config_.native_mode && !is_relay_mode() && aoc::friends::FriendsCodec::handles(field)) {
                if (!friends_.on_rpc(client_key, field, data, pos + static_cast<size_t>(payload_bits), pos))
                    log_unhandled_rpc(cs, client_key, channel, field, data, data_len, pos, payload_bits);
            }
            // The player trade's RPCs (features/player_trade/wire/trade_rpc_codec.h): a request (812), its answer (813), an offer (1010) and a step (1011), all
            // answered by features/player_trade/net/trade_service.h (docs/player-trade.md:2523-2586). Native only.
            else if (channel == 3 && config_.native_mode && !is_relay_mode() && aoc::player_trade::TradeRpcCodec::handles(field))
                trade_service_.on_rpc(client_key, field, data, pos + payload_bits, pos);
            // The duel RPCs (features/duels/wire/duel_rpc_codec.h): a request (176), its accept (149) and decline (154), a forfeit (160), all on the pawn channel and
            // answered by features/duels/net/duel_service.h (docs/duels.md "No client RPC"). Native only.
            else if (channel == kPawnChannel && config_.native_mode && !is_relay_mode() && aoc::duels::DuelRpcCodec::handles(field))
                duels_.on_rpc(client_key, field, data, pos + payload_bits, pos);
            else if (channel == 3 && config_.native_mode && !is_relay_mode()
                     && field == aoc::protocol::emit::ResurrectionCodec::kServerResponse) {
                if (const auto accepted = aoc::protocol::emit::ResurrectionCodec::response(data, pos + payload_bits, pos))
                    resurrection_.respond(client_key, *accepted);
            }
            // The Destinies window (features/destinies/wire/destiny_codec.h): 528 and 529 are answered with 221 and 222, 901 is accepted. Native only; the replay
            // path logs them as unhandled, as before, and so does a request the service cannot read or answer.
            else if (channel == 3 && config_.native_mode && !is_relay_mode() && aoc::destinies::DestinyCodec::handles(field)) {
                if (!destinies_.on_rpc(client_key, field, data, pos + payload_bits, pos))
                    log_unhandled_rpc(cs, client_key, channel, field, data, data_len, pos, payload_bits);
            }
            else if (channel == 3 && is_gm_rpc(field))
                handle_gm_rpc(cs, addr, client_key, field, data, data_len, pos, payload_bits);
            else
                log_unhandled_rpc(cs, client_key, channel, field, data, data_len, pos, payload_bits);
        }, handler_failed);
        pos = block_end;
    }
}

void GameServer::handle_appearance_toggle(const std::string& client_key, uint32_t field,
                              const uint8_t* data, size_t data_len, size_t pos, uint64_t payload_bits) {
    const bool helmet = field == kServerSetCharacterHelmetVisibility;
    const auto state = character_states_.snapshot(client_key);
    if (!state) return;
    if (payload_bits < 1) {
        spdlog::warn("[Appearance] {} from {} arrived without a parameter",
                     aoc::net::rpc::NetFunctionTable::describe(field), client_key);
        return;
    }
    // The parameter is one bool, but the client declares more payload than
    // that. The whole declared payload is logged until a second capture
    // says what the remaining bits are; the flag itself is the first bit.
    const size_t start = pos;
    const bool visible = ue5::read_bits(data, data_len, pos, 1) != 0;
    std::string bits;
    for (uint64_t i = 0; i < payload_bits && i < 64; ++i) {
        size_t at = start + static_cast<size_t>(i);
        bits += ue5::read_bits(data, data_len, at, 1) ? '1' : '0';
    }
    // The client asks for `false` every single time, five presses in a row
    // on 2026-09-12. Its button is not a latch of its own: it reads the
    // character's authoritative CharacterCustomization, which the server
    // does not replicate yet, so it always believes the piece is still
    // worn and always asks for it to go away. A request for the state the
    // character is already in is therefore read as the toggle the button
    // means, while a request that would genuinely change something is
    // honoured as sent — so this keeps working once the struct is
    // replicated and real values start arriving.
    const auto& id = state->identity.id;
    const bool current = helmet ? state->helmet_visible : state->cape_visible;
    const bool wanted = visible == current ? !current : visible;
    if (helmet) character_states_.set_helmet_visible(id, wanted);
    else character_states_.set_cape_visible(id, wanted);
    stored_.save_preference(id, [&](aoc::net::CharacterPreferences& preferences) {
        (helmet ? preferences.helmet_visible : preferences.cape_visible) = wanted;
    });
    spdlog::info("[Appearance] {} {} {} (asked for {}, {} payload bits: {})", id, helmet ? "helmet" : "cape",
                 wanted ? "shown" : "hidden", visible ? "shown" : "hidden", payload_bits, bits);
    restore_equipment_appearance(id);
}

void GameServer::handle_skill_purchase(ClientState& cs, const sockaddr_in& addr, const std::string& client_key,
                           const uint8_t* data, size_t pos, uint64_t payload_bits) {
    namespace emit = aoc::protocol::emit;
    std::vector<emit::SkillPointAllocationChange> changes;
    try {
        changes = emit::SkillPurchaseCodec::decode(data, pos + static_cast<size_t>(payload_bits), pos);
    } catch (const std::exception& ex) {
        spdlog::warn("[Skills] Build from {} not decoded ({} bits): {}", client_key, payload_bits, ex.what());
        return;
    }
    const auto state = character_states_.snapshot(client_key);
    if (!state) return;
    try {
        // What the design data says against each purchase of this build (abilities/skill_purchase_rules.h): named in
        // the log with AOC_SKILL_PURCHASE_CHECK=log, refused with =enforce (the default), not looked at with =off.
        static const std::string check = aoc::config::dev_settings::choice("AOC_SKILL_PURCHASE_CHECK");
        std::vector<std::string> verdicts(changes.size());
        // The retained ranks the build's refunds leave without what they need: refunded with them, below.
        std::vector<aoc::abilities::RefundedRank> cascaded;
        {
            std::vector<aoc::abilities::HeldRank> held;
            for (const auto& purchase : state->skills) held.push_back({purchase.tree, purchase.rank});
            std::vector<aoc::abilities::BuildChange> build;
            for (const auto& change : changes)
                build.push_back({change.skill_tree.guid, change.skill_rank.guid, change.purchase});
            // Who buys (docs/anticheat.md "Skills"): the class, so another class's tree is refused, the points the level has
            // handed out on the Adventuring clock, and per-clock levels/points for non-Adventuring trees (Weapon_* trees).
            aoc::abilities::PurchaseContext who;
            who.class_name = state->identity.class_name;
            std::map<uint64_t, int> handed_out;
            std::map<uint64_t, int> levels_by_clock;
            std::map<uint64_t, std::map<uint64_t, int>> points_by_clock;
            const auto* universal = skill_tree_catalog().find(aoc::abilities::SkillTreeCatalog::kUniversalTree);
            const uint64_t adventuring_clock = universal ? universal->leveling_type : 0;
            if (adventuring_clock) {
                if (const auto* clock = leveling_catalog().find(adventuring_clock)) {
                    handed_out = clock->skill_points_at(state->identity.level);
                    who.points = &handed_out;
                }
            }
            for (const auto& change : build) {
                const auto* tree = skill_tree_catalog().find_by_id(change.tree);
                if (!tree || !tree->leveling_type || tree->leveling_type == adventuring_clock) continue;
                if (levels_by_clock.count(tree->leveling_type)) continue;
                if (const auto* clock = leveling_catalog().find(tree->leveling_type)) {
                    const uint32_t clock_level = level_on(*state, tree->leveling_type);
                    levels_by_clock.emplace(tree->leveling_type, static_cast<int>(clock_level));
                    points_by_clock.emplace(tree->leveling_type, clock->skill_points_at(clock_level));
                }
            }
            if (!levels_by_clock.empty()) who.levels_by_clock = &levels_by_clock;
            if (!points_by_clock.empty()) who.points_by_clock = &points_by_clock;
            verdicts = aoc::abilities::judge_build(skill_tree_catalog(), static_cast<int>(state->identity.level), held, build,
                                                   check == "enforce", who, &cascaded);
            // One [Suspect] per build that asks for something the data is against, whether AOC_SKILL_PURCHASE_CHECK logs or enforces
            // it (off does not look at purchases at all).
            for (size_t i = 0; i < changes.size() && check != "off"; ++i)
                if (changes[i].purchase && !verdicts[i].empty()) {
                    aoc::anticheat::report(aoc::anticheat::Kind::skill, client_key,
                                           fmt::format("{}: {}", state->identity.name, verdicts[i]));
                    break;
                }
        }
        // Refund invariants are hardening, not the optional purchase diagnostics.
        // judge_build refuses every change when the build refunds a grant.
        bool refund_enforced = false;
        for (size_t i = 0; i < changes.size(); ++i)
            if (!changes[i].purchase && !verdicts[i].empty()) refund_enforced = true;
        const bool enforce = check == "enforce" || refund_enforced;
        if (check == "off" && !refund_enforced) std::fill(verdicts.begin(), verdicts.end(), std::string{});
        std::vector<emit::SkillReplicationCodec::RecordKey> trees;
        // The bought nodes marked bAutoAddToHotbar (docs/abilities.md, "auto_add_to_hotbar"): they go on the bar as
        // the automatic grants do. Until 2026-10-21 only the automatic grants reached the bar, so a bought skill had
        // to be dragged there by hand (#148).
        AutomaticSkillChanges bar_changes;
        for (size_t index = 0; index < changes.size(); ++index) {
            const auto& change = changes[index];
            // A crafted or modified client can send a rank that exists
            // nowhere, or a real rank copied under a tree it does not
            // belong to: character.h's purchase_skill throws on rank or
            // tree 0, and Character::same_rank dedupes purchases on the
            // (rank, tree) pair, so a real rank filed under the wrong
            // tree is stored as a new purchase rather than refused. With
            // 1131 distinct rank ids in the export, that lets a crafted
            // client push one tree's purchases past
            // SkillReplicationCodec::kMaxRanks (256), which throws
            // "Too many purchased skill ranks" on the next send (found
            // live 2026-09-25, docs/open-defects.md). tree_has_rank
            // checks both at once: it refuses rank or tree 0, an
            // invented rank, and a real rank under any tree but its own.
            if (!skill_tree_catalog().tree_has_rank(change.skill_tree.guid, change.skill_rank.guid)) {
                spdlog::warn("[Skills] {} sent rank {:#x} not in tree {:#x}; ignored",
                             client_key, change.skill_rank.guid, change.skill_tree.guid);
                continue;
            }
            std::string skill_label = "?";
            if (const auto skill = skill_tree_catalog().skill_of_rank(change.skill_rank.guid))
                skill_label = skill_tree_catalog().skill_name(*skill);
            if (!verdicts[index].empty()) {
                spdlog::warn("[Skills] {} {} rank {:#x} ({}) in tree {:#x}: {}", state->identity.name,
                             enforce ? "is refused" : "buys, though the data is against it,", change.skill_rank.guid,
                             skill_label, change.skill_tree.guid, verdicts[index]);
                if (enforce) {
                    // The tree's purchases go out again as they are, so the skill window drops what it showed bought.
                    const emit::SkillReplicationCodec::RecordKey refused{change.skill_tree.guid, change.skill_tree.type_id};
                    if (std::none_of(trees.begin(), trees.end(), [&](const auto& known) { return known.guid == refused.guid; }))
                        trees.push_back(refused);
                    continue;
                }
            }
            aoc::world::SkillPurchase purchase{change.skill_rank.guid, change.skill_rank.type_id,
                                               change.skill_tree.guid, change.skill_tree.type_id,
                                               change.leveling_type.guid, change.leveling_type.type_id};
            character_states_.purchase_skill(state->identity.id, purchase, change.purchase);
            // The Destinies' "learn five skills" tasks: a purchase of a rank of this leveling type (a refund takes nothing back).
            if (change.purchase)
                destinies_.on_event(client_key, aoc::destinies::event::with_id(aoc::destinies::DestinyEvent::Kind::SkillTree, change.leveling_type.guid));
            if (change.purchase)
                if (const auto* node = skill_tree_catalog().node_of_rank(change.skill_tree.guid, change.skill_rank.guid);
                    node && node->auto_add_to_hotbar)
                    bar_changes.added.push_back(aoc::abilities::SkillGrant{
                        change.skill_tree.guid, change.skill_tree.type_id, change.skill_rank.guid,
                        change.skill_rank.type_id, change.leveling_type.guid, change.leveling_type.type_id,
                        skill_tree_catalog().ability_of_rank(change.skill_rank.guid), node->name, true,
                        node->level_requirement, node->hotbar_bank, node->hotbar_slot});
            spdlog::info("[Skills] {} {} rank {:#x} ({}) in tree {:#x} (by the skill window)", state->identity.name,
                         change.purchase ? "bought" : "refunded", change.skill_rank.guid, skill_label,
                         change.skill_tree.guid);
            aoc::net::CombatEvent points_line;
            points_line.ev = "points";
            points_line.actor_id = client_key;
            points_line.actor = state->identity.name;
            points_line.ability = skill_label;
            points_line.reason = change.purchase ? "bought" : "refunded";
            aoc::net::CombatLog::instance().emit(std::move(points_line));
            const emit::SkillReplicationCodec::RecordKey tree{change.skill_tree.guid, change.skill_tree.type_id};
            if (std::none_of(trees.begin(), trees.end(), [&](const auto& known) { return known.guid == tree.guid; }))
                trees.push_back(tree);
        }
        // A refund takes the ranks that stood on it along (#153). The skill window lets a player unpick a rank
        // while what stands on it stays picked; refusing that build put the whole tree back as it was. The
        // stored row carries the type ids the refund is filed under, and its tree is already in `trees`. The
        // build as applied, not as it stood: with AOC_SKILL_PURCHASE_CHECK=log a rank this build bought can be one.
        if (!cascaded.empty())
            if (const auto applied = character_states_.snapshot(client_key))
                for (const auto& lost : cascaded)
                    for (const auto& held : applied->skills) {
                        if (held.tree != lost.held.tree || held.rank != lost.held.rank) continue;
                        character_states_.purchase_skill(state->identity.id, held, false);
                        std::string skill_label = "?";
                        if (const auto skill = skill_tree_catalog().skill_of_rank(held.rank))
                            skill_label = skill_tree_catalog().skill_name(*skill);
                        spdlog::info("[Skills] {} refunded rank {:#x} ({}) in tree {:#x} with the refund it stood on: {}",
                                     state->identity.name, held.rank, skill_label, held.tree, lost.reason);
                        break;
                    }
        if (const auto updated = character_states_.snapshot(client_key)) {
            // A Melody's rank grants the ability, not its infinite Self carrier
            // (CacheDB FSkillRankRecord Bard_Music_Leech -> Bard_Music_Cathartic;
            // docs/bard-music-lifecycle.md). Refunds must end that independent
            // SongGroup use too. Compare the final build, after cascading refunds:
            // another retained rank or a refund/rebuy in this request keeps it.
            const auto music = cs.music_use ? cs.music_use->ability : cs.music_ability;
            const auto grants_music = [&](const auto& purchase) {
                return skill_tree_catalog().tree_has_rank(purchase.tree, purchase.rank)
                    && skill_tree_catalog().ability_of_rank(purchase.rank) == music;
            };
            if (music && std::any_of(state->skills.begin(), state->skills.end(), grants_music)
                && std::none_of(updated->skills.begin(), updated->skills.end(), grants_music)) {
                if (cs.music_use) finish_music_use(cs, addr, client_key);
                else end_ability(cs, addr, client_key, music);
            }
            end_refunded_toggles(cs, addr, client_key, state->skills, *updated);
            stored_.save_build(updated->identity.id);
        }
        for (const auto& tree : trees) send_skill_purchases(cs, addr, client_key, tree);
        // `GetSkillPurchased` reads the held ranks through the skill trees
        // itself now (develop's `skill_purchased`, `set_skill_of_rank`):
        // playtest's copy of skill ids on the sheet is gone (develop-sync,
        // semantic S10), so there is nothing to bring up to date here.
        resend_known_abilities(cs, addr, client_key, "a skill purchase");
        // After the abilities, as the weapon-level path orders it: the bar's slots name them.
        if (bar_changes.any())
            if (const auto updated = character_states_.snapshot(client_key))
                if (apply_automatic_bar_changes(*updated, bar_changes)) push_actionbar(cs, addr, client_key, *updated);
    } catch (const std::exception& ex) {
        // tree_has_rank already keeps every known throw in purchase_skill
        // and skill_purchases from happening; this is a backstop against
        // whatever it does not, the same way the decode above is guarded.
        spdlog::warn("[Skills] Build from {} not applied: {}", client_key, ex.what());
    }
}

bool GameServer::holds(const aoc::world::CharacterSnapshot& state, const aoc::abilities::SkillGrant& grant) {
    return std::any_of(state.skills.begin(), state.skills.end(),
                       [&](const auto& purchase) { return purchase.rank == grant.rank && purchase.tree == grant.tree; });
}

aoc::world::SkillPurchase GameServer::purchase_of(const aoc::abilities::SkillGrant& grant) {
    return aoc::world::SkillPurchase{grant.rank, grant.rank_type, grant.tree, grant.tree_type,
                                     grant.leveling, grant.leveling_type};
}

std::vector<aoc::abilities::SkillGrant> GameServer::grant_missing(const aoc::world::CharacterSnapshot& state,
                                                      const std::vector<aoc::abilities::SkillGrant>& grants,
                                                      uint32_t level) {
    std::vector<aoc::abilities::SkillGrant> added;
    for (const auto& grant : grants) {
        if (holds(state, grant)) continue;
        character_states_.purchase_skill(state.identity.id, purchase_of(grant), true);
        added.push_back(grant);
        spdlog::info("[Skills] {} is granted {} (rank {:#x}, level {})", state.identity.name,
                     grant.skill_name, grant.rank, level);
    }
    return added;
}

GameServer::AutomaticSkillChanges GameServer::reconcile_automatic_skills(const aoc::world::CharacterSnapshot& state) {
    AutomaticSkillChanges changes;
    const auto& catalog = skill_tree_catalog();
    if (catalog.empty()) return changes;
    const auto& class_name = state.identity.class_name;
    auto reachable = catalog.automatic_ranks_for_character(class_name, static_cast<int>(state.identity.level));
    auto every = catalog.automatic_ranks_for_character(class_name, std::numeric_limits<int>::max());
    // The Fishing tree's own automatic ranks -- Cast Fishing Pole, the survey pylon, the sport-fishing
    // cast -- for every character, on its Fishing level (fishing.inl, docs/fishing.md "The cast is known").
    add_fishing_tree_ranks(state, reachable, every);
    if (every.empty()) {
        spdlog::debug("[Skills] No automatic ranks in the {} tree", class_name);
        return changes;
    }
    return reconcile_against(state, reachable, every, state.identity.level);
}

GameServer::AutomaticSkillChanges GameServer::reconcile_against(const aoc::world::CharacterSnapshot& state,
                                        const std::vector<aoc::abilities::SkillGrant>& reachable,
                                        const std::vector<aoc::abilities::SkillGrant>& every,
                                        uint32_t level) {
    AutomaticSkillChanges changes;
    changes.added = grant_missing(state, reachable, level);
    for (const auto& grant : every) {
        if (std::any_of(reachable.begin(), reachable.end(),
                        [&](const auto& within) { return within.rank == grant.rank; }))
            continue;
        if (!holds(state, grant)) continue;
        character_states_.purchase_skill(state.identity.id, purchase_of(grant), false);
        changes.removed.push_back(grant);
        spdlog::info("[Skills] {} loses {} (rank {:#x}, below level {})", state.identity.name,
                     grant.skill_name, grant.rank, grant.level_requirement);
    }
    if (changes.any()) stored_.save_build(state.identity.id);
    return changes;
}

uint32_t GameServer::level_on(const aoc::world::CharacterSnapshot& state, uint64_t leveling_type) {
    const auto* type = leveling_catalog().find(leveling_type);
    if (!type) return 1;
    const auto earned = state.leveling_experience.find(leveling_type);
    return type->level_for(earned == state.leveling_experience.end() ? 0 : earned->second);
}

void GameServer::reconcile_weapon_skills(ClientState& cs, const sockaddr_in& addr, const std::string& client_key,
                             const aoc::world::CharacterSnapshot& state, const std::string& skill_line) {
    const auto& catalog = skill_tree_catalog();
    if (catalog.empty() || skill_line.empty()) return;
    const auto* tree = catalog.find(skill_line);
    if (!tree) {
        spdlog::debug("[Skills] No skill tree named {}", skill_line);
        return;
    }
    // level_on reads state.leveling_experience, which restore_leveling
    // fills once at login; a session that never read it computes level 1
    // for a character that may hold ranks far above it, and reconciling
    // against that takes them back and saves the stripped build and bar
    // over what is actually stored (docs/persistence.md).
    if (!stored_.leveling_restored(state.identity.id)) {
        spdlog::warn("[Skills] {} was never restored this session; the {} weapon tree is not reconciled",
                    state.identity.id, skill_line);
        return;
    }
    const auto level = level_on(state, tree->leveling_type);
    const auto changes = reconcile_against(
        state, catalog.automatic_ranks_for_weapon(skill_line, static_cast<int>(level)),
        catalog.automatic_ranks_for_weapon(skill_line, std::numeric_limits<int>::max()), level);
    if (!changes.any()) return;
    const bool bar_changed = apply_automatic_bar_changes(state, changes);
    // At login the stored build goes out in one piece a moment later, so
    // sending the tree here would only send it twice.
    if (!cs.stored_skills_sent) return;
    for (const auto& touched : trees_of(changes)) send_skill_purchases(cs, addr, client_key, touched);
    resend_known_abilities(cs, addr, client_key, "a weapon level change");
    if (bar_changed) push_actionbar(cs, addr, client_key, state);
}

aoc::protocol::emit::ActionbarSlot GameServer::hotbar_slot_for(
        const aoc::abilities::SkillGrant& grant,
        const std::vector<aoc::protocol::emit::ActionbarSlot>& bar) {
    aoc::protocol::emit::ActionbarSlot slot;
    slot.use_type = 2; // EActionbarUseType: a skill
    slot.ability_id = grant.ability;
    slot.skill_rank_id = grant.rank;
    slot.bank = static_cast<int32_t>(std::max(grant.hotbar_bank - 1, 0));
    slot.slot = static_cast<int32_t>(std::max(grant.hotbar_slot - 1, 0));
    slot.slot = aoc::net::free_bar_slot(bar, slot.bank, slot.slot);
    return slot;
}

bool GameServer::apply_automatic_bar_changes(const aoc::world::CharacterSnapshot& state,
                                 const AutomaticSkillChanges& changes) {
    // `changes` came from reconciling the character's own skill build.
    // If that build never actually loaded this session (the skills
    // store, not just the bar's own), every automatic rank looks newly
    // granted, and pushing that onto a bar whose own restore did
    // succeed would save it -- over a bar that already had those
    // grants placed where the player put them (docs/persistence.md).
    if (!stored_.skills_restored(state.identity.id)) {
        spdlog::warn("[Actionbar] {} was never restored this session; automatic bar changes are not applied",
                    state.identity.id);
        return false;
    }
    auto& bar = stored_.bar(state.identity.id);
    bool touched = false;
    for (const auto& grant : changes.removed) {
        const auto at = std::remove_if(bar.begin(), bar.end(), [&](const auto& held) {
            return held.skill_rank_id == grant.rank || (grant.ability && held.ability_id == grant.ability);
        });
        if (at == bar.end()) continue;
        bar.erase(at, bar.end());
        touched = true;
        spdlog::info("[Actionbar] {} comes off the bar of {}", grant.skill_name, state.identity.name);
    }
    for (const auto& grant : changes.added) {
        if (!grant.auto_add_to_hotbar || !grant.ability) continue;
        if (std::any_of(bar.begin(), bar.end(),
                        [&](const auto& held) { return held.ability_id == grant.ability; }))
            continue;
        bar.push_back(hotbar_slot_for(grant, bar));
        touched = true;
        spdlog::info("[Actionbar] {} goes on the bar of {}", grant.skill_name, state.identity.name);
    }
    if (!touched) return false;
    std::sort(bar.begin(), bar.end(), [](const auto& left, const auto& right) {
        return left.bank != right.bank ? left.bank < right.bank : left.slot < right.slot;
    });
    stored_.save_actionbar(state.identity.id);
    return true;
}

std::optional<aoc::protocol::emit::ActionbarSlot> GameServer::drop_crate_button(const std::string& character_id) {
    // An unread bar looks empty: the button would be sent onto a slot the player holds (docs/persistence.md), so the guard of apply_automatic_bar_changes stands here too.
    if (!stored_.actionbar_restored(character_id)) {
        spdlog::warn("[Actionbar] {} was never restored this session; the Drop Crate button is not sent", character_id);
        return std::nullopt;
    }
    // Asked, not stored: retail does not keep the auto-grant (docs/trading.md "The Drop Crate button").
    const auto slot = aoc::net::drop_crate_bar_slot(stored_.bar(character_id));
    // A bank 2 held to its last slot has no place for it, and none past it is sent (actionbar_placement.h): one info line, no 213.
    if (!slot && aoc::net::drop_crate_bar_is_full(stored_.bar(character_id)))
        spdlog::info("[Actionbar] the bar of {} has no free slot for Drop Crate; the button is not sent", character_id);
    return slot;
}

bool GameServer::send_drop_crate_button(ClientState& cs, const sockaddr_in& addr, const std::string& client_key,
                                        const aoc::protocol::emit::ActionbarSlot& slot) {
    // The one slot as it is, no firing_slot: the captured row is use type 1, instigator 0 (Player), the ability alone (Inventory__aoc_inventory_CRAFT_item_Commodity_CRATE.txt:38).
    return send_controller_rpc(cs, addr, client_key, kClientReceiveActionbar,
                               aoc::protocol::emit::ActionbarCodec::slot_payload({slot}, true)).has_value();
}

aoc::net::DropCrateBracketed<bool> GameServer::bracket_crate_add(ClientState& cs, const sockaddr_in& addr, const std::string& client_key,
                                                                 const std::string& character_id, const std::function<bool()>& add) {
    // Asked once, so both 213s carry one slot, and only asked: nothing is stored (drop_crate_button). The order is the helper's.
    return aoc::net::bracket_with_drop_crate_button(
        drop_crate_button(character_id),
        [&](const aoc::protocol::emit::ActionbarSlot& slot) { return send_drop_crate_button(cs, addr, client_key, slot); }, add);
}

std::vector<aoc::protocol::emit::SkillReplicationCodec::RecordKey>
GameServer::trees_of(const AutomaticSkillChanges& changes) {
    std::vector<aoc::protocol::emit::SkillReplicationCodec::RecordKey> trees;
    const auto note = [&trees](const aoc::abilities::SkillGrant& grant) {
        if (std::none_of(trees.begin(), trees.end(), [&](const auto& known) { return known.guid == grant.tree; }))
            trees.push_back({grant.tree, grant.tree_type});
    };
    for (const auto& grant : changes.added) note(grant);
    for (const auto& grant : changes.removed) note(grant);
    return trees;
}

void GameServer::refresh_weapon_levels(ClientState& cs, const sockaddr_in& addr, const std::string& client_key) {
    if (!cs.bot && !cs.stored_skills_sent) return;
    // Asked every heartbeat and nearly always unchanged: compared on the seat, and a whole snapshot copied only when a
    // weapon's experience moved (perf on the live server, 2026-11-04).
    const auto moved = character_states_.read(client_key, [&](const aoc::world::Character& character) {
        return character.leveling_experience() != cs.leveling_seen;
    });
    if (!moved || !*moved) return;
    const auto state = character_states_.snapshot(client_key);
    if (!state) return;
    // A bot never gets the stored skills, which seed what this compares against: its first look seeds it, plays nothing.
    if (cs.seed_leveling_baseline(state->identity.level, state->leveling_experience)) return;
    if (state->leveling_experience == cs.leveling_seen) return;
    for (const auto& [leveling_type, experience] : state->leveling_experience) {
        const auto seen = cs.leveling_seen.find(leveling_type);
        if (seen != cs.leveling_seen.end() && seen->second == experience) continue;
        stored_.save_leveling(state->identity.id, leveling_type, experience);
        const auto* type = leveling_catalog().find(leveling_type);
        spdlog::info("[Leveling] {} is at {} experience on {} (level {})", state->identity.name, experience,
                     type ? type->name : "an unknown type", level_on(*state, leveling_type));
        if (type)
            play_leveling_type_level_up(cs, addr, client_key, *state, *type,
                                        seen == cs.leveling_seen.end() ? 0 : seen->second, experience);
    }
    cs.leveling_seen = state->leveling_experience;
    reconcile_weapon_skills(cs, addr, client_key, *state, cs.weapon_skill_line);
}

void GameServer::refresh_automatic_skills(ClientState& cs, const sockaddr_in& addr, const std::string& client_key) {
    if (!cs.bot && !cs.stored_skills_sent) return;
    // Asked every heartbeat: the level is read off the seat, and a whole snapshot copied only when it moved (perf on the
    // live server, 2026-11-04).
    const auto level = character_states_.read(client_key, [](const aoc::world::Character& character) {
        return character.identity().level;
    });
    if (!level || *level == cs.skills_granted_at_level) return;
    const auto state = character_states_.snapshot(client_key);
    if (!state) return;
    // The same for a bot's level: seeded on its first look, so a level it already had plays no level-up.
    if (cs.seed_leveling_baseline(state->identity.level, state->leveling_experience)) return;
    if (state->identity.level == cs.skills_granted_at_level) return;
    // Every Adventuring grant lands in identity.level -- a kill, a craft or
    // a claim, a commission, a story quest, `!setlevel` -- and this is where
    // the heartbeat sees it change, so a higher level plays the level-up
    // aura here (bug #10: the banner, from the experience map, showed
    // without it). The level seen at login is seeded, so a login plays
    // nothing; a lower level plays nothing either. The new level is marked
    // seen before the effect, which never throws: the cosmetic RPC can
    // neither replay on every heartbeat nor hold back the skill refresh.
    const auto seen = cs.skills_granted_at_level;
    cs.skills_granted_at_level = state->identity.level;
    // A higher level fills every pool, as retail does (the user, from retail
    // play, 2026-10-11; no capture holds an Adventuring level-up,
    // docs/remote-players.md:503). The sheet raised the maxima with the XP;
    // replicate_character_state sends the vitals, later in this heartbeat or, while the combat loop is behind, the next
    // (net/connection/upkeep_cadence.h).
    if (aoc::world::level_rise(seen, state->identity.level) && !state->dead)
        character_states_.fill_vitals(state->identity.id);
    play_level_up(cs, addr, client_key, *state, aoc::protocol::emit::ExperienceReplicationCodec::kAdventuring,
                  "Adventuring", seen, state->identity.level,
                  fmt::format(", at {} experience", state->experience.total));
    if (!cs.bot && guild_service_)
        guild_service_->on_level_changed(state->identity.id,
                                         static_cast<uint8_t>(std::min<uint32_t>(state->identity.level, 255)));
    const auto changes = reconcile_automatic_skills(*state);
    if (!changes.any()) return;
    for (const auto& tree : trees_of(changes)) send_skill_purchases(cs, addr, client_key, tree);
    // The level the character is at is what the tree's automatic
    // abilities gate on, so a level change is a loadout change.
    resend_known_abilities(cs, addr, client_key, "a level change");
    if (apply_automatic_bar_changes(*state, changes)) push_actionbar(cs, addr, client_key, *state);
}

void GameServer::sync_granted_passives(ClientState& cs, const std::string& client_key) {
    if (!aoc::net::passives_can_move(cs.bot, cs.stored_skills_sent, cs.character_replication.ready())) return;
    // Fast dirty check under read lock: skip owned-rank copy and set rebuild when neither character
    // revision nor active weapon skill line changed (Rule 14 upkeep hot path).
    struct Who { uint64_t revision = 0; bool unchanged = false; std::vector<aoc::net::OwnedRank> owned; std::string name; bool dead = false; };
    const auto state = character_states_.read(client_key, [&](const aoc::world::Character& character) {
        Who who;
        who.revision = character.revision();
        who.dead = character.dead();
        if (who.revision == cs.passives_synced_revision && cs.weapon_skill_line == cs.passives_synced_weapon) {
            who.unchanged = true;
            return who;
        }
        who.name = character.identity().name;
        who.owned.reserve(character.skills().size());
        for (const auto& purchase : character.skills()) who.owned.push_back({purchase.tree, purchase.rank});
        return who;
    });
    if (!state || state->unchanged) return;
    // A weapon tree's picks stand only while that weapon is drawn: 82 of
    // its 85 ranks have the same id in all fourteen weapon trees, so a
    // Sword pick used to stand while the character held an Axe (Weapon pass
    // round 3). Class and Universal ranks always stand.
    std::set<uint64_t> wanted;
    for (const auto& held : aoc::net::ranks_standing(skill_tree_catalog(), state->owned, cs.weapon_skill_line))
        if (const auto* rank = skill_tree_catalog().rank_by_id(held.rank))
            if (rank->effect && effects().stands_as_passive(rank->effect)) wanted.insert(rank->effect);
    if (wanted == cs.passives_standing) {
        cs.passives_synced_revision = state->revision;
        cs.passives_synced_weapon = cs.weapon_skill_line;
        return;
    }
    const auto actor = character_actor(client_key);
    const auto named = [this](uint64_t effect) {
        const auto* record = effect_records().find_by_id(effect);
        return record ? record->name : std::to_string(effect);
    };
    cs.passives_standing = aoc::net::settle_passives(state->dead, wanted, cs.passives_standing,
        [&](uint64_t effect) {
            if (!effects().grant(client_key, actor, effect)) return false;
            spdlog::info("[Skills] {} holds {} as a passive", state->name, named(effect));
            return true;
        },
        [&](uint64_t effect) {
            if (effects().revoke(actor, effect))
                spdlog::info("[Skills] {} no longer holds {}", state->name, named(effect));
        });
    if (cs.passives_standing == wanted) {
        cs.passives_synced_revision = state->revision;
        cs.passives_synced_weapon = cs.weapon_skill_line;
    }
}

void GameServer::sync_guild_effects(ClientState& cs, const std::string& client_key) {
    if (!aoc::net::passives_can_move(cs.bot, cs.stored_skills_sent, cs.character_replication.ready())) return;
    // Fast dirty check under read lock: skip guild lookup and wanted-map construction when neither
    // the guild registry nor the character revision changed since the last settled sync.
    const uint64_t guild_rev = guild_registry_.revision();
    struct Who { uint64_t char_rev = 0; bool unchanged = false; std::string id, name; bool dead = false; };
    const auto state = character_states_.read(client_key, [&](const aoc::world::Character& character) {
        Who who;
        who.char_rev = character.revision();
        who.dead = character.dead();
        if (guild_rev == cs.guild_effects_synced_revision && who.char_rev == cs.guild_effects_synced_char_revision) {
            who.unchanged = true;
            return who;
        }
        who.id = character.identity().id;
        who.name = character.identity().name;
        return who;
    });
    if (!state || state->unchanged) return;
    const auto wanted = aoc::guilds::guild_effects_wanted(guild_catalog_ ? &*guild_catalog_ : nullptr,
                                                          guild_registry_.guild_of(state->id),
                                                          [this](uint64_t effect) { return effects().stands_as_passive(effect); });
    if (wanted == cs.guild_effects_standing) {
        if (!state->dead) {
            cs.guild_effects_synced_revision = guild_rev;
            cs.guild_effects_synced_char_revision = state->char_rev;
        }
        return;
    }
    const auto actor = character_actor(client_key);
    const auto named = [this](uint64_t effect) {
        const auto* record = effect_records().find_by_id(effect);
        return record ? record->name : std::to_string(effect);
    };
    cs.guild_effects_standing = aoc::guilds::settle_guild_effects(state->dead, wanted, cs.guild_effects_standing,
        [&](uint64_t effect, int stacks) {
            if (!effects().grant(client_key, actor, effect, stacks)) return false;
            spdlog::info("[Guild] {} holds {} x{} from the guild's skills", state->name, named(effect), stacks);
            return true;
        },
        [&](uint64_t effect) {
            if (effects().revoke(actor, effect))
                spdlog::info("[Guild] {} no longer holds {}", state->name, named(effect));
        });
    if (!state->dead && cs.guild_effects_standing == wanted) {
        cs.guild_effects_synced_revision = guild_rev;
        cs.guild_effects_synced_char_revision = state->char_rev;
    }
}

void GameServer::sync_set_bonus_effects(ClientState& cs, const std::string& client_key) {
    if (!equipment_service_) return;
    // Same guard as sync_granted_passives: an effect lands only on a pawn the client knows (granted_passives.h).
    if (!aoc::net::passives_can_move(cs.bot, cs.stored_skills_sent, cs.character_replication.ready())) return;
    // Id and the death flag are all the fast path reads of the character (asked every upkeep pass: skip the
    // EquipmentService set copy and name copy whenever gear generation is settled while alive).
    struct Who { std::string id; bool dead; };
    const auto state = character_states_.read(client_key, [](const aoc::world::Character& character) {
        return Who{character.identity().id, character.dead()};
    });
    if (!state) return;
    // The gear's stats moved since the last pass: the standing effects read their amounts off the old gear and go on
    // again against the new one (settle_set_bonus; #785).
    const auto generation = equipment_service_->set_bonus_generation_for(state->id);
    if (!state->dead && generation == cs.set_bonus_generation && (generation != 0 || cs.set_bonus_standing.empty()))
        return;
    // The set is filed under the character id, not the connection key (character_equipment_sync.cpp).
    const auto wanted = equipment_service_->set_bonus_effects_for(state->id);
    if (wanted == cs.set_bonus_standing && generation == cs.set_bonus_generation) return;
    const auto name = character_states_.name_of(client_key).value_or(state->id);
    const auto actor = character_actor(client_key);
    const auto named = [this](uint64_t effect) {
        const auto* record = effect_records().find_by_id(effect);
        return record ? record->name : std::to_string(effect);
    };
    cs.set_bonus_standing = aoc::net::settle_set_bonus(state->dead, generation != cs.set_bonus_generation, wanted,
                                                      cs.set_bonus_standing,
        [&](uint64_t effect) {
            if (!effects().grant(client_key, actor, effect)) return false;
            spdlog::info("[SetBonus] {} holds {}", name, named(effect));
            return true;
        },
        [&](uint64_t effect) {
            if (effects().revoke(actor, effect))
                spdlog::info("[SetBonus] {} no longer holds {}", name, named(effect));
        });
    // A corpse is owed the pass until revived; also wait to stamp generation if a grant failed partway.
    if (!state->dead && cs.set_bonus_standing == wanted) cs.set_bonus_generation = generation;
}

const aoc::net::StatGrantedEffects& GameServer::stat_granted_effects() {
    if (!stat_granted_effects_) {
        try {
            stat_granted_effects_ = aoc::net::StatGrantedEffects::load(config_.design_directory / aoc::net::StatGrantedEffects::kFile);
        } catch (const std::exception& error) {
            spdlog::warn("[Stats] {} unreadable, no stat grants a passive: {}", aoc::net::StatGrantedEffects::kFile, error.what());
            stat_granted_effects_.emplace();
        }
        spdlog::info("[Stats] {} stat-granted passive(s) read, {} row(s) left to their own code or not read",
                     stat_granted_effects_->rows().size(), stat_granted_effects_->skipped());
    }
    return *stat_granted_effects_;
}

void GameServer::sync_stat_granted_effects(ClientState& cs, const std::string& client_key) {
    // Same guard as sync_granted_passives: an effect lands only on a pawn the client knows (granted_passives.h).
    if (!aoc::net::passives_can_move(cs.bot, cs.stored_skills_sent, cs.character_replication.ready())) return;
    const auto& catalog = stat_granted_effects();
    if (catalog.rows().empty()) return;
    // Fast dirty check under read lock: skip linear sheet_stats scans and std::set construction when
    // character.revision() has not advanced since the last settled sync (mirrors sync_granted_passives).
    struct Who { uint64_t revision = 0; bool unchanged = false; std::string name; bool dead = false; std::set<uint64_t> wanted; };
    constexpr uint64_t kLifestealStat = 0x5429e46668ed0ec7ULL;
    constexpr uint64_t kLifestealPassive = 0x5429e46669420ec9ULL;
    const auto state = character_states_.read(client_key, [&](const aoc::world::Character& character) {
        Who who;
        who.revision = character.revision();
        who.dead = character.dead();
        if (who.revision == cs.stat_granted_synced_revision) {
            who.unchanged = true;
            return who;
        }
        const auto& sheet = character.sheet_stats();
        const auto& moved = character.effect_stats();
        auto wanted = catalog.wanted([&](uint64_t stat) {
            const auto it = std::find_if(sheet.begin(), sheet.end(), [&](const auto& value) { return value.stat_id == stat; });
            if (it != sheet.end() && it->value > 0.0f) return it->value;
            for (const auto& row : catalog.rows()) {
                if (row.stat_id != stat) continue;
                const auto moved_it = moved.find(row.stat);
                if (moved_it != moved.end()) return moved_it->second;
            }
            return it == sheet.end() ? 0.0f : it->value;
        });
        const auto ls_sheet = std::find_if(sheet.begin(), sheet.end(), [&](const auto& value) { return value.stat_id == kLifestealStat; });
        const auto ls_moved = moved.find("Lifesteal");
        if ((ls_sheet != sheet.end() && ls_sheet->value > 0.0f) || (ls_moved != moved.end() && ls_moved->second > 0.0f))
            wanted.insert(kLifestealPassive);
        who.name = character.identity().name;
        who.wanted = std::move(wanted);
        return who;
    });
    if (!state || state->unchanged) return;
    const auto& wanted = state->wanted;
    if (wanted == cs.stat_granted_standing) {
        if (!state->dead) cs.stat_granted_synced_revision = state->revision;
        return;
    }
    const auto actor = character_actor(client_key);
    const auto named = [this](uint64_t effect) {
        const auto* record = effect_records().find_by_id(effect);
        return record ? record->name : std::to_string(effect);
    };
    cs.stat_granted_standing = aoc::net::settle_passives(state->dead, wanted, cs.stat_granted_standing,
        [&](uint64_t effect) {
            if (!effects().grant(client_key, actor, effect)) return false;
            spdlog::info("[Stats] {} holds {}: its stat is above 0", state->name, named(effect));
            return true;
        },
        [&](uint64_t effect) {
            if (effects().revoke(actor, effect))
                spdlog::info("[Stats] {} no longer holds {}", state->name, named(effect));
        });
    if (!state->dead && cs.stat_granted_standing == wanted) cs.stat_granted_synced_revision = state->revision;
}

void GameServer::park_relog_effects(const std::string& character_id, const std::string& client_key) {
    // AOC_RELOG_EFFECTS (docs/dev-settings.md): runs, the default -- the clock runs on while the character is away
    // (INFERRED, world/parked_effects.h); paused -- it keeps what it had left at the logout; off -- nothing is parked and a
    // relog takes every such buff off, as before the fix. Read once.
    static const std::string mode = aoc::config::dev_settings::choice("AOC_RELOG_EFFECTS");
    if (mode == "off") return;
    parked_effects_.set_offline_clock(mode == "paused" ? aoc::world::OfflineClock::Paused : aoc::world::OfflineClock::Runs);
    const auto state = character_states_.snapshot(client_key);
    if (!state) return;
    const auto now = aoc::world::EffectClock::now();
    const auto persists_relog = [this](uint64_t record) {
        const auto* found = effect_records().find_by_id(record);
        return found && found->persists_relog;
    };
    parked_effects_.park(character_id, client_key, state->status_effects, persists_relog, now);
    // A custom item's toggle (the Scroll of Ascension) has no end, which `keeps` leaves alone: it is parked as the ability and the
    // item it came from, and put on again at the login (`restore_custom_xp`, `ParkedEffects::CustomXp`).
    for (const auto& consumed : state->consumed_items) {
        if (consumed.xp_multiplier == 1.0) continue;
        const bool stands = std::any_of(state->status_effects.begin(), state->status_effects.end(), [&](const aoc::world::StatusEffect& on) {
            return on.source_ability == consumed.ability_id && !on.removed && !on.removal_completed &&
                   !(on.expires.time_since_epoch().count() && on.expires <= now);
        });
        if (!stands) continue;
        parked_effects_.park_custom(character_id, {consumed.ability_id, consumed.item_id});
        break;
    }
    std::string parked;
    for (const auto& on : state->status_effects)
        if (aoc::world::ParkedEffects::keeps(on, persists_relog(on.record), now))
            parked += fmt::format("{}{} ({:.0f}s left)", parked.empty() ? "" : ", ", on.name,
                                  std::chrono::duration<double>(on.expires - now).count());
    if (!parked.empty())
        spdlog::info("[Effects] {} leaves the world with {}: kept for the next login ({} clock)", state->identity.name,
                     parked, mode == "paused" ? "a paused" : "a running");
}

void GameServer::restore_parked_effects(ClientState& cs, const std::string& client_key) {
    if (cs.char_id.empty() || !parked_effects_.waiting(cs.char_id)) return;
    if (!aoc::net::passives_can_move(cs.bot, cs.stored_skills_sent, cs.character_replication.ready())) return;
    const auto state = character_states_.snapshot(client_key);
    if (!state || state->dead) return;
    const auto actor = character_actor(client_key);
    const auto now = aoc::world::EffectClock::now();
    for (auto& entry : parked_effects_.take(cs.char_id, client_key, now)) {
        const auto name = entry.name;
        const double left = std::chrono::duration<double>(entry.expires - now).count();
        if (effects().put_back(client_key, actor, std::move(entry), now))
            spdlog::info("[Effects] {} comes back with {} ({:.0f}s left)", state->identity.name, name, left);
        else
            spdlog::warn("[Effects] {} comes back without {}: it could not be put back on", state->identity.name, name);
    }
    if (const auto custom = parked_effects_.take_custom(cs.char_id)) restore_custom_xp(cs, *state, *custom);
}

void GameServer::send_stored_skills(ClientState& cs, const sockaddr_in& addr, const std::string& client_key,
                        const aoc::world::CharacterSnapshot& snapshot) {
    if (cs.stored_skills_sent) return;
    cs.stored_skills_sent = true;
    cs.seed_leveling_baseline(snapshot.identity.level, snapshot.leveling_experience);
    apply_automatic_bar_changes(snapshot, reconcile_automatic_skills(snapshot));
    auto current = character_states_.snapshot(client_key);
    // #1847: a weapon tree the purchase rules refuse (bought through the ESC-save hole, or over its points) is reset whole
    // at login, the owner's decision 2026-12-07: its points are free again, the player spends them anew. The client counts
    // points from the held ranks (docs/abilities.md "Skill points matter"), so removing the ranks is the refund.
    std::vector<aoc::protocol::emit::SkillReplicationCodec::RecordKey> reset_trees;   // sent below even when emptied
    if (current && aoc::config::dev_settings::choice("AOC_SKILL_PURCHASE_CHECK") == "enforce") {
        std::vector<aoc::abilities::HeldRank> held;
        std::map<uint64_t, std::map<uint64_t, int>> points_by_clock;
        for (const auto& purchase : current->skills) {
            held.push_back({purchase.tree, purchase.rank});
            const auto* tree = skill_tree_catalog().find_by_id(purchase.tree);
            if (!tree || !tree->leveling_type || points_by_clock.count(tree->leveling_type)) continue;
            if (const auto* clock = leveling_catalog().find(tree->leveling_type))
                points_by_clock.emplace(tree->leveling_type, clock->skill_points_at(level_on(*current, tree->leveling_type)));
        }
        for (const auto& reset : aoc::abilities::weapon_tree_resets(skill_tree_catalog(), held, points_by_clock)) {
            std::string names;
            uint64_t tree_type = 0;
            for (const auto& removed : reset.removed)
                for (const auto& purchase : current->skills)
                    if (purchase.tree == removed.tree && purchase.rank == removed.rank) {
                        character_states_.purchase_skill(current->identity.id, purchase, false);
                        tree_type = purchase.tree_type;
                        const auto skill = skill_tree_catalog().skill_of_rank(purchase.rank);
                        names += fmt::format("{}{}", names.empty() ? "" : ", ",
                                             skill ? skill_tree_catalog().skill_name(*skill) : fmt::format("{:#x}", purchase.rank));
                        break;
                    }
            int64_t points = 0;
            for (const auto& [type, quantity] : reset.points) points += quantity;
            const auto* tree = skill_tree_catalog().find_by_id(reset.tree);
            spdlog::warn("[SkillReset] {} ({}) weapon tree {} ({:#x}) reset: {}; {} nodes removed ({}), {} points returned",
                         current->identity.name, current->identity.id, tree ? tree->name : "?", reset.tree, reset.reason,
                         reset.removed.size(), names, points);
            reset_trees.push_back({reset.tree, tree_type});
        }
        if (!reset_trees.empty()) {
            stored_.save_build(current->identity.id);
            current = character_states_.snapshot(client_key);
        }
    }
    const aoc::world::CharacterSnapshot& state = current ? *current : snapshot;
    // Staged login repair: report only. Never remove stored ranks or alter the
    // hotbar here until the minimized private-DB dry run is approved.
    {
        std::vector<aoc::abilities::HeldRank> held;
        for (const auto& purchase : state.skills) held.push_back({purchase.tree, purchase.rank});
        const auto plan = aoc::abilities::SkillBuildValidator(skill_tree_catalog()).repair(held);
        for (const auto& refund : plan.refunds) {
            spdlog::warn("[SkillRepair] report-only: {} rank {:#x} tree {:#x} would be refunded: {}",
                         state.identity.id, refund.held.rank, refund.held.tree, refund.reason);
            for (const auto& [type, quantity] : refund.points)
                spdlog::warn("[SkillRepair] report-only: rank {:#x} would return {} points of type {:#x}",
                             refund.held.rank, quantity, type);
        }
    }
    // The passives this character owns, once per login, in one line a
    // script can read (a test script's preflight: which passives a round
    // may count on). A passive rank grants an effect, not an ability.
    {
        std::vector<uint64_t> ranks;
        for (const auto& purchase : state.skills) ranks.push_back(purchase.rank);
        spdlog::info("{}", aoc::net::owns_line(skill_tree_catalog(), state.identity.name, ranks));
    }
    auto trees = reset_trees;
    for (const auto& purchase : state.skills)
        if (std::none_of(trees.begin(), trees.end(), [&](const auto& known) { return known.guid == purchase.tree; }))
            trees.push_back({purchase.tree, purchase.tree_type});
    for (const auto& tree : trees) send_skill_purchases(cs, addr, client_key, tree);
}

void GameServer::send_skill_purchases(ClientState& cs, const sockaddr_in& addr, const std::string& client_key,
                          const aoc::protocol::emit::SkillReplicationCodec::RecordKey& tree) {
    namespace emit = aoc::protocol::emit;
    const auto state = character_states_.snapshot(client_key);
    if (!state) return;
    std::vector<emit::SkillReplicationCodec::RecordKey> ranks;
    const auto& catalog = skill_tree_catalog();
    for (const auto& purchase : state->skills) {
        if (purchase.tree != tree.guid) continue;
        // Unplaced auto-grant passives exist in design/unplaced-auto-grants.json so server passive/skill queries see them,
        // but replicating them in SkillTreePurchasesFastMap makes client FSkillTreeRecord::FindSkillRank fail and grey out Confirm Choices (#231/#1307/#1308).
        if (const auto* node = catalog.node_of_rank(tree.guid, purchase.rank); node && node->unplaced) continue;
        ranks.push_back({purchase.rank, purchase.rank_type});
    }
    // The base this delta stands on: -1 the first time this connection
    // ever sends the map (nothing earlier to preserve), otherwise the
    // key the previous call returned, so an earlier tree's own key is
    // never inside the "missing, so removed" range the client applies
    // (skill_replication_codec.h). cooldown_array_key/ability_array_key
    // above are single counters shared the same way across their own
    // fast arrays.
    const int32_t base = cs.skill_array_key == 0 ? -1 : static_cast<int32_t>(cs.skill_array_key);
    const uint32_t key = ++cs.skill_array_key;
    // The tree's own item id, stable for the connection: the first tree
    // sent this session holds 1, the next 2, and so on, never reused for
    // a different tree, the way `cooldown_items`/`cooldown_item_id`
    // above keep one id per ability.
    auto& item = cs.skill_tree_items[tree.guid];
    if (!item) item = ++cs.skill_tree_item_id;
    const auto block = emit::SkillReplicationCodec::skill_purchases(
        experience_component_guid(client_key), key, base, item, tree, ranks);
    // The leveling component is the PlayerController's, not the Pawn's:
    // its export names the controller as the outer, and a block on the
    // wrong channel is refused with "Actor component not in parent actor".
    if (!send_reliable_blocks(cs, addr, client_key, 3, block)) {
        spdlog::warn("[Skills] Purchases for {} could not be sent", client_key);
        return;
    }
    spdlog::info("[Skills] {} ranks of tree {:#x} confirmed to {} (key {}, base {}, item {})", ranks.size(),
                 tree.guid, client_key, key, base, item);
}

void GameServer::on_npc_spawned(const std::string& roster_id, const aoc::net::NpcSpawnReceipt& receipt) {
    // `npc_combat_` has no lock of its own, and the receive thread walks
    // `npc_combat().all()` under `client_mu_` (game_server_combat.inl,
    // ability sweeps and strikes). This function used to run from the
    // spawn drain (game_server.h drain_gm_spawns) and the bootstrap
    // emitter with no lock at all, so an `add`/`bind` here could rebalance
    // the map under a live iterator on the other thread -- skipped or
    // repeated NPCs, or a crash on a half-linked node. Neither caller
    // holds `client_mu_` across its call to `spawn()` (drain_gm_spawns
    // releases it before calling `service->spawn(...)`; the bootstrap
    // emitter's own sends take it per bunch), so taking it here cannot
    // deadlock.
    std::lock_guard<std::mutex> clients_lk(client_mu_);
    const auto placement = fightable_roster().find(roster_id);
    const auto asked_for = gm_spawn_book_.placement(roster_id);
    if (placement == fightable_roster().end() && !asked_for) {
        spdlog::debug("[Combat] spawned {} is neither in the roster nor asked for", roster_id);
        return;
    }
    // The roster's health is a fallback: a mob whose archetype the stat
    // data knows gets the health the game itself computes for it
    // (docs/stat-system.md). The scaling list has to be the definition's
    // own: `!event`/`!boss` already compute `generated_health` with
    // `fought.monster_definition->stat_scaling` (monster_commands.inl),
    // and defaulting to "NPC_Elite_Scalar" here overwrote that with the
    // wrong number for anything scaled otherwise -- an overtuned Node
    // guard (NPC_Elite_Scalar_Guard_Overtuned) opened at its real health
    // and was immediately registered and announced at a small fraction of
    // it. `test_npc_stats` measures the actual gap for that guard at
    // level 25 rank 0 as about 756x, not the flat 180 its own MaxHealth
    // curve entry alone would suggest -- the two lists differ in more
    // than that one curve, and this comment does not have the rest of it
    // traced. `aoc::world::stat_scaling_for` is the same fallback
    // `npc_damage` (npc_attacks.inl) uses for the same reason.
    auto fought = placement != fightable_roster().end() ? placement->second : *asked_for;
    ensure_stat_design();
    if (stat_design_) {
        // The scaling list, not only the weights: a GM/event/boss spawn's
        // health was already computed off its own list (monster_commands.inl,
        // `!event`/`!boss`; monster_population.inl for the world roster),
        // and reading it back through the default "NPC_Elite_Scalar" here
        // overwrote it with a different creature's number -- Firebrand's
        // announced 300000 HP became 3863558 the moment this ran
        // (docs/abilities.md, "Firebrand"). `target_mitigation` and
        // `kill_experience` (damage_math.h) pass the same list; this is
        // where the health side of the same creature has to agree with them.
        const auto computed = npc_stats().max_health(*stat_design_, fought.archetype,
                                                     static_cast<uint32_t>(fought.level),
                                                     fought.elite_rank,
                                                     fought.monster_definition ? &fought.monster_definition->weights : nullptr,
                                                     aoc::world::stat_scaling_for(fought.monster_definition));
        if (computed > 0) fought.health = computed;
    }
    // A training dummy keeps its own health, whatever its archetype's is.
    if (fought.dummy) fought.health = aoc::world::kTrainingDummyHealth;
    npc_combat_.add(fought, receipt.actor_netguid);
    // A GM's spawn may be a guard, or reach farther than any creature yet: the notice scan's fighters and farthest
    // reach are gathered again at its next ask, not up to two seconds later (`ensure_npc_scan_grid`).
    npc_scan_grid_.built = false;
    // Its ZOI and POI, from where it was stood up (mob_loot.inl).
    settle_creature_zone(receipt.actor_netguid, fought);
    npc_combat_.bind(receipt.actor_netguid, receipt.stats.ObjectId, receipt.combat.ObjectId,
                     receipt.floating_text.ObjectId, receipt.collision_cylinder.ObjectId,
                     receipt.stats.ServerId, receipt.stats.Randomizer, receipt.channel,
                     receipt.ability.ObjectId);
    if (auto* npc = npc_combat_.mutable_find(receipt.actor_netguid))
        npc->stat_array_key = std::max(npc->stat_array_key, receipt.initial_stat_array_key);
    apply_npc_spawn_effects(receipt.actor_netguid);
    spdlog::info("[Combat] {} is fightable: actor {:#x}, stats {:#x} on channel {}, {} health",
                 roster_id, receipt.actor_netguid, receipt.stats.ObjectId, receipt.channel,
                 fought.health);
    // And tell whoever is watching what it is worth, because the
    // ActorOpen cannot: it is a captured template, and the one capture
    // this server has is of a level one goblin carrying 72.99. A mob
    // spawned at another level or rank stood there with the template's
    // health until something hit it, and only then jumped to its real
    // number -- 4830 for a level twenty one.
    //
    // Queued rather than sent directly: this now holds `client_mu_`
    // itself, but `flush_npc_health` batches every actor queued since
    // its last pass into one walk of `clients_`, instead of one lock
    // acquisition per NPC when a GM spawn opens several at once.
    {
        std::lock_guard<std::mutex> lk(gm_spawn_mu_);
        announce_health_.push_back(receipt.actor_netguid);
    }
}

void GameServer::flush_npc_health() {
    std::vector<uint64_t> queued;
    {
        std::lock_guard<std::mutex> lk(gm_spawn_mu_);
        if (announce_health_.empty()) return;
        queued.swap(announce_health_);
    }
    for (const auto actor : queued)
        for (auto& [client_key, cs] : clients_) {
            if (cs.phase < ClientState::CONNECTED) continue;
            replicate_npc_health(cs, cs.addr, client_key, actor);
        }
}

// The roster file's first ambient entry, not the first by id (net/npc/npc_roster_rules.h).
std::string GameServer::default_spawn_archetype() {
    (void)fightable_roster();   // reads the roster file once, and the default with it
    return roster_default_archetype_;
}

// A training dummy is drawn as a creature the client lets you attack. The
// roster's first ambient entry is a villager, which the client treats as
// friendly: no swing at it is ever sent (Keith, 2026-09-28, weapon round 4).
std::string GameServer::dummy_archetype() {
    static const std::string kHostile = "Goblin_LanguidGoblin";
    return roster_entry_for(kHostile) ? kHostile : default_spawn_archetype();
}

std::string GameServer::spawn_archetypes() {
    std::set<std::string> names;
    for (const auto& [id, placement] : fightable_roster()) names.insert(placement.archetype);
    std::string out;
    for (const auto& name : names) out += (out.empty() ? "" : ", ") + name;
    return out;
}

const aoc::world::NpcPlacement* GameServer::roster_entry_for(const std::string& archetype) {
    for (const auto& [id, placement] : fightable_roster())
        if (placement.archetype == archetype) return &placement;
    return nullptr;
}

std::string GameServer::spawn_for_gm(ClientState& cs, const std::string& client_key,
                         const std::string& archetype, int count, int level, int elite_rank,
                         aoc::net::NpcSpawnMode mode,
                         int32_t generated_health,
                         std::shared_ptr<const aoc::world::MonsterDefinition> definition,
                         // Where to put it, in world centimetres. Without
                         // one a spawn lands in front of the GM, which is
                         // what !spawnmonster wants; an event is triggered
                         // from anywhere and belongs at its own place.
                         const std::array<double, 3>* at,
                         // Where each one stands and faces, in order;
                         // `at` then gives only the height. Without
                         // either, on the arc ahead of the GM
                         // (net/world_view.h, `arc_ahead`).
                         const std::vector<aoc::net::Spot>* spots,
                         // A test bot drawn as a player (NpcSpawnMode::PlayerBody).
                         std::shared_ptr<const aoc::world::PlayerBodyLook> player_look,
                         // A training dummy (`!spawn dummy`, world/npc.h).
                         bool dummy,
                         // What `!mob` sets beyond class, level and rank (world/mob_spawn.h).
                         const aoc::world::MobSpawnStyle& style,
                         // The population placement an event or boss spawn stands for (game_server.h).
                         const aoc::world::NpcPlacement* record) {
    if (mode == aoc::net::NpcSpawnMode::GeneratedBlueprint && !definition)
        throw std::invalid_argument("Generated monster needs a Blueprint definition");
    const auto* pattern = roster_entry_for(archetype);
    // A `!spawn` captured template (mode CapturedTemplate) names no
    // Blueprint of its own, but its archetype usually resolves in the
    // catalog anyway: every roster archetype does
    // (test_monster_catalog.cpp, "Every roster NPC's archetype resolves
    // through the catalog"). Read only if the catalog is already
    // loaded -- never loaded here for it, so a command a GM runs for a
    // captured template does not pay for parsing every Blueprint
    // (MonsterSpawnModule::loaded, net/npc/monster_spawn_module.h) -- and
    // only for the standing height below; `placement.monster_definition`
    // stays what it always was for this mode; ambiguous names fall back
    // to a player's own height, same as no catalog at all.
    std::shared_ptr<const aoc::world::MonsterDefinition> height_definition = definition;
    if (!height_definition) {
        if (const auto* catalog = monster_spawns_.loaded()) {
            try { height_definition = catalog->find(archetype); } catch (const std::exception&) {}
        }
    }
    // An event is placed by its own coordinates and does not need the GM
    // to be anywhere in particular; every other caller checks first.
    static const std::array<double, 3> kUnknownPosition{};
    const auto& from = cs.position_current ? *cs.position_current : kUnknownPosition;
    // Ahead of where the GM looks, facing back at them. This put every
    // spawn at the GM's world +X whatever way they faced, so a creature
    // stood beside or behind the character as often as in front of it
    // (Keith, 2026-09-26).
    const auto ahead = spots ? *spots
                             : aoc::net::arc_ahead(from[0], from[1], cs.facing_deg, kGmSpawnDistance, count,
                                                   kGmSpawnSpread);
    if (!at || spots) count = std::min<int>(count, static_cast<int>(ahead.size()));
    std::string ids;
    for (int i = 0; i < count; ++i) {
        aoc::world::NpcPlacement placement;
        placement.id = "gm-" + std::to_string(++gm_spawn_counter_);
        placement.archetype = archetype;
        placement.role = aoc::world::NpcRole::Ambient;
        const bool own_point = at && !spots;   // an event's own place, as it always was
        placement.x_cm = own_point ? (*at)[0] : ahead[i].x;
        placement.y_cm = own_point ? (*at)[1] : ahead[i].y;
        // An explicit `at` (`!event`, `!boss`) is an authored placement,
        // the population's own kind, and gets the population's own
        // rest-height rule (`aoc::world::population_rest_height_cm`):
        // lifted onto the landscape's own ground plus its own standing
        // height where it sits at or a little under that ground, left
        // alone below it (an interior) or above it (a rock, a floor).
        // Never lowered (`lower` false): a GM's point, or an `!event` row
        // that is ExactLocation (population:6064632258213445684:41 stands
        // 165 cm over the heights file's ground on purpose), is not an
        // instance the client snaps to the ground.
        // Without an `at` (`!spawnmonster`, `!spawn`) the spawn stands on
        // the GM's own floor, swapped for the spawned class's own
        // standing height in place of a player's, where the GM is
        // themselves close enough to the landscape to trust it there
        // (docs/open-defects.md, "A GM goblin stands lower than the
        // world's own"). Neither reads a live z off anyone else,
        // mid-jump or otherwise.
        // With the structures (`collision.enabled`), an authored point
        // stands where a population placement would (`gm_authored_spot`:
        // on a floor, out of every rock) and a GM's spawn on the floor the
        // GM's own feet settle onto there (`gm_spawn_height_cm`).
        // `lower` false: a GM's point is not an instance the client snaps.
        if (own_point) {
            const auto spot = gm_authored_spot(height_definition, placement.x_cm, placement.y_cm, (*at)[2]);
            placement.x_cm = spot[0];
            placement.y_cm = spot[1];
            placement.z_cm = spot[2];
        } else {
            placement.z_cm = at
                ? aoc::world::population_rest_height_cm((*at)[2],
                                                        terrain().ground(placement.x_cm, placement.y_cm),
                                                        aoc::world::standing_height_of(height_definition),
                                                        false)
                : gm_spawn_height_cm(height_definition, placement.x_cm, placement.y_cm, from);
        }
        placement.yaw_deg = own_point ? style.yaw_deg : ahead[i].yaw_deg;   // facing back at the character
        if (pattern) {
            placement.level = pattern->level;
            placement.health = pattern->health;
            placement.experience = pattern->experience;
        }
        placement.elite_rank = elite_rank;
        if (level > 0 || elite_rank > 0) {
            if (level > 0) placement.level = level;
            // And no roster health to go with it: the fallback belongs to
            // the level the roster captured, and carrying it over would
            // leave a level twenty goblin with a level one's health if
            // the stat chain could not answer. Zero says "unknown", which
            // the spawn reports rather than pretends about.
            placement.health = 0;
            placement.experience = 0;    // let the kill curve decide
        }
        if (mode == aoc::net::NpcSpawnMode::GeneratedBlueprint) {
            placement.health = generated_health;
            placement.monster_definition = definition;
            placement.body_radius_cm = definition->body_radius_cm;
            placement.respawn_seconds = 0; // test death independently of the old revive timer
        }
        placement.player_look = player_look;
        if (dummy) {
            placement.dummy = true;
            placement.health = aoc::world::kTrainingDummyHealth;
            placement.respawn_seconds = 0;
        }
        placement.behaviour = style.behaviour;
        // An event's or boss's own record: the alignments its PopulationInstance adds at spawn, ahead of the
        // class's, as the world population's placements carry them (monster_population.inl), and the rare-spawn tag
        // its spawn records give it, which its kill rewards read (`ensure_event_population`). Only those two:
        // `spawn_record` also keys the record's own loot tables (mob_loot.inl), which this does not change.
        if (record) {
            placement.spawn_alignments = record->spawn_alignments;
            placement.rare_spawn = record->rare_spawn;
            placement.boss = record->boss;
            placement.world_boss_tuned = record->world_boss_tuned || record->boss;
        }
        if (placement.boss || placement.world_boss_tuned ||
            (placement.monster_definition && placement.monster_definition->always_relevant)) {
            placement.interact_info.exact_location_spawn = true;
        }
        // A seeded look (`!mob ... seed <n>`) dresses the creature in its class's own record and outfit, as a starter
        // NPC is (dress_starter_npc); the emitter takes the placement's three before the Blueprint's.
        if (style.look && definition) {
            placement.appearance_record = definition->appearance_record;
            placement.appearance_gear = definition->gear;
            placement.appearance_look = *style.look;
        }
        // A creature class's spawn stands in the world for everyone, as a
        // dev API creature does (`stand_placed_creature`, creature.spawn): a
        // world creature, which the population tick opens on every
        // connection within its radius -- players who come later too -- and
        // whose health, death, corpse and kill are everyone's. Opened on the
        // spawner's connection alone, as every GM spawn was, nobody else saw
        // it, while their area sweeps still hit it by position (user,
        // 2026-10-31: "doesnt spawn for everyone in server"). Only a class
        // the world's open can build: a `!spawn` captured template and its
        // training dummy stand there through their archetype's class in the
        // catalog (`height_definition`, above: every roster archetype
        // resolves there), passive, as a captured template, carrying no
        // temper of its own, never fought or chased (parse_spawn_words); a
        // dummy keeps its own health (`mint_population_actor`). A bot's body
        // (`template_in_world` off, a player's body) and a template the
        // catalog does not resolve still go through the queue to their
        // spawner's service, and so does everything on a server with no
        // world population (replay or relay mode), the check the dev API
        // makes. No respawn (a GM spawn never stood up again); a boss's
        // record keeps its corpse's clock and its loot a boss's
        // (mob_loot.inl).
        const bool from_template = mode == aoc::net::NpcSpawnMode::CapturedTemplate && style.template_in_world &&
                                   height_definition;
        const bool shared = (mode == aoc::net::NpcSpawnMode::GeneratedBlueprint || from_template) && !player_look &&
                            population_initialized_ && config_.native_mode && !is_relay_mode();
        if (shared) {
            if (from_template) {
                placement.monster_definition = height_definition;
                placement.body_radius_cm = height_definition->body_radius_cm;
                placement.behaviour = aoc::world::MobBehaviour::Passive;
            }
            placement.respawn_seconds = placement.respawn_seconds_min = placement.respawn_seconds_max = 0;
            if (record) placement.boss = record->boss;
            try {
                const auto& entry = stand_placed_creature(placement);
                // By character, so a relog's `!despawn all` still finds it.
                gm_spawn_book_.stand(cs.char_id.empty() ? client_key : cs.char_id, entry.placement);
                // A guard, or a reach farther than any creature yet: gathered again at the next ask (`on_npc_spawned`).
                npc_scan_grid_.built = false;
                spdlog::info("[Combat] GM spawn {} ({}) stands in the world: actor {:#x}, {} health, opened to "
                             "whoever comes within {:.0f} m", entry.placement.id, entry.placement.archetype,
                             entry.guids.actor.ObjectId, entry.placement.health, population_radius_cm_ / 100.0);
            } catch (const std::exception& error) {
                spdlog::warn("[Combat] GM spawn of {} failed: {}", placement.id, error.what());
                continue;
            }
        } else {
            gm_spawn_book_.queue(client_key, cs.addr, placement, mode);
        }
        // Spawned from this connection: what `!despawn all`, `!walk` and `!nudge` find here.
        cs.gm_spawned.insert(placement.id);
        ids += (ids.empty() ? "" : ", ") + placement.id;
    }
    return ids;
}

void GameServer::drain_gm_spawns() {
    auto queued = gm_spawn_book_.take_batch();
    if (queued.empty()) return;
    for (const auto& request : queued) {
        // The batch was taken out of the book before this loop, so
        // `forget_connection_locked` cannot purge what is left of it: a
        // connection reaped between two opens would otherwise have its
        // spawner made again by `operator[]` here, kept for the life of
        // the process, and handed -- channel counter already moved on
        // -- to the next connection on the same ip:port. So the record
        // is asked for first, under `client_mu_`, the order
        // `forget_connection_locked` takes client_mu_ and the spawner map
        // in, which means the reaper cannot slip in between the check
        // and the slot. Anything short of in the world is skipped too: a
        // restart on the same port keeps its record (the book never
        // heard of a despawn) but sends it back to the Challenge, and a
        // map load of 60 to 90 s stands between that and CONNECTED, far
        // longer than one batch lasts. `spawn_for_gm` is only reached
        // from in-world chat and console commands, so this refuses
        // nothing that was ever sent.
        std::shared_ptr<aoc::net::NpcSpawnService> service;
        std::optional<uint32_t> channel;
        uint64_t actor = 0;
        uint32_t ch_sequence = aoc::net::NpcEmitter::kFirstChannelSequence;
        {
            std::lock_guard<std::mutex> clients_lk(client_mu_);
            const auto it = clients_.find(request.client_key);
            if (!it || it->phase < ClientState::CONNECTED) {
                gm_spawn_book_.forget_placement(request.placement.id);
                spdlog::info("[Combat] GM spawn of {} dropped: {} has gone", request.placement.id,
                             request.client_key);
                continue;
            }
            // A `!despawn` may have taken this placement back off the
            // book while it waited its turn here: the batch is only what
            // the queue held at the start of this pass, not what still
            // stands now. Opened anyway, the client would be shown a
            // creature this process has no placement left to explain to
            // `on_npc_spawned`, which would refuse it a place in
            // `npc_combat_` -- seen, but unregistered and unremovable.
            if (!gm_spawn_book_.stands(request.placement.id)) {
                spdlog::info("[Combat] GM spawn of {} skipped: despawned before it opened",
                             request.placement.id);
                continue;
            }
            // The connection's own PopulationChannelPool, not a one-way
            // counter: a GM spawn gives its channel back once the client
            // acks the close (acquire_channel/next_open_sequence, same as
            // every population actor), instead of climbing to
            // kLingeringFirstChannel and staying there until a relog
            // (fix/gm-spawn-channels; docs/mr-gm-spawn-channels.md). The
            // key is the same idempotent NetGUID block the emitter mints
            // for this placement, asked for here only to pick the channel.
            // reclaim_channels runs here, not just from the population and
            // world-object ticks that otherwise call it: a server idle on
            // both would never hand a closing GM channel back, and the pool
            // would run dry at 24,576 instead of giving every one back.
            reclaim_channels(*it);
            actor = allocate_player_block("npc:" + request.placement.id, /*quiet=*/true).base;
            channel = acquire_channel(*it, actor);
            if (*channel) {
                bool reopen = false;
                ch_sequence = next_open_sequence(*it, *channel, reopen);
            }
            std::lock_guard<std::mutex> lk(gm_spawn_mu_);
            auto& slot = gm_spawners_[request.client_key];
            if (!slot)
                slot = std::make_shared<aoc::net::NpcSpawnService>(*this, request.client_key,
                                                                   aoc::net::kGmSpawnFirstChannel);
            service = slot;
        }
        const auto result = service->spawn(request.addr, request.placement, request.mode, channel, ch_sequence);
        if (request.mode == aoc::net::NpcSpawnMode::GeneratedBlueprint) {
            std::lock_guard<std::mutex> lk(client_mu_);
            const auto it = clients_.find(request.client_key);
            if (it && it->phase >= ClientState::CONNECTED) {
                const std::string message = result.succeeded()
                    ? "Monster sent: " + request.placement.archetype + " (" + request.placement.id + ") on channel " +
                      std::to_string(result.receipt->channel) + ". Check appearance and combat."
                    : "Monster failed: " + request.placement.id + " (" + result.detail + ")";
                send_chat_line((*it), request.addr, request.client_key, message);
            }
        }
        if (!result.succeeded()) {
            gm_spawn_book_.forget_placement(request.placement.id);
            spdlog::warn("[Combat] GM spawn of {} failed: {} ({})", request.placement.archetype,
                         aoc::net::npc_spawn_status_name(result.status), result.detail);
            // The channel above was taken from the pool before `spawn()` ran.
            // AlreadyActive means `acquire` just handed back the channel a
            // still-live creature on this actor already owns -- untouched,
            // not this failure's to give up. UnsupportedRole and
            // UnknownArchetype never put a byte on the wire, so nothing on
            // the client can be bound to the index: released, the same as a
            // real close, so the next `reclaim_channels` (top of this loop)
            // hands it straight back. Only TransportFailed may have sent a
            // first fragment the client could still bind an actor to:
            // abandoned, same rule as a send that failed anywhere else on
            // this pool (`close_or_abandon_population_channel`'s own
            // fallback) -- retire the index rather than risk reusing one the
            // client may already have bound to a different actor. A no-op
            // when `channel` was zero (exhausted: `acquire` never inserted
            // it) or the status is AlreadyActive.
            if (channel && *channel && result.status != aoc::net::NpcSpawnStatus::AlreadyActive) {
                std::lock_guard<std::mutex> clients_lk(client_mu_);
                if (auto* owner = clients_.find(request.client_key)) {
                    if (result.status == aoc::net::NpcSpawnStatus::TransportFailed)
                        owner->population_channels.abandon(actor);
                    else
                        owner->population_channels.release(actor);
                }
            }
            continue;
        }
        // The send raced a `!despawn` on the other side too:
        // `on_npc_spawned` (above) ran inside `spawn()` and, finding the
        // placement gone, correctly left this actor out of
        // `npc_combat_` -- but the ActorOpen it rode in on had already
        // gone out and cannot be recalled. Closing it here, on the
        // connection it was just opened on, is what keeps that race from
        // leaving a creature the client can see and this process has no
        // record of at all.
        if (!gm_spawn_book_.stands(request.placement.id)) {
            std::lock_guard<std::mutex> clients_lk(client_mu_);
            if (auto* owner = clients_.find(request.client_key))
                close_or_abandon_population_channel(
                    *owner, request.client_key,
                    channel_for(*owner, result.receipt->actor_netguid, result.receipt->channel),
                    result.receipt->actor_netguid);
            spdlog::info("[Combat] GM spawn of {} closed: despawned while it was opening",
                         request.placement.id);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
    }
}

const std::map<std::string, aoc::world::NpcPlacement>& GameServer::fightable_roster() {
    if (!roster_loaded_) {
        roster_loaded_ = true;
        try {
            const auto loaded = aoc::net::load_npc_roster(npc_roster_path());
            for (const auto& placement : loaded.roster.placements())
                roster_[placement.id] = placement;
            roster_default_archetype_ = aoc::net::roster_default_archetype(loaded.roster.placements());
            spdlog::info("[Combat] {} NPCs in the roster", roster_.size());
        } catch (const std::exception& ex) {
            spdlog::warn("[Combat] Cannot read the NPC roster: {}", ex.what());
        }
    }
    return roster_;
}

aoc::abilities::DamageMath& GameServer::damage_math() {
    if (!damage_math_)
        damage_math_ = std::make_unique<aoc::abilities::DamageMath>(
            damage_catalog(), ability_catalog(), npc_stats());
    return *damage_math_;
}

aoc::net::EffectEngine& GameServer::effects() {
    if (!effects_) {
        effects_ = std::make_unique<aoc::net::EffectEngine>(
            effect_records(), skill_tree_catalog(), effect_world_, effect_relay_);
        effects_->set_native_burning_values(true);
        // What `HasAlignment`, `IsFriendly` and `IsEnemy` read: the
        // relationships, and the alignments every character carries --
        // for the caster through the engine, for a character struck
        // through the world. Neither when the design data has none, so
        // the three refuse rather than answer "none".
        const auto* player = alignment_catalog().player();
        std::optional<std::vector<uint64_t>> carried;
        if (player && !player->alignments.empty()) carried = player->alignments;
        effects_->set_relationships(expression_relationships(), carried);
        character_effects_.set_alignments(carried);
        // A player moves until the move where the keys come up, not for the
        // rest of the moving window after it (`net::player_moving`, #1620).
        character_effects_.set_moving([this](const std::string& character_id) -> std::optional<bool> {
            if (const auto key = caster_of(character_id))
                if (const auto* cs = clients_.find(*key))
                    return aoc::net::player_moving(*cs, std::chrono::steady_clock::now());
            return std::nullopt;
        });
        // The Double Strike flags have one applier, `apply_combo_flags`
        // on the ability path; the engine's `EffectsAppliedToSelf`
        // landing steps over every id listed here, or a flag would go
        // on twice (merge of playtest's combo flags with develop's land).
        if (!combo_flags_) combo_flags_ = aoc::abilities::combo_flags(effect_records(), ability_catalog());
        std::vector<uint64_t> flag_ids;
        for (const auto& [ability, flags] : *combo_flags_)
            for (const auto& flag : flags) flag_ids.push_back(flag.effect_id);
        effects_->set_combo_flags(std::move(flag_ids));
        // A dispel by category (Purify, Shear) leaves internal cooldowns,
        // endless entries and summoning sickness on (abilities/dispel_hits.h)
        // unless AOC_DISPEL_GUARD_OFF=1. Read once, so it takes a restart.
        effects_->set_dispel_guard(!aoc::config::dev_settings::flag("AOC_DISPEL_GUARD_OFF"));
    }
    ensure_stat_design();
    effects_->set_stat_design(stat_design_.get());
    effects_->set_reactions(&reactions());
    effects_->set_projectile_hits(&ability_hits());
    effects_->set_crowd_control_records(&crowd_control_records());
    effects_->set_abilities(&ability_catalog());
    character_effects_.set_stat_design(stat_design_.get());
    return *effects_;
}

void GameServer::handle_active_target(ClientState& cs, const std::string& client_key,
                          const uint8_t* data, size_t data_len, size_t pos, uint64_t payload_bits) {
    namespace emit = aoc::protocol::emit;
    const auto call = emit::ActiveTargetCodec::decode_call(data, data_len, pos,
                                                           static_cast<size_t>(payload_bits));
    // A wagon's collision box is its wagon, and any part of a ship is its hull (docs/boats.md 4.15).
    const auto target = call.target
        ? std::optional<emit::FIntrepidNetworkGUID>(caravans_.wagon_for_target(*call.target)
                                                        .value_or(ship_hull_for_target(cs, *call.target).value_or(*call.target)))
        : std::nullopt;
    if (call.slot == emit::ActiveTargetSlot::Defensive) {
        // Dual Mode's friendly selection. It must not replace the offensive target, or selecting
        // an ally would drop the enemy and the next enemy would drop the ally (#752). Watchers are
        // told only the offensive target (RemotePlayers::target_changed), as before.
        const auto previous = cs.defensive_target.ObjectId;
        cs.defensive_target = target.value_or(emit::FIntrepidNetworkGUID{});
        if (previous != cs.defensive_target.ObjectId)
            spdlog::info("[Target] {} defensive target {}", client_key,
                         target ? fmt::format("actor {:#x}", target->ObjectId) : std::string("cleared"));
        return;
    }
    if (!target) {
        // A payload that does not decode must not vanish: replacing the
        // raw log with a decoder once hid every target the client sent.
        if (payload_bits > 8) {
            std::string raw;
            for (size_t bit = pos; bit < std::min(pos + static_cast<size_t>(payload_bits), pos + 8 * 24); bit += 8)
                raw += fmt::format("{:02x} ", static_cast<unsigned>(ue5::read_bits_at(data, data_len, bit, 8)));
            spdlog::warn("[Target] {} sent {} bits that name no actor: {}", client_key, payload_bits, raw);
        } else if (cs.active_target.is_valid()) {
            spdlog::info("[Target] {} clears its target", client_key);
        }
        const bool had_target = cs.active_target.is_valid();
        cs.active_target = {};
        // The players watching this one lose the target it had on their CombatInfo h7 (#467).
        if (had_target) remote_players_.target_changed(clients_, cs.char_id, cs.active_target, pawn_reference(client_key).object_id);
        return;
    }
    if (const auto* npc = npc_combat_.find(target->ObjectId); npc && !npc->targetable()) {
        spdlog::debug("[Target] {} refused untargetable NPC {:#x}", client_key, target->ObjectId);
        return;
    }
    if (cs.active_target.ObjectId == target->ObjectId) return;
    cs.active_target = *target;
    // And they are told the new one, as each of them knows the actor (RemotePlayers::target_changed, #467).
    remote_players_.target_changed(clients_, cs.char_id, cs.active_target, pawn_reference(client_key).object_id);
    spdlog::info("[Target] {} targets actor {:#x} (server {}, randomizer {:#x})", client_key,
                 target->ObjectId, target->ServerId, target->Randomizer);
}

void GameServer::handle_hover_target(ClientState& cs, const std::string& client_key,
                                     const uint8_t* data, size_t /*data_len*/, size_t pos, uint64_t payload_bits) {
    namespace emit = aoc::protocol::emit;
    if (!data || payload_bits == 0) {
        cs.hover_target_guid.reset();
        return;
    }
    try {
        emit::RpcParameterReader reader(data, pos + static_cast<size_t>(payload_bits), pos);
        if (!reader.present()) {
            cs.hover_target_guid.reset();
            return;
        }
        std::array<uint32_t, 4> guid{};
        for (auto& word : guid) word = static_cast<uint32_t>(reader.leaf(32));
        if (guid == std::array<uint32_t, 4>{}) {
            cs.hover_target_guid.reset();
            return;
        }
        cs.hover_target_guid = guid;
        spdlog::debug("[Target] {} hover target {:08x}{:08x}{:08x}{:08x}", client_key,
                      guid[0], guid[1], guid[2], guid[3]);
    } catch (const std::exception& ex) {
        spdlog::warn("[Target] {} sent malformed hover target ({} bits): {}", client_key, payload_bits, ex.what());
        cs.hover_target_guid.reset();
    }
}

std::optional<aoc::protocol::emit::FIntrepidNetworkGUID> GameServer::resolve_character_guid_target(
    const ClientState& cs, const std::string& client_key, const std::array<uint32_t, 4>& guid) {
    using Guid = aoc::protocol::emit::FIntrepidNetworkGUID;
    if (guid == std::array<uint32_t, 4>{}) return std::nullopt;
    if (const auto own_guid = aoc::protocol::emit::CharacterGuidCodec::parse(cs.char_id);
        own_guid && *own_guid == guid) {
        const auto own_ref = pawn_reference(client_key);
        if (own_ref.object_id) return Guid{own_ref.object_id, own_ref.server_id, own_ref.randomizer};
    }
    for (const auto& [body_id, view] : cs.remote_player_views) {
        if (!view.opened) continue;
        const auto character = remote_players_.character_at(body_id);
        if (!character) continue;
        const auto parsed = aoc::protocol::emit::CharacterGuidCodec::parse(*character);
        if (!parsed || *parsed != guid) continue;
        if (const auto* body = remote_players_.body_of(*character); body && body->is_valid())
            return *body;
    }
    return std::nullopt;
}

void GameServer::handle_actionbar_slot(ClientState& cs, const sockaddr_in& addr, const std::string& client_key,
                           const uint8_t* data, size_t pos, uint64_t payload_bits, bool multiple) {
    namespace emit = aoc::protocol::emit;
    std::vector<emit::ActionbarSlot> slots;
    try {
        if (payload_bits > std::numeric_limits<size_t>::max() - pos)
            throw std::invalid_argument("Action bar payload is too large");
        const auto end = pos + static_cast<size_t>(payload_bits);
        if (multiple) slots = emit::ActionbarCodec::decode_slots(data, end, pos);
        else slots.push_back(emit::ActionbarCodec::decode_slot(data, end, pos));
    } catch (const std::exception& ex) {
        spdlog::warn("[Actionbar] Slots from {} not decoded ({} bits): {}", client_key, payload_bits, ex.what());
        return;
    }
    if (slots.empty()) return;
    const auto state = character_states_.snapshot(client_key);
    if (!state) return;
    auto& bar = stored_.bar(state->identity.id);
    auto updates = aoc::net::plan_actionbar_updates(bar, slots);
    if (updates.refused)
        spdlog::warn("[Actionbar] {}: {} slot changes refused (negative place or full bar)",
                     state->identity.name, updates.refused);
    if (updates.accepted.empty()) return;
    bar = std::move(updates.bar);
    stored_.save_actionbar(state->identity.id);
    for (const auto& slot : updates.accepted) {
        spdlog::info("[Actionbar] {}: bank {} slot {} {} (type {}, ability {:#x}, item {:#x}, pet command {:#x}); {} slots stored",
                     state->identity.name, slot.bank, slot.slot, slot.empty() ? "cleared" : "set",
                     static_cast<unsigned>(slot.use_type), slot.ability_id, slot.item_record_id, slot.pet_command_id,
                     bar.size());
        if (!aoc::net::is_skill_slot(slot)) continue;
        const auto held = std::any_of(state->skills.begin(), state->skills.end(),
                                      [&](const auto& purchase) { return purchase.rank == slot.skill_rank_id; });
        const auto* definition = ability_catalog().find(slot.ability_id);
        const auto name = definition ? definition->name : fmt::format("{:#x}", slot.ability_id);
        const auto payload = emit::ActionbarCodec::slot_payload({aoc::net::firing_slot(slot)});
        if (!send_controller_rpc(cs, addr, client_key, kClientReceiveActionbar, payload))
            spdlog::warn("[Actionbar] {}: bank {} slot {} ({}) could not be handed back as an ability; "
                         "it will not fire until the bar is sent again at login",
                         state->identity.name, slot.bank, slot.slot, name);
        else
            spdlog::info("[Actionbar] {}: bank {} slot {} handed back as ability {} (type 1) -- the client presses a "
                         "skill slot (type 2, rank {:#x}{}) only for a rank it holds",
                         state->identity.name, slot.bank, slot.slot, name, slot.skill_rank_id,
                         held ? ", held" : ", not held");
    }
}

void GameServer::send_actionbar(ClientState& cs, const sockaddr_in& addr, const std::string& client_key,
                    const aoc::world::CharacterSnapshot& state) {
    namespace emit = aoc::protocol::emit;
    if (cs.actionbar_sent) return;
    cs.actionbar_sent = true;
    push_actionbar(cs, addr, client_key, state);
}

std::vector<aoc::protocol::emit::ActionbarSlot> GameServer::firing_slots(
        const std::vector<aoc::protocol::emit::ActionbarSlot>& bar) {
    return aoc::net::firing_slots(bar);
}

void GameServer::push_actionbar(ClientState& cs, const sockaddr_in& addr, const std::string& client_key,
                    const aoc::world::CharacterSnapshot& state) {
    namespace emit = aoc::protocol::emit;
    const auto& bar = stored_.bar(state.identity.id);
    // An empty payload is accepted by the client and clears the bar, so
    // a character without a stored bar is left alone.
    if (bar.empty()) return;
    // slot_payload (actionbar_codec.h) throws past kMaxSlots. The
    // handler refuses a new place once the bar is at the cap, but a bar
    // saved before that guard existed, or grown some other way (e.g. the
    // console's `!grant`, or apply_automatic_bar_changes), can still be
    // over it; do not let that throw escape into the caller.
    if (bar.size() > emit::ActionbarCodec::kMaxSlots) {
        spdlog::warn("[Actionbar] The bar of {} holds {} slots, over the {} the codec can send; not sent",
                     state.identity.name, bar.size(), emit::ActionbarCodec::kMaxSlots);
        return;
    }
    // With the Dismount button where retail's player kept it, when the
    // bar has nothing of its own there (`mount_bar_default`). That is one
    // slot more, so a bar already at the cap goes out as it is stored
    // rather than over it.
    // And bank 19, retail's Fishing bar: as stored, which holds the counters
    // once the character hooked a fish (`sport_fishing_bar_default`,
    // docs/sport-fishing.md R14 and 12; fishing_bar_at "every_bar": all).
    auto slots = sport_fishing_bar_default(cs, mount_bar_default(firing_slots(bar)));
    if (slots.size() > emit::ActionbarCodec::kMaxSlots) {
        slots = firing_slots(bar);
        cs.sport_fishing.fishing_bar_sent = false;   // the hook (or the first sport cast) sends them on their own
    }
    // While a Summoner pet is active, bank 16 (`kPetBar`) belongs to that pet's live bar
    // (`send_pet_bar`): strip any stale bank-16 rows from `character_actionbar` before the
    // push and re-send the active pet's commands, kit slots, and KnownAbilities right after
    // so level-ups and skill-point auto-adds never overwrite the active pet bar (#1703).
    if (cs.active_pet) {
        slots.erase(std::remove_if(slots.begin(), slots.end(), [](const emit::ActionbarSlot& slot) {
            return slot.bank == emit::ActionbarCodec::kPetBar;
        }), slots.end());
    }
    if (!slots.empty()) {
        const auto payload = emit::ActionbarCodec::slot_payload(slots);
        if (!send_controller_rpc(cs, addr, client_key, kClientReceiveActionbar, payload)) {
            if (cs.bot)
                spdlog::debug("[Actionbar] The bar of {} could not be sent", state.identity.name);
            else
                spdlog::warn("[Actionbar] The bar of {} could not be sent", state.identity.name);
            cs.sport_fishing.fishing_bar_sent = false;
        } else
            spdlog::info("[Actionbar] {} slots sent to {} ({} bits, {} with the defaults)",
                         bar.size(), state.identity.name, payload.bit_pos(), slots.size());
    }
    if (cs.active_pet) send_pet_bar(cs, client_key);
}

void GameServer::log_unhandled_rpc(ClientState& cs, const std::string& client_key, uint32_t channel, uint32_t field,
                       const uint8_t* data, size_t data_len, size_t pos, uint64_t payload_bits) {
    // Right after a ClientOpenCreateGuildPanel every unhandled RPC is logged, past the budget too (guild.inl).
    const bool after_panel = guild_service_ && guild_service_->panel_window_open(client_key);
    if (cs.unhandled_rpc_logs >= 60 && !after_panel) return;
    ++cs.unhandled_rpc_logs;
    using Table = aoc::net::rpc::NetFunctionTable;
    const auto name = Table::describe(field, channel == kPawnChannel ? Table::Cache::Pawn : Table::Cache::Controller);
    std::string hex;
    const size_t end = pos + static_cast<size_t>(payload_bits);
    for (size_t bit = pos; bit < std::min(end, pos + 8 * 24); bit += 8)
        hex += fmt::format("{:02x} ", static_cast<unsigned>(ue5::read_bits_at(data, data_len, bit, std::min<size_t>(8, end - bit))));
    if (after_panel)
        guild_unhandled_after_panel(channel, field, name, fmt::format("{} payload bits: {}", payload_bits, hex));
    spdlog::info("[RPC] ch={} field {} ({}), {} payload bits: {}", channel, field, name, payload_bits, hex);
}

void GameServer::log_controller_rpc(ClientState& cs, const std::string& client_key, const char* name,
                        const uint8_t* data, size_t data_len, size_t pos, uint64_t payload_bits) {
    if (cs.subobject_rpc_logs >= 80) return;
    ++cs.subobject_rpc_logs;
    std::string hex;
    const size_t end = pos + static_cast<size_t>(payload_bits);
    for (size_t bit = pos; bit < end; bit += 8)
        hex += fmt::format("{:02x} ", static_cast<unsigned>(ue5::read_bits_at(data, data_len, bit, std::min<size_t>(8, end - bit))));
    spdlog::warn("[Actionbar] {} from {}: {} payload bits: {}", name, client_key, payload_bits, hex);
}

void GameServer::log_pawn_rpc(ClientState& cs, const std::string& client_key, uint32_t field,
                  const uint8_t* data, size_t data_len, size_t pos, uint64_t payload_bits) {
    if (cs.subobject_rpc_logs >= 80) return;
    ++cs.subobject_rpc_logs;
    const char* name = field == kServerPurchaseSkillBuild ? "ServerPurchaseSkillBuild"
                     : field == kServerSetActiveTarget ? "ServerSetActiveTarget" : "?";
    std::string hex;
    const size_t end = pos + static_cast<size_t>(payload_bits);
    for (size_t bit = pos; bit < end; bit += 8)
        hex += fmt::format("{:02x} ", static_cast<unsigned>(ue5::read_bits_at(data, data_len, bit, std::min<size_t>(8, end - bit))));
    spdlog::warn("[Skills] {} from {}: {} payload bits: {}", name, client_key, payload_bits, hex);
}

void GameServer::log_subobject_rpc(ClientState& cs, const sockaddr_in& addr, const std::string& client_key, uint32_t channel,
                       const uint8_t* data, size_t data_len, size_t pos, size_t end) {
    const bool budget_left = cs.subobject_rpc_logs < kSubobjectRpcLogs;
    ++cs.subobject_rpc_logs;
    const size_t start = pos;
    const uint64_t object_id = ue5::read_bits_at(data, data_len, start, 64);
    // No stably-named bit. An inbound block does not carry one, and
    // reading one extra was the original fault: it shifted the packed
    // length, which then read as 1818777 instead of 435, and shifted the
    // field index with it. Solved against a captured trigger where both
    // lengths close exactly and the record id lands on its own bit
    // (docs/subobject-block-header.md). The *outbound* framing is left
    // alone -- this server writes the bit and the client accepts what it
    // sends, which is measured and not to be disturbed here.
    //
    // The object reference is not always a bare 128-bit GUID: ObjectId 1
    // is the default GUID and carries an export record after it
    // (docs/subobject-block-header.md, "Default-GUID reference
    // (ObjectId 1)"; protocol notes). For a
    // non-default GUID `read_object_reference` still lands exactly where
    // the fixed 128-bit read used to, so this is bit-identical for those.
    const size_t after_ref = aoc::net::rpc::read_object_reference(data, data_len, start, end);
    if (after_ref == std::numeric_limits<size_t>::max()) {
        spdlog::warn("[Combat] ch={} object {}: malformed object reference, giving up on this block",
                     channel, object_id);
        return;
    }
    pos = after_ref;
    // A crafted block can claim any length here: `read_sip` reads up to
    // 10 bytes off the wire with no relation to how much of the bunch is
    // actually left. `AbilityTriggerCodec::decode`/`aim_at` scan every
    // offset up to `payload_bits`, so an unclamped claim turns one packet
    // into an unbounded scan under `client_mu_` -- the receive thread
    // never returns and the whole server hangs
    // (docs/open-defects.md, "A crafted subobject block's claimed
    // length hung the server"). The claimed length is clamped to what
    // is actually left in the bunch before anything downstream sees it.
    const uint64_t payload_bits = std::min<uint64_t>(ue5::read_sip(data, data_len, pos),
                                                      end > pos ? end - pos : 0);
    // The field index is read against the component's own class net
    // cache; for the ability component the table knows the names.
    using Table = aoc::net::rpc::NetFunctionTable;
    const bool ability = object_id == ability_component_guid(client_key);
    size_t inner = pos;
    // `SerializeInt`'s bound is the class's `GetMaxIndex() + 1`, which is
    // what `kAbilityComponentFieldMax` already holds and what every
    // outbound codec on this component writes with. Adding one again made
    // the reader value-dependent in a different place than the writer.
    const auto field = ue5::read_serialize_int(data, data_len, inner, kAbilityComponentFieldMax);
    const auto parameter_bits = ue5::read_sip(data, data_len, inner);
    const auto name = ability ? Table::describe(static_cast<uint32_t>(field), Table::Cache::AbilityComponent)
                              : std::string("unknown component");
    // A shape the log has not carried yet is always written, whatever
    // the budget says: a hit verification among hundreds of triggers is
    // exactly the call that would otherwise fall off the end.
    const bool fresh = cs.subobject_rpc_shapes.insert({static_cast<uint32_t>(field), payload_bits}).second;
    // A shape seen for the first time is a warning, once; a repeat the budget still lets through is
    // debug: one player in combat wrote ~90 of these per six minutes on the live server, which buried
    // everything else in the log, and nothing is lost -- the shape is already written.
    const auto shape_level = fresh ? spdlog::level::warn : spdlog::level::debug;
    if (fresh || (budget_left && spdlog::should_log(shape_level))) {
        std::string hex;
        for (size_t bit = inner; bit < std::min(end, inner + 8 * 64); bit += 8)
            hex += fmt::format("{:02x} ", static_cast<unsigned>(ue5::read_bits_at(data, data_len, bit, 8)));
        spdlog::log(shape_level, "[Combat] ch={} object {}: field {} ({}), {} parameter bits of {}{}: {}",
                    channel, object_id, field, name, parameter_bits, payload_bits,
                    fresh ? " (new shape)" : "", hex);
        // The field header of a block addressed to a subobject is not
        // solved, so the split above is a guess and every offset after it
        // is guesswork with it (docs/abilities.md). The block's own bits
        // are dumped from the header onwards, whole, so the header can be
        // worked out from real traffic rather than derived: same ability
        // twice at one target and once at another differ in exactly the
        // bits that carry the target.
        std::string block;
        const size_t block_end = std::min<size_t>(end, pos + static_cast<size_t>(payload_bits));
        for (size_t bit = pos; bit < block_end; bit += 8)
            block += fmt::format("{:02x}", static_cast<unsigned>(
                ue5::read_bits_at(data, data_len, bit, std::min<size_t>(8, block_end - bit))));
        spdlog::log(shape_level, "[Combat] block: object {:#x} payload_bits={} raw={}", object_id, payload_bits, block);
    }
    if (ability && field == kServerRequestBranchVerification) {
        // Concentrated Scatter's charged fire requires its actual full
        // progress; an early report must not release its normal fallback.
        if (scattershot_branch_is_early(cs, client_key)) return;
        const bool native_intercept_travel = intercept_travel_.active(client_key);
        if (native_intercept_travel) drain_intercept_travel(cs, cs.addr, client_key, /*client_branch=*/true);
        // The client branched this use on its own. Telling it to jump a
        // montage it has already jumped is not harmless: Frostbolt's
        // arrives at 2.153 s and the release below would land 7 ms later,
        // throwing `CastComplete` back to its start and destroying the
        // projectile that `AoCFireProjectile` was about to launch --
        // `AAoCAbilityProjectile::FadeOutAndDestroy` in the client's own
        // log rather than a flight.
        //
        // A branch that comes early on the server's clock is the detection module's to report, and nothing else (abilities.inl
        // `note_branch`, module.h `on_branch`): an honest client trips it too -- a use queued behind another has its `ability_start`
        // estimated, a resent trigger bunch starts late by a round trip -- and ignoring the branch would throw the montage back
        // (release_cast) and land the hits half a second late. Enforcement is a later decision (docs/anticheat.md).
        note_branch(cs, client_key);
        // Server-picked branches (e.g. Fighter_Whirlwind_End) are owned by release_cast; ignore stale client branch RPCs (#1535).
        const auto* branch_def = ability_catalog().find(cs.last_trigger_ability);
        const bool server_owned_branch = branch_def && cast_sections().branches().server_branch(branch_def->name) != nullptr;
        if (!native_intercept_travel && !server_owned_branch) {
            if (!cs.cast_released) relay_branch_to_watchers(cs, client_key);   // not twice: release_cast may have jumped it
            cs.cast_released = true;
            end_contact_windows(client_key, cs.last_trigger_ability, cs.last_trigger_instance);
            report_branch_offset(cs, client_key);
            rebase_hits_on_branch(cs, client_key);
            stand_pending_zone(cs, client_key);
            // A charged cast held to full (#1203): this branch is its only
            // word -- no release follows -- so its hold ends here, as a
            // release's does, and the use with it on its montage clock.
            end_charged_hold(cs, client_key, branch_def);
            // Pull animation_free_at forward to the server-computed post-branch
            // tail when the client branched earlier than the nominal cast end (#1861).
            if (branch_def) {
                const auto resume = cast_sections().resume_at(branch_def->name, cs.last_trigger_animation);
                if (const auto* timing = resume > 0 ? timing_catalog().find(branch_def->name) : nullptr) {
                    const auto played = timing->for_step(cs.last_trigger_animation);
                    const auto rate = montage_speed(client_key, branch_def, cs.last_trigger_animation);
                    if (played.anim_end > resume && rate > 0) {
                        const auto now = std::chrono::steady_clock::now();
                        const auto tail = played.wall_from(resume, played.anim_end, rate);
                        aoc::net::shrink_animation_free_at(
                            cs, branch_def->id, cs.last_trigger_instance, now,
                            now + std::chrono::milliseconds(static_cast<int64_t>(std::lround(tail * 1000.0))));
                    }
                }
            }
        }
    }
    if (ability && field == kServerNotifyHeldAbilityCancelled) {
        const int32_t released = report_hold_release(cs, client_key, data, data_len, inner, parameter_bits);
        sport_fishing_held_cancel(cs, client_key, released);
    }
    if (ability && field == kRequestHitVerification && parameter_bits >= 305 + 64)
        sport_fishing_hit_request(cs, client_key, ue5::read_bits_at(data, data_len, inner + 305, 64));
    // Resolve the client's end-of-use through its active server item.
    if (ability && field == kServerEndAbility) {
        // Ending a hold that put something on ends the server's hold too
        // (`abilities::let_go`): `end_ability` takes the effects off, and
        // a press inside the old `until` would otherwise be a "repeat"
        // that puts nothing back. Here and not in `end_ability`, which
        // `confirm_ability` calls on every fresh press right after the
        // hold was renewed for it.
        // ServerEndAbility(int32 ServerInstanceId) identifies an active
        // server item, not whichever client trigger most recently ran.
        // Divine Infusion has no item of its own; its end (or any stale
        // named end) must not delete the cast it just completed.
        // Wire: presence bit then int32, 33 bits when present; live
        // Mage_Meteor item 5, aoc_server-20260927-220547, 22:09:39.888.
        std::optional<int32_t> named;
        if (parameter_bits >= 33 && ue5::read_bits_at(data, data_len, inner, 1))
            named = static_cast<int32_t>(static_cast<uint32_t>(ue5::read_bits_at(data, data_len, inner + 1, 32)));
        const auto resolved = aoc::net::ability_named_by_end(cs, named);
        if (!resolved) {
            spdlog::debug("[Combat] {} ignores ServerEndAbility: no active item {}", client_key,
                          named ? std::to_string(*named) : std::string("was named"));
            return;
        }
        const auto ending = *resolved;
        spdlog::info("[Combat] {} ends its use of {} (ServerEndAbility, server item {})", client_key,
                     ability_catalog().label(ending), named ? std::to_string(*named) : std::string("omitted"));
        // A fishing session ends through its own sequence (fishing.inl `end_fishing`): AbilityEnd, the
        // buff, the item with no montage.
        const auto* ending_def = ability_catalog().find(ending);
        if (ending == aoc::world::fishing::kEconomyFishingCast && fishing_owns_use(client_key)) {
            end_fishing(cs, addr, client_key, "the client ended it");
        } else if (aoc::net::ignores_end_for_music(cs, ending, !ending_def || ending_def->may_esc_cancel)) {
            // CL439850 Esc/Cancel bug (protocol-ref): sends ServerEndAbility for every active item whenever
            // another active ability has bMayEscCancel=true (#2020). Legitimate Melody stops go through
            // play_music (re-press Bard_Music_Off / switch), death, or CC (finish_music_use).
            spdlog::debug("[Combat] {} ignores ServerEndAbility for non-Esc-cancellable music {}",
                          client_key, ability_catalog().label(ending));
        } else if (escape_cancels_use(cs, addr, client_key, named)) {
            // Esc before the cast was consumed: cancelled as a roll cancels
            // it, its hits taken back and its price returned, and the
            // client's own instance ended (docs/abilities.md, "Cancelling a cast").
        } else {
            const bool ends_hold = !cs.drains.find(ending) || ending == aoc::abilities::kGeneralGuard;
            end_ability(cs, addr, client_key, ending);
            if (ending == aoc::abilities::kGeneralGuard) {
                if (const auto ended = cs.drains.stop(ending))
                    end_drain(cs, client_key, *ended, "ended by client");
            }
            if (ends_hold)
                cs.holding = aoc::abilities::let_go(cs.holding, ending, std::chrono::steady_clock::now());
            // The client has ended the use on record itself, so a basic attack
            // no longer waits for it (abilities/basic_attack_wait.h): the next
            // swing is judged on `last_trigger_client_ended`, and one already
            // parked behind this cast goes back to the ordinary gate. Neither
            // takes the use's own end (`take_use_end`) nor moves
            // `animation_free_at`: the server's `ClientEndAbility` and the
            // other triggers' gate are as they were.
            // Only when the ended use is the one on record: a stale named end
            // for an earlier item leaves the running cast's wait alone.
            aoc::net::client_ended_use_on_record(cs, ending);
        }
    } else if (ability && field == kServerTriggerAbility)
        handle_ability_trigger(cs, addr, client_key, data, data_len, pos, payload_bits, field);
    (void)start;
}

float GameServer::character_stat(const aoc::world::CharacterSnapshot& state, uint64_t id) const {
    const auto it = std::find_if(state.sheet_stats.begin(), state.sheet_stats.end(),
                                 [&](const auto& value) { return value.stat_id == id; });
    return it == state.sheet_stats.end() ? 0.0f : it->value;
}

void GameServer::end_lapsed_hold(ClientState& cs, const sockaddr_in& addr, const std::string& client_key) {
    const auto ending = cs.holding.ability_id;
    end_ability(cs, addr, client_key, ending);
    if (const auto instance = aoc::net::take_hold_end(cs);
        instance && send_client_end_ability(cs, addr, client_key, *instance))
        spdlog::info("[Combat] ClientEndAbility {} sent to {} ({:#x}: its hold is over)", *instance,
                     client_key, ending);
    cs.holding = {};
    cs.hold_cap = {};
    report_hold_repeats(client_key, cs.hold_repeats.ended());
}

void GameServer::cap_hold(ClientState& cs) {
    if (cs.hold_cap.time_since_epoch().count() && cs.holding.ability_id && cs.holding.until > cs.hold_cap)
        cs.holding.until = cs.hold_cap;
}

void GameServer::end_capped_hold(ClientState& cs, const sockaddr_in& addr, const std::string& client_key) {
    const auto now = std::chrono::steady_clock::now();
    if (!aoc::net::capped_hold_over(cs, now)) return;
    const auto* definition = ability_catalog().find(cs.holding.ability_id);
    if (definition && definition->name == "Tank_Charge" && definition->cancel_hold_branch_key) {
        cancel_capped_hold(cs, addr, client_key);
        return;
    }
    // Wait for release_cast to jump a server-picked exit branch (e.g. Fighter_Whirlwind_End) before deleting the item (#1535).
    if (definition && !cs.cast_released && cs.last_trigger_ability == cs.holding.ability_id
        && cast_sections().branches().server_branch(definition->name) != nullptr
        && now < cs.hold_cap)
        return;
    spdlog::info("[Combat] {}'s hold of {} is over: its animation has played",
                 client_key, definition ? definition->name : std::string("an ability"));
    end_lapsed_hold(cs, addr, client_key);
}

void GameServer::report_hold_repeats(const std::string& client_key, const aoc::abilities::HoldRepeats& hold) {
    if (!hold.repeated_at_all()) return;
    const auto* definition = ability_catalog().find(hold.ability_id);
    spdlog::info("[Combat] {}'s hold of {} (instance {}) was repeated {} time(s): {} naming its own "
                 "instance, {} another{}", client_key,
                 definition ? definition->name : fmt::format("{:#x}", hold.ability_id), hold.instance,
                 hold.same + hold.other, hold.same, hold.other,
                 hold.other ? fmt::format(" (the last {})", hold.last_other) : std::string());
}

int32_t GameServer::report_hold_release(ClientState& cs, const std::string& client_key,
                         const uint8_t* data, size_t data_len, size_t at, uint64_t bits) {
    const auto* definition = ability_catalog().find(cs.last_trigger_ability);
    const size_t end = at + static_cast<size_t>(bits);
    const auto take = [&](auto& out, bool as_float) {
        if (at >= end || !ue5::read_bits(data, data_len, at, 1)) return false;
        if (at + 32 > end) return false;
        const auto raw = static_cast<uint32_t>(ue5::read_bits(data, data_len, at, 32));
        if (as_float) out = std::bit_cast<float>(raw);
        else out = static_cast<double>(static_cast<int32_t>(raw));
        return true;
    };
    double instance = -1, cancelled = -1, section = -1;
    const bool has_instance = take(instance, false);
    const bool has_time = take(cancelled, true);
    take(section, false);
    // The drain this release ends, if any: the one whose use it names.
    // By the instance and not by `last_trigger_ability`, which is
    // whatever was used last -- a Blink in the middle of a sprint -- and
    // before the time is looked at, because the instance alone is what
    // retail's own handler matches on. An instance left unwritten is the
    // wire's default, 0, the same default the trigger's is read with.
    //
    // The hold goes with the drain (`abilities::release_held`). Left
    // standing, it would read the next press of the same ability inside
    // its span -- half a second for Sprint, a second and a half for
    // Guard -- as the key still being down, and that press would return
    // before it was confirmed and before its drain could start. The
    // live log of 2026-09-22 shows the swallowing: Guard released as
    // instance 2 at 10:17:24.753 and pressed again as instance 3 at
    // 25.363 got no answer at all.
    //
    // An instance left unwritten is the wire's default, 0, the same
    // default `last_trigger_instance` is compared against below.
    const int32_t named = has_instance ? static_cast<int32_t>(instance) : 0;
    if (cancel_reflect(cs, cs.addr, client_key, named)) return named;
    if (cancel_capped_hold(cs, cs.addr, client_key, named)) return named;
    const auto ended = aoc::abilities::release_held(
            cs.drains, cs.holding, named, std::chrono::steady_clock::now());
    if (ended) {
        end_drain(cs, client_key, *ended, "was let go");
        end_ability(cs, cs.addr, client_key, ended->ability_id);
        if (ended->ability_id != cs.last_trigger_ability) return named;
    }
    // An old release cannot end a newer hold. The native handler matches
    // the use instance (docs/open-question-hold-ability-release.md).
    // Letting go is the end of the hold, said outright rather than
    // inferred from the repeats stopping, whatever parameters came with
    // it: what the hold put on comes off (abilities/effect_lifetime.h).
    //
    // Matched against the hold, not the last trigger. A swing during a
    // block makes the swing the last trigger while the block is still
    // the hold, and the key let go is the block's; matched against the
    // swing, the release was ignored and the mitigation stayed until the
    // hold lapsed, which `busy_until` had pushed past the swing. A
    // running drain's effects are not the hold's to take here: the drain
    // this release names has just ended above and taken its own off, and
    // any other drain -- Guard still held after Sprint is let go -- keeps
    // its own until its own release.
    //
    // The server's hold ends with it (`abilities::let_go`); otherwise a
    // press inside its old `until` is a "repeat" and puts nothing back.
    if (const auto released = cs.holding.ability_id;
        released && (!ended || ended->ability_id == released) && !cs.drains.find(released)) {
        const bool hold_matches_instance = cs.hold_repeats.ability_id == released
            ? (named == cs.hold_repeats.instance)
            : (cs.last_trigger_ability != released || named == cs.last_trigger_instance);
        if (hold_matches_instance) {
            take_off_held_effects(cs, cs.addr, client_key, released, "the client let go of it");
            cs.holding = aoc::abilities::let_go(cs.holding, released, std::chrono::steady_clock::now());
        }
    }
    // Everything below here is about the use `last_trigger_*` (and
    // `definition`, resolved from it above) still names -- ending its
    // cast and re-timing and re-charging its own held hits. A release
    // that names a different instance already did its only job above,
    // ending that instance's own drain by its own id; it is not this
    // last-triggered use letting go.
    // UE RPC delta serialization omits zero defaults, so a fast tap sends CancelledTime=0.0f with presence bit 0
    // (has_time=false, e.g. Ranger_ScatterShot 40-bit tap RPC, #1298). Treat an omitted time as 0.0 s rather than
    // dropping the release and letting release_cast force a second FullCharge shot.
    const double cancelled_s = has_time ? cancelled : 0.0;
    if (named != cs.last_trigger_instance) {
        // The release names a use another trigger has replaced since: a
        // Frostbolt pressed while the Lightning Strike still charged. Its
        // strike was freed to the nominal full-charge clock when that
        // trigger took the slot (`release_stranded_awaiting_hits`); the
        // release still owes it the real charge and timing (#682).
        release_stranded_hold(cs, client_key, named, cancelled_s);
        return named;
    }
    const auto name = definition ? definition->name : std::string("an unnamed record");
    const auto elapsed = cs.last_trigger_at.time_since_epoch().count()
        ? std::chrono::duration<double>(std::chrono::steady_clock::now() - cs.last_trigger_at).count()
        : 0.0;
    spdlog::info("[Combat] {} was let go at montage time {:.4f}s (instance {}, section {}); "
                 "{:.3f}s after its trigger", name, cancelled_s,
                 has_instance ? static_cast<int>(instance) : -1, static_cast<int>(section), elapsed);
    spdlog::info("[Timing] {} let go, {:.3f}s elapsed", name, elapsed);
    // Letting go ends the cast, so nothing is left for `release_cast` to
    // move. It fired anyway, 2.66 s after a `Mage_LightningStrike` the
    // player had let go at 0.79 s, and once the client stopped ignoring a
    // server jump the character replayed its cast animation on every use
    // and the strike never landed.
    // However, an ability whose branch the server picks (Fighter_Whirlwind)
    // must still have release_cast take the exit/climactic branch so the spin stops.
    const auto* server_branch = definition ? cast_sections().branches().server_branch(definition->name) : nullptr;
    const bool was_released = cs.cast_released;
    if (!server_branch || cs.cast_released) {
        cs.cast_released = true;
    }
    if (definition) aoc::net::take_back_unreached(cs, definition->id, name);
    // Smart-hold channels with bHoldAnimation=false and an OnCancelHoldBranchKey (e.g. Mage_Blizzard,
    // CacheDB HeldAbilityBehavior=Smart, OnCancelHoldBranchKey=1 -> CastComplete at 6.644s) queue
    // hit-window ticks rather than looped hits. Letting go jumps out of the channel, so drop any
    // remaining unreached ticks for this instance and end the active ability for caster and watchers.
    if (definition && !definition->held && definition->held_behavior == "smart"
        && definition->cancel_hold_branch_key > 0) {
        double cancel_at = std::numeric_limits<double>::infinity();
        if (const auto* branches = cast_sections().branches().find(definition->name)) {
            for (const auto& entry : branches->anim) {
                if (entry.key == definition->cancel_hold_branch_key && !entry.variants.empty()) {
                    const auto* timing = timing_catalog().find(definition->name);
                    if (timing) {
                        const auto& target_section = entry.variants.front().section;
                        for (size_t i = 0; i < timing->section_names.size() && i < timing->sections.size(); ++i) {
                            if (timing->section_names[i] == target_section) {
                                cancel_at = timing->sections[i];
                                break;
                            }
                        }
                    }
                    break;
                }
            }
        }
        const size_t before = cs.pending_hits.size();
        cs.pending_hits.erase(std::remove_if(cs.pending_hits.begin(), cs.pending_hits.end(), [&](const auto& hit) {
            return hit.ability_id == definition->id && hit.instance == named && hit.depth == 0
                && static_cast<double>(hit.montage) < cancel_at;
        }), cs.pending_hits.end());
        if (before != cs.pending_hits.size())
            spdlog::info("[Combat] {} released Smart hold {} (instance {}): dropped {} remaining tick(s)",
                         client_key, name, named, before - cs.pending_hits.size());
        end_ability(cs, cs.addr, client_key, definition->id);
        if (const auto ended_instance = aoc::net::take_use_end(cs))
            send_client_end_ability(cs, cs.addr, client_key, *ended_instance);
    }
    const double bounded_cancelled = aoc::abilities::clamp_client_hold_release(
        cancelled_s, elapsed, montage_speed(client_key, definition));
    release_held_hits(cs, client_key, definition, bounded_cancelled);
    // Its consumption moves with its strike: the montage leaves its loop now
    // and reaches the notify a few hundredths later, not at the full bar the
    // receipt was timed for -- and not "never while the key is down", which
    // let a roll after the strike landed give the price and the cooldown
    // back (`move_receipt_on`).
    if (definition) move_receipt_on(cs, client_key, definition->id, cs.last_trigger_instance, true);
    if (definition && definition->id == cs.resting_ability) end_rest(cs, cs.addr, client_key, "let go");
    // The cast ended here, so its cooldown starts here -- unless `move_receipt_on`
    // just rebased an unconsumed deferred-consumption notify (e.g. Lightning Strike,
    // Deliverance) to its post-release consumption point, in which case
    // `advance_cooldowns` opens the window at `due_at` so a cancel before
    // `consumes_at` refunds cleanly without flashing a cooldown (#1705).
    // Only one still waiting for the cast to end (`due_at` ahead); one
    // already started (0) or already due is left to `advance_cooldowns`.
    const auto* released_receipt = definition
        ? aoc::abilities::receipt_of(cs.use_receipts, definition->id, cs.last_trigger_instance)
        : nullptr;
    const bool waits_for_consume = released_receipt && released_receipt->moved
        && !released_receipt->consumed(std::chrono::steady_clock::now(), false);
    if (!waits_for_consume)
        if (const auto held = cooldown_key(cs, cs.last_trigger_ability);
            cs.cooldowns.count(held) && cs.cooldowns.at(held).due_at > synchronized_seconds())
            start_cooldown(cs, cs.addr, client_key, held, cooldown_entry_name(held, name));
    // A charged cast let go (#1203): the client has left its hold loop for the
    // section the strike is in by itself, and the players watching it have only
    // the start. They are told the jump, as when the caster branches on its own
    // (`relay_branch_to_watchers`); without it they kept the Mage in Lightning
    // Strike's raised-arm loop with a full cast bar. And the hold is over, not
    // lapsed: `let_go` keeps the ability's id, which `expire_active_ability`
    // reads as still held (`abilities::held_by`), so the use and its item stood
    // until the next trigger -- sitting down -- ended them (`end_charged_hold`).
    if (end_charged_hold(cs, client_key, definition) && !was_released) relay_branch_to_watchers(cs, client_key);
    // An early hold release leaves the hold loop for the fire/exit section;
    // pull animation_free_at forward to that post-release tail so a follow-up
    // cast (like branchless Ranger_VineField) is not queued behind the unused
    // hold duration (#1861).
    if (definition && definition->held && !server_branch) {
        const bool scatter_branched = definition->name == "Ranger_ScatterShot"
            && std::any_of(cs.pending_hits.begin(), cs.pending_hits.end(), [&](const auto& hit) {
                   return hit.ability_id == definition->id && hit.branched;
               });
        if (!scatter_branched) {
            if (const auto* timing = timing_catalog().find(definition->name)) {
                const auto played = timing->for_step(cs.last_trigger_animation);
                const auto rate = montage_speed(client_key, definition, cs.last_trigger_animation);
                if (played.anim_end > 0 && rate > 0 && !played.sections.empty()) {
                    const double resume = cast_sections().resume_at(definition->name, cs.last_trigger_animation);
                    const double from_section = (resume > 0 && resume < played.anim_end)
                        ? resume
                        : (played.anim_end - played.into_section(played.anim_end));
                    const auto now = std::chrono::steady_clock::now();
                    const double tail = played.wall_from(from_section, played.anim_end, rate);
                    aoc::net::shrink_animation_free_at(
                        cs, definition->id, named, now,
                        now + std::chrono::milliseconds(static_cast<int64_t>(std::lround(tail * 1000.0))));
                }
            }
        }
    }
    return named;
}

bool GameServer::end_charged_hold(ClientState& cs, const std::string& client_key,
                                  const aoc::abilities::AbilityDefinition* definition) {
    // Cleared, the use ends on its own montage clock like any other: the
    // caster's ClientEndAbility and the watchers' null-montage end. Only a
    // charged cast (`charge_span`: a hold loop and a cast to fill); a branch
    // the server picks (Fighter_Whirlwind), Concentrated Scatter Shot
    // (`complete_scattershot_branch`) and Sprint, Guard and Rest (no cast to
    // fill) keep their own ends.
    if (!definition || !definition->held) return false;
    if (cast_sections().branches().server_branch(definition->name)) return false;
    const auto* timing = timing_catalog().find(definition->name);
    if (!timing || !timing->charge_span() || concentrated_scattershot(client_key, definition->id)) return false;
    if (cs.holding.ability_id == definition->id && !cs.drains.find(definition->id)) {
        report_hold_repeats(client_key, cs.hold_repeats.ended());
        cs.holding = {};
        cs.hold_cap = {};
    }
    return true;
}

void GameServer::release_held_hits(ClientState& cs, const std::string& client_key,
                       const aoc::abilities::AbilityDefinition* definition,
                       double cancelled, std::optional<int32_t> stranded_instance) {
    if (!definition || !definition->held) return;
    const auto* record = timing_catalog().find(definition->name);
    if (!record || record->sections.empty()) return;
    if (!stranded_instance)
        regather_held_volley(cs, client_key, *definition, *record, false);
    if (cs.pending_hits.empty()) return;
    const auto now = std::chrono::steady_clock::now();
    // Letting go is this ability's branch: the montage leaves its loop for
    // the section the strike is in, and no `ServerRequestBranchVerification`
    // follows to say so. A hit held back for that report would wait for
    // ever -- an early release lost its damage, its number and its
    // animation together.
    const auto rate = montage_speed(client_key, definition);
    int moved = 0;
    for (auto& hit : cs.pending_hits) {
        // The instance too: a hit still `awaits_branch` from an earlier
        // use of this same held ability -- stranded when a later press
        // took `last_trigger_*` before this use's own release or branch
        // arrived -- is not this release's to move or charge.
        // `hit_is_last_trigger_use` reads a `last_trigger_instance` of 0
        // as the last use rather than as nobody's, the same as
        // `rebase_hits_on_branch` (net/connection/pending_hit_release.h).
        // A release that names a use another trigger has since replaced
        // (`release_stranded_hold`) owns exactly that use's hits, by
        // ability and instance, wherever `last_trigger_*` points now.
        if (stranded_instance) {
            if (hit.ability_id != definition->id || hit.instance != *stranded_instance) continue;
        } else if (hit.ability_id != cs.last_trigger_ability
                   || !aoc::net::hit_is_last_trigger_use(hit.instance, cs.last_trigger_instance)) {
            continue;
        }
        // A shot of a loop that was loosed before the release is already
        // in the air; the release does not move it.
        if (hit.looped) continue;
        // A hit already rebased onto its CastComplete/alternate branch (full-charge branch,
        // Accelerative Blink completion, or Concentrated Scattershot) is committed at full
        // charge; a trailing key-up release cannot re-time or down-charge it (#1583).
        if (hit.branched) continue;
        const auto into = record->into_section(hit.montage);
        const auto due = now + std::chrono::milliseconds(static_cast<int>(
            std::lround(record->wall_from(hit.montage - into, hit.montage, rate) * 1000.0)));
        if (hit.awaits_branch || due < hit.due) { hit.due = due; hit.from_release = true; ++moved; }
        hit.awaits_branch = false;
        charge_held_damage(cs, definition, *record, hit, cancelled);
    }
    if (moved)
        spdlog::info("[Combat] {} of {}'s hits moved onto its release", moved, definition->name);
}

void GameServer::release_stranded_hold(ClientState& cs, const std::string& client_key, int32_t instance,
                                       double cancelled) {
    // Instance 0 is the wire's default for "none written": it names no use.
    if (instance == 0) return;
    const auto waiting = std::find_if(cs.pending_hits.begin(), cs.pending_hits.end(),
        [&](const ClientState::PendingHit& hit) { return hit.instance == instance && !hit.looped; });
    if (waiting == cs.pending_hits.end()) return;
    const auto* definition = ability_catalog().find(waiting->ability_id);
    if (!definition || !definition->held) return;
    double elapsed = 0.0;
    if (const auto* receipt = aoc::abilities::receipt_of(cs.use_receipts, definition->id, instance))
        elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - receipt->started).count();
    const double bounded_cancelled = aoc::abilities::clamp_client_hold_release(
        cancelled, elapsed, montage_speed(client_key, definition));
    spdlog::info("[Combat] {}'s release names instance {}, replaced by a later trigger: its hits move onto "
                 "the release", definition->name, instance);
    release_held_hits(cs, client_key, definition, bounded_cancelled, instance);
    move_receipt_on(cs, client_key, definition->id, instance, true);
}

void GameServer::charge_held_damage(ClientState& cs, const aoc::abilities::AbilityDefinition* definition,
                        const aoc::abilities::AbilityTiming& record,
                        ClientState::PendingHit& hit, double cancelled) {
    const auto span = record.charge_span();
    if (!span) return;
    // The charge is the client's own bar: from the montage's start to
    // where the bar fills (AoCProgressEnd), not from where the hold
    // begins. `Mage_LightningStrike` holds from 0.5067 and fills at 2.0
    // (its loop), so a tap is a quarter; `Cleric_Deliverance` holds from
    // 1.0109 and fills at 2.9576, so a tap is the third its bar shows and
    // heals a third, not nothing (#94). The montage time advances at about
    // 0.646 of the wall clock while the key is down -- 0.79 s of holding
    // reported 0.5156, 1.19 s reported 0.7674 -- so Lightning Strike's loop
    // is reached after roughly 2.3 s and the charge is full there.
    const auto [hold, full] = *span;
    // Recorded for every held hit, not only a catalog-charged one: the
    // landing's effects read it as `GetAbilityProgressRatio`, and
    // `Cleric_Deliverance_Heal` multiplies its whole heal by it
    // (its Base term, design/ability-damage.json) -- left at the 1.0 default, a
    // Deliverance let go at the start of its hold healed in full.
    // A catalog-charged key is scaled *down* from a full charge, because a
    // full charge is what arrives by default: holding to the end sends no
    // cancel at all -- one measured cast held out reported no release and
    // hit on its nominal schedule -- so the release is the exception and
    // the ability is queued at its maximum.
    const auto before = hit.damage;
    const double effective_cancelled = aoc::abilities::effective_hold_release(
        cancelled, definition && definition->may_cancel_hold, record.hold_span());
    const auto released = aoc::abilities::release_held(
        {hold, full}, damage_catalog().charged(hit.ability_id, hit.hit_key), effective_cancelled, hit.damage);
    const auto ratio = released.charge;
    hit.charge = static_cast<float>(ratio);
    hit.damage = released.damage;
    if (!released.scaled) {
        // No `[Timing]` line: Guard and Sprint are held but charge no damage
        // (review of MR !39). Their effects still read the ratio.
        spdlog::debug("[Combat] {} released at {:.0f}% of its hold ({:.4f} of {:.4f}..{:.4f})",
                      definition->name, ratio * 100.0, effective_cancelled, hold, full);
        return;
    }
    spdlog::info("[Combat] {} was charged to {:.0f}% ({:.4f} of {:.4f}..{:.4f}); {} damage "
                 "becomes {}", definition->name, ratio * 100.0, effective_cancelled, hold, full,
                 before, hit.damage);
    spdlog::info("[Timing] {} charged to {}", definition->name, aoc::abilities::charge_text(ratio));
    (void)cs;
}

std::optional<aoc::tutorials::TutorialPlayer> GameServer::TutorialRelay::player(const std::string& key) {
    const auto* cs = server.clients_.find(key);
    if (!server.config_.native_mode || !cs || cs->char_id.empty() || !cs->character_replication.ready()) return std::nullopt;
    const auto guids = server.allocate_player_block(key);
    // Our unused stable-component slot after guild 129 and mail 131. The retail id is opaque; the export binds ours.
    constexpr uint64_t kTutorialComponentOffset = 133;
    return aoc::tutorials::TutorialPlayer{cs->char_id, {guids.base + kTutorialComponentOffset, 0, 0},
                                        {guids.player_controller, 60, aoc::protocol::randomizer_for(guids.player_controller)}};
}
std::vector<int64_t> GameServer::TutorialRelay::load(const std::string& character) {
    return server.tutorial_store_.load(character);
}
std::vector<int64_t> GameServer::TutorialRelay::complete(const std::string& character, const std::vector<int64_t>& ids) {
    return server.tutorial_store_.complete(character, ids);
}
bool GameServer::TutorialRelay::export_component(const std::string& key, const aoc::protocol::emit::BunchWriter& exports) {
    auto* cs = server.clients_.find(key);
    return cs && server.send_export_bunch(*cs, cs->addr, key, kControllerChannel, exports);
}
bool GameServer::TutorialRelay::send_component(const std::string& key, const aoc::protocol::emit::BunchWriter& block) {
    auto* cs = server.clients_.find(key);
    return cs && server.send_reliable_blocks(*cs, cs->addr, key, kControllerChannel, block);
}

std::optional<std::string> GameServer::ChatIgnoreRelay::character(const std::string& key) {
    const auto* cs = server.clients_.find(key);
    if (!server.config_.native_mode || server.is_relay_mode() || !cs || cs->bot || cs->char_id.empty() ||
        cs->phase < ClientState::CONNECTED || !cs->owner_info_ready()) return std::nullopt;
    // The id alone, not a copy of the whole character: this is asked on every pass of every connection.
    const auto id = server.character_states_.id_of(key);
    if (!id || *id != cs->char_id) return std::nullopt;
    return cs->char_id;
}
std::vector<std::string> GameServer::ChatIgnoreRelay::load(const std::string& character) {
    return server.chat_ignore_store_.load(character);
}
std::vector<std::string> GameServer::ChatIgnoreRelay::set_ignored(const std::string& character, const std::string& name, bool ignored) {
    return server.chat_ignore_store_.set_ignored(character, name, ignored);
}
bool GameServer::ChatIgnoreRelay::send_list(const std::string& key, const std::vector<std::string>& names) {
    if (!character(key)) return false;
    auto* cs = server.clients_.find(key);
    const auto properties = aoc::chat_ignore::ChatIgnoreCodec::ignored_names_properties(names);
    const auto block = aoc::protocol::emit::write_subobject_rep_layout_block({server.owner_info_guid(key), 0, 0}, properties);
    return cs && server.send_pawn_blocks(*cs, cs->addr, key, block);
}
bool GameServer::ChatIgnoreRelay::send_response(const std::string& key, bool ignored, const std::string& name) {
    if (!character(key)) return false;
    auto* cs = server.clients_.find(key);
    return cs && server.send_controller_rpc(*cs, cs->addr, key, aoc::chat_ignore::ChatIgnoreCodec::kClientHandleChatResponse,
        aoc::chat_ignore::ChatIgnoreCodec::response_parameters(ignored, name)).has_value();
}
#endif  // AOC_GS_IN(2)
// ---- region 3: spawn_session_g_actors_for .. run_admitted_trigger
#if AOC_GS_IN(3)

void GameServer::spawn_session_g_actors_for(const std::string& client_key) {
    if (!live_world_) return;
    auto* cs = live_world_->sessions().get(client_key);
    if (!cs) {
        spdlog::warn("[SessionG] spawn: no session for {}", client_key);
        return;
    }

    // This connection's own character (its ticket's); no stored character → synthetic default name.
    // Called from the handshake's on_connection_established, so client_mu_ is held.
    std::string name;
    uint64_t archetype_id = 0;
    if (auto* record = clients_.find(client_key)) {
        const auto& profile = profile_locked(*record);
        name = profile.name;
        archetype_id = profile.archetype_id;
    }
    if (name.empty()) name = "LiveWorldHero";

    // Allocate a block for this client in LiveWorld's allocator.
    // (Legacy path uses its own separate allocator; Session H consolidates.)
    auto block = live_world_->netguid_allocator()
                           .allocate_player_block(client_key);
    cs->netguid_block          = block;
    cs->pc_netguid             = block.player_controller;
    cs->pawn_netguid           = block.pawn;
    cs->player_state_netguid   = block.player_state;
    cs->player_name            = name;

    namespace sim   = aoc::world::simulation;
    namespace emit  = aoc::protocol::emit;
    namespace sch   = aoc::protocol::schema;

    // ── 1. PlayerController actor ────────────────────────────────
    sim::SimulationActor pc;
    pc.netguid               = block.player_controller;
    pc.type                  = sch::ActorType::PlayerController;
    pc.owner_client_key      = client_key;
    pc.runtime.actor_netguid = block.player_controller;
    // bIsGM handle 3 = false; bIsDev handle 4 = false.  The actual
    // schema (see pc_schema.cpp) defines all 16 root properties.
    pc.set_root(3, emit::SchemaValue::make_bool(false));
    pc.set_root(4, emit::SchemaValue::make_bool(false));
    live_world_->actors().spawn(std::move(pc));

    // ── 2. Pawn actor (with CharacterInformationComponent=2) ─────
    sim::SimulationActor pawn;
    pawn.netguid               = block.pawn;
    pawn.type                  = sch::ActorType::Pawn;
    pawn.owner_client_key      = client_key;
    pawn.runtime.actor_netguid = block.pawn;
    // Component index 2 = CharacterInformationComponent; handle 1 = CharacterName.
    pawn.set_component(2, 1, emit::SchemaValue::make_fstring(name));
    if (archetype_id != 0) {
        // Handle 2 = PrimaryArchetype.
        pawn.set_component(2, 2, emit::SchemaValue::make_u32(
            static_cast<uint32_t>(archetype_id)));
    }
    live_world_->actors().spawn(std::move(pawn));

    // ── 3. PlayerState actor ─────────────────────────────────────
    sim::SimulationActor ps;
    ps.netguid               = block.player_state;
    ps.type                  = sch::ActorType::PlayerState;
    ps.owner_client_key      = client_key;
    ps.runtime.actor_netguid = block.player_state;
    live_world_->actors().spawn(std::move(ps));

    spdlog::info("[SessionG] Spawned PC/Pawn/PS in LiveWorld for {}: "
                  "name=\"{}\" archetype={} pc=0x{:x} pawn=0x{:x} ps=0x{:x}",
                  client_key, name, archetype_id,
                  block.player_controller, block.pawn, block.player_state);
}

double GameServer::elapsed_seconds() const {
    auto now = std::chrono::steady_clock::now();
    return std::chrono::duration<double>(now - start_time_).count();
}

int GameServer::send_to_client(const uint8_t* buf, size_t n,
                    const sockaddr_in& addr) {
    return send_to_client_impl(buf, n, addr);
}

std::optional<aoc::world::CharacterCustomization>
GameServer::customization_for(const std::string& client_key) const {
    if (const auto state = character_states_.snapshot(client_key); state && state->customization_declared)
        return state->customization;
    // The pawn is emitted about two seconds before the character state
    // exists, so at spawn time the only source is the stored creation
    // blob itself (docs/character-customization-wire.md).
    std::string character_id;
    {
        std::lock_guard<std::mutex> lock(client_mu_);
        const auto client = clients_.find(client_key);
        if (!client) return std::nullopt;
        character_id = client->char_id;
    }
    if (character_id.empty()) return std::nullopt;
    try {
        const auto blob = character_repository_.create_info_of(character_id);
        if (!blob) return std::nullopt;
        return aoc::net::world_state::customization_of(*blob);
    } catch (const std::exception&) { return std::nullopt; }
}

const std::string& GameServer::custom_name() const {
    // The --custom-name CLI argument and nothing else: a connection's own character name is profile_for(client_key).name
    // (the lobby no longer keeps a server-wide "last played"). Used by the bootstrap's placeholder name and by log lines.
    return config_.custom_name;
}

bool GameServer::send_keepalive_for(const std::string& client_key,
                          const sockaddr_in& addr) {
    // Look up ClientState under lock and call the existing send_keepalive
    // helper.  This matches the pattern used by the replay's post-replay
    // keepalive loop (end of replay_loop).
    //
    // The whole pass is a backstop against an exception from anywhere
    // in this upkeep (award_kill's experience write, in particular)
    // reaching the sequencer thread, which has no try of its own
    // (native_connect_sequencer.cpp do_maintain/do_await_nmt_join). A
    // failed pass is logged and treated as "still connected" rather
    // than reported as a disconnect (which would end the sequencer)
    // or left to std::terminate the whole server. `lk` is declared
    // inside the try, so it still releases on the way out.
    try {
        std::lock_guard<std::mutex> lk(client_mu_);
        auto it = clients_.find(client_key);
        if (!it) return false;
        if (it->phase < ClientState::CONNECTED) return false;
        connection_upkeep_locked(*it, client_key, addr);
        return true;
    } catch (const std::exception& ex) {
        spdlog::error("[Keepalive] pass for {} failed and was skipped: {}", client_key, ex.what());
        return true;
    }
}

void GameServer::connection_upkeep_locked(ClientState& cs, const std::string& client_key, const sockaddr_in& addr) {
    send_keepalive(cs, addr, client_key);
    // The periodic pass counts this one: without it both sent every 200 ms, ten keepalives a second per player.
    cs.last_keepalive_sent = std::chrono::steady_clock::now();
    // Batch all native upkeep bunch sends for this connection into minimal UDP datagrams, mirroring combat_loop's
    // TickBatchScope (net/connection/outgoing_packet.h). Guarded on native mode, post-bootstrap, and no outer batch.
    std::optional<aoc::net::ConnectionBatchScope> upkeep_batch;
    if (config_.native_mode && !is_relay_mode() && cs.world_bootstrap_complete && !cs.active_batch) {
        upkeep_batch.emplace(cs, [this, addr](const uint8_t* data, size_t len) {
            return send_to_client_impl(data, len, addr);
        });
    }
    bool edited = false;
    // The edit inbox is one file for the whole server: polled once per second by whichever connection's
    // heartbeat comes first, not once per connection every 200 ms (perf audit finding 16).
    if (once_per_second(last_character_edit_poll_)) {
        try { edited = character_edits_.poll(); }
        catch (const std::exception& ex) { spdlog::warn("[Character] Local edit I/O failed: {}", ex.what()); }
    }
    // Or the live door ran one since (DevToolsRelay::character_edit).
    if (std::exchange(character_edit_settle_, false)) edited = true;
    // Every step on its own guard. This runs on the connect sequencer's
    // thread, where an exception has nowhere to go: it reached
    // std::terminate and took the whole server down (0xc0000409 in
    // ucrtbase, 2026-09-21, a heartbeat after both weapons came off). A
    // step that throws now says which one and why, and the rest still run.
    // The try around the whole pass (the sequencer's wrapper above) stays
    // as the backstop for anything outside a step.
    const auto step = [&](const char* name, auto&& run) {
        try { run(); }
        catch (const std::exception& ex) {
            spdlog::error("[Heartbeat] {} failed for {}: {}", name, client_key, ex.what());
        }
    };
    step("gm_permissions", [&] {
        const auto now = std::chrono::steady_clock::now();
        if (now < cs.gm_permissions_due) return;
        cs.gm_permissions_due = now + aoc::gm_tools::kModeRecheckInterval;
        const auto state = character_states_.snapshot(client_key);
        if (!state || !state->identity.game_master ||
            !(state->gm_hidden || state->gm_no_clip || cs.invulnerable || !cs.chased || cs.unnoticed)) return;
        // The development account on a local dev instance keeps its modes on the GM flag alone (game_server.h).
        if (development_account_gm(cs)) return;
        const auto modes = gm_permissions_.retain_modes(cs.account, true,
            {state->gm_hidden, state->gm_no_clip, cs.invulnerable, cs.chased, cs.unnoticed});
        if (state->gm_hidden != modes.hidden) character_states_.set_gm_hidden(state->identity.id, modes.hidden);
        if (state->gm_no_clip != modes.fly) character_states_.set_gm_no_clip(state->identity.id, modes.fly);
        cs.invulnerable = modes.god;
        cs.chased = modes.chased;
        cs.unnoticed = modes.unnoticed;
    });
    // Before regeneration, so a revive's refill and its `bIsDead` 0 are
    // one decision and nothing tops a pool up in between.
    step("settle_player_death", [&] { settle_player_death(cs, addr, client_key); });
    // What the players watching this one see of it: lying dead or standing (RemotePlayers::dead_changed), and the health
    // it fell with. On every pass, from the state alone: a bot's own death settles above with no send to its own client
    // (it has no pawn), which does not show the fall to anyone else, and the killing blow's health can fall inside `vitals_changed`'s period with no later
    // change to carry it (docs/remote-players.md "Death").
    step("show_death_to_viewers", [&] {
        // Health, mana and the death read off the seat, not a whole snapshot (its effects, skills and sheet): this runs
        // on every upkeep of every connection, 105 ms per 5 s at 600 swarm bots (docs/load-test.md, 2026-11-05).
        if (const auto state = character_states_.read(client_key, [](const aoc::world::Character& character) {
                aoc::world::CharacterSnapshot vitals;
                vitals.health = character.health();
                vitals.mana = character.mana();
                vitals.dead = character.dead();
                vitals.common_health_max = character.common_health_max();
                vitals.common_mana_max = character.common_mana_max();
                return vitals;
            })) {
            remote_players_.vitals_changed(clients_, cs.char_id, *state, std::chrono::steady_clock::now());
            remote_players_.dead_changed(clients_, cs.char_id, state->dead);
        }
    });
    // The inbox names any character with a session, not this one: a
    // `set_health` that revives somebody else is shown to them now, not
    // on their own next keepalive up to 200 ms later. (`tick_npc_attacks`
    // leaves them alone until it is, so no blow carries their refilled
    // health to a client still showing a corpse either way.) A kill
    // waits its combat tick whoever settles it.
    if (edited)
        for (auto& [other_key, other] : clients_)
            if (other_key != client_key && other.phase >= ClientState::CONNECTED) {
                const std::string& settled_key = other_key;
                ClientState& settled = other;
                step("settle_player_death", [&] {
                    settle_player_death(settled, settled.addr, settled_key);
                });
            }
    // After the death settles, which reads Combatant for the experience debt: a flag that runs out in the same pass
    // a death is settled in is still the death's.
    step("expire_pvp_flag", [&] { expire_pvp_flag(cs, client_key); });
    step("regenerate_character", [&] { regenerate_character(cs, client_key); });
    step("settle_pending_mount_use", [&] { settle_pending_mount_use(cs, client_key); });
    step("settle_mount_effects", [&] { settle_mount_effects(cs, client_key); });
    step("settle_pets", [&] { settle_pets(cs, client_key); });
    step("settle_boats", [&] { settle_boats(cs, client_key); });
    step("expire_shown_buffs", [&] { expire_shown_buffs(cs, addr, client_key); });
    step("replicate_stealth", [&] { replicate_stealth(cs, addr, client_key); });
    step("replicate_crate_carry", [&] { replicate_crate_carry(cs, addr, client_key); });
    step("replicate_shields", [&] { replicate_shields(cs, addr, client_key); });
    step("flush_deaths", [&] { flush_deaths(cs, addr, client_key); });
    step("tank_delivery", [&] {
        drain_held_effect_windows(cs, addr, client_key);
        drain_deferred_effect_costs(cs, addr, client_key);
        drain_intercept_travel(cs, addr, client_key);
        drain_contact_windows(cs, addr, client_key);
    });
    step("drain_pending_hits", [&] { drain_pending_hits(cs, addr, client_key); });
    // config/durability.json read again if it changed (at most every 2 s),
    // so broken_gear_gives_stats reaches everyone online without waiting for
    // a harvest, a death or a repair to ask (net/durability_service.h).
    step("durability_settings", [&] { (void)durability().settings(); });
    // A harvest's cast bar at its end, and a plot station's craft and
    // processing jobs (develop: gathering, mayor-buildings).
    step("finish_gathering", [&] { finish_gathering(cs, addr, client_key); });
    if (plot_actors_)
        step("station_craft", [&] {
            station_craft().finish_if_due(cs, addr, client_key, std::chrono::steady_clock::now());
        });
    if (plot_actors_) step("processing_jobs", [&] { processing_jobs().tick(cs, client_key); });
    step("expire_gathering_callout", [&] { expire_gathering_callout(cs, addr, client_key); });
    // A consumable's buffs at their montage times and a loot box's
    // open, and the item casts loaded as what is carried changes
    // (consumables.inl).
    step("settle_item_casts", [&] { settle_item_casts(cs, addr, client_key); });
    step("refresh_item_casts", [&] { refresh_item_casts(cs, addr, client_key); });
    step("raise_gm_tag", [&] { raise_gm_tag(cs, client_key); });
    step("sync_supporter_title", [&] { sync_supporter_title(cs, client_key); });
    step("settle_unstuck", [&] { settle_unstuck(cs, addr, client_key); });
    step("refresh_abilities", [&] { refresh_abilities(cs, addr, client_key); });
    step("nudge_weapon_slot", [&] { nudge_weapon_slot(cs, addr, client_key); });
    step("refresh_automatic_skills", [&] { refresh_automatic_skills(cs, addr, client_key); });
    step("refresh_weapon_levels", [&] { refresh_weapon_levels(cs, addr, client_key); });
    // `GetSkillPurchased` is develop's to answer now (develop-sync,
    // semantic S10): playtest's `sync_purchased_skill_ids` step is gone.
    step("sync_granted_passives", [&] { sync_granted_passives(cs, client_key); });
    // The guild buffs its guild's skill ranks grant: on with a purchase, a
    // login or a join, at the new count after a respec, off with a leave, a
    // kick or a disband (features/guilds/data/guild_effects.h).
    step("sync_guild_effects", [&] { sync_guild_effects(cs, client_key); });
    step("sync_set_bonus_effects", [&] { sync_set_bonus_effects(cs, client_key); });
    step("sync_stat_granted_effects", [&] { sync_stat_granted_effects(cs, client_key); });
    // What the character's last session left of its meals, drinks, elixirs and scrolls, back on and on its buff bar.
    step("restore_parked_effects", [&] { restore_parked_effects(cs, client_key); });
    // Restore equipment (and grant fresh-character starting gear) before replicating character state,
    // KnownAbilities, and WeaponSkillLineId so EquipmentContainer, HeldItems, and bIsUsingRangedWeapon
    // are populated ahead of the first weapon-skill-line send (#68).
    step("restore_equipment", [&] { restore_equipment(cs, addr, client_key); });
    // Every other heartbeat while the combat loop is behind (net/connection/upkeep_cadence.h). Native only: replay's
    // post-replay keepalive comes through here too and keeps every heartbeat, however slow its cycle.
    step("replicate_character_state", [&] {
        const auto now = std::chrono::steady_clock::now();
        if (!config_.native_mode || now >= cs.character_state_due) {
            cs.character_state_due =
                now + aoc::net::character_state_period(last_cycle_ms_.load(std::memory_order_relaxed));
            replicate_character_state(cs, addr, client_key);
        }
    });
    // What the PlayerInfo holds of the Embersprings the character is
    // attuned to: all of it once the pawn is in the world, and anything
    // a failed send still owes (net/emberspring_service.h).
    step("replicate_attunements", [&] { replicate_attunements(cs, addr, client_key); });
    // And the mount cosmetics it wears, once, the same way
    // (protocol/emit/mount_cosmetic_codec.h).
    step("tell_mount_cosmetics_at_login", [&] { tell_mount_cosmetics_at_login(cs, addr, client_key); });
    // A crate sell window closes once the player walks away from its
    // vendor (crate_sales.inl).
    step("settle_crate_sale", [&] { crate_sales_.settle(client_key); });
    // And a dialogue once the player walks past the NPC's reach or
    // loses sight of it (dialogue.inl).
    step("settle_dialogue", [&] { settle_dialogue(cs, client_key); });
    // And a storage window offered by that NPC (warehouse.inl).
    step("settle_warehouse", [&] { settle_warehouse(cs, client_key); });
    // And the warehouse a processing station listed, once the player walks away from it (processing_warehouse.inl).
    step("settle_station_warehouse", [&] { settle_station_warehouse(cs, client_key); });
    step("settle_guild_storage", [&] { settle_guild_storage(cs, client_key); });
    // A craft at a starting place's station finishes its craft time
    // after the 943 (crafting_stations.inl).
    step("settle_station_craft", [&] { settle_station_craft(cs, client_key); });
    // A harbour crate sale's walk-away and a pack's end (harbours.inl).
    step("settle_harbours", [&] { settle_harbours(cs, client_key); });
    // And a processing job at its end: Complete, the next one started,
    // both pushed to a station open here (processing_jobs.inl).
    step("settle_processing_jobs", [&] { settle_processing_jobs(cs, client_key); });
    // The character's commissions, read once it is in the world and
    // sent to its QuestConsumerComponent (commissions.inl).
    step("settle_commissions", [&] { settle_commissions(cs, client_key); });
    // And its story quests: read and sent the same way, a zone's
    // grant on entering it, GoTo and Collect objectives
    // (story_quests.inl).
    step("settle_story_quests", [&] { settle_story_quests(cs, client_key); });
    // And the world events: who stands in a live run's zone joins it, who walks out leaves (dynamic_events.inl).
    step("settle_dynamic_events", [&] { settle_dynamic_events(cs, client_key); });
    // And the Destinies' (features/destinies): its un-blacklisted tracks sent once, what changed written when due, the standing facts counted.
    step("settle_destinies", [&] { destinies_.settle(client_key); });
    // Flush deferred/retried FriendsList & PendingFriendRequests deltas once world bootstrap + traffic window are ready (#1754).
    step("friends_tick", [&] { if (config_.native_mode && !is_relay_mode()) friends_.tick(client_key); });
    step("poll_inventory_edits", [&] { poll_inventory_edits(); });
    step("probe_empty_equipment_snapshot", [&] { probe_empty_equipment_snapshot(cs, addr, client_key); });
}

void GameServer::combat_loop() {
    // A fixed cadence (#34): passes are due every kCombatTick from here,
    // whatever one costs. A pass that runs over whole ticks skips them
    // rather than running them back to back, and no pass begins sooner
    // than kCombatRest after the one before it ended
    // (util/tick_schedule.h).
    //
    // The rest: a pass holds client_mu_ nearly throughout, and the
    // receive path and every connection's upkeep wait on it. Until #34 a
    // whole tick's sleep followed every pass; a loop that only waits for
    // its deadlines does not sleep at all once a pass runs over one. Half
    // a tick keeps the cadence for a pass of up to 8 ms; a longer one is
    // followed by the half tick and the next pass begins late.
    //
    // With the inbound queue the receive thread takes no lock, and the
    // rest is where this thread handles the clients' datagrams
    // (`drain_inbound_until`: everything queued, at least one round even
    // after an overrun; client_mu_ is taken per datagram, so its other
    // users get it in between). Half a tick there only costs cadence
    // (35 Hz with 45 players and the thread half idle, 2026-11-02). 2 ms
    // keeps the cadence for a pass of up to 14 ms, and a longer one makes
    // the next begin 2 ms after it rather than a tick later.
    constexpr auto kCombatRest = kCombatTick / 2;
    constexpr auto kQueuedRest = std::chrono::milliseconds(2);
    aoc::util::TickSchedule schedule(kCombatTick, inbound_queued_ ? kQueuedRest : kCombatRest,
                                     std::chrono::steady_clock::now());
    // How often falling behind may be logged: LiveWorld's heartbeat
    // interval (live_world.cpp), often enough to line up with a spike,
    // rare enough not to bury the log while the box stays overloaded.
    constexpr auto kCombatOverrunLogEvery = std::chrono::seconds(5);
    // When the lawless zones' pass was last told the time: a pass that falls behind or throws makes the next dt longer, never lost.
    auto lawless_told_at = std::chrono::steady_clock::now();
    // Woken on the deadline, not on the next 15.6 ms timer interrupt after
    // it: on Windows `sleep_until` wakes late enough to skip a tick about
    // one pass in three on an empty server (util/precise_sleep.h).
    aoc::util::PreciseSleep sleep;
    // Every wait on Postgres from here stalls the whole world: counted and logged (storage/postgres/wait_ledger.h).
    aoc::storage::pg::watch_waits(&aoc::metrics::g_metrics.game_thread_db, "combat");
    spdlog::info("[Combat] the combat tick waits on {}", sleep.high_resolution()
                     ? "a high-resolution timer" : "the standard sleep");
    // When the pass before this one started, for `last_cycle_ms_`.
    std::optional<std::chrono::steady_clock::time_point> previous_tick_started;
    while (running_) {
        // The rest is the clients' when the inbound queue is on: their datagrams are handled as they come, until the
        // pass is due (`drain_inbound_until`).
        if (inbound_queued_) drain_inbound_until(schedule.next());
        else sleep.until(schedule.next());
        const auto tick_started = std::chrono::steady_clock::now();   // arise_tick_seconds: this pass, failed ones included
        if (previous_tick_started)
            last_cycle_ms_.store(std::chrono::duration<double, std::milli>(tick_started - *previous_tick_started).count(),
                                 std::memory_order_relaxed);
        previous_tick_started = tick_started;
        // Where this pass's time goes, part by part, on a dev server
        // (features/metrics/net/server_load.h): a `lap` names the part that
        // has just run.
        server_load_.begin(tick_started);
        schedule.begin(tick_started);
        // None while the loop keeps up.
        if (aoc::util::TickSchedule::Overrun overrun;
            schedule.take_overrun(tick_started, kCombatOverrunLogEvery, overrun)) {
            spdlog::warn("[Combat] the combat loop fell behind: {} ticks skipped over {} passes, worst {} ms late",
                         overrun.skipped, overrun.passes,
                         std::chrono::duration_cast<std::chrono::milliseconds>(overrun.worst_late).count());
        }
        // A backstop for the whole pass: award_kill reaches a Postgres
        // write (WorldState::add_experience -> CharacterStore::save_
        // experience) that throws DatabaseError on a dropped connection
        // or a character deleted out from under an in-world session.
        // Nothing between here and that write catches, and this thread
        // has no try of its own, so an uncaught throw here used to
        // std::terminate the whole server for every connected player.
        // `lk` is declared inside the try, so it still releases on the
        // way out if a pass fails partway through.
        //
        // The backstop is the last resort: each part of the pass (the
        // `server_load_.lap` groups, `TickPart`) runs in its own guard
        // (features/metrics/net/tick_stage_guard.h, #1225), which catches
        // whatever it throws, counts it in
        // arise_tick_stage_failures_total{part} and logs it at a limited
        // rate. One that throws on every pass used to skip every part after
        // it -- the creatures' swings and walks, regeneration, the respawns,
        // every connection's per-pass work -- for as long as it threw. The
        // parts and their order are unchanged.
        try {
        tick_stage_guard_.run(aoc::metrics::TickPart::Spawns, [&] {
            drain_gm_spawns();          // sends bunches: must not hold client_mu_
            drain_zone_actors();        // and so does an actor open for a field
        });
        server_load_.lap(aoc::metrics::TickPart::Spawns);
        std::lock_guard<std::mutex> lk(client_mu_);
        server_load_.lap(aoc::metrics::TickPart::Lock);
        tick_stage_guard_.run(aoc::metrics::TickPart::DevTools, [&] {
            settle_relevancy_tier();   // the radii for this pass, from the last one's time (features/relevancy)
#if AOC_HAS_DEV_API
            // The dev tools' tick (command inbox, status file): not a
            // connection's, so it does not belong in the per-connection
            // heartbeat above (devtools/dev_tools.h).
            if (dev_) dev_->tick(std::chrono::steady_clock::now());
#endif
        });
        server_load_.lap(aoc::metrics::TickPart::DevTools);
        tick_stage_guard_.run(aoc::metrics::TickPart::Bots, [&] {
            // The player bot's upkeep (net/test_player.h): it has no
            // sequencer thread to run `connection_upkeep_locked` for it.
            // Here, before `TickBatchScope` opens, for the same reason as
            // the dev tools' tick above.
            test_player_.tick(std::chrono::steady_clock::now());
#if AOC_DEV_TOOLS
            // Their orders and minds (net/bot_orders.h): walks step every 50 ms, smoother than the upkeep.
            if (bot_orders_) bot_orders_->tick(std::chrono::steady_clock::now());
#endif
        });
        server_load_.lap(aoc::metrics::TickPart::Bots);

        // ── Step 5 of the outgoing-burst plan — batch this tick's native
        // sends per connection ──────────────────────────────────────────
        // Every send below reaches the wire through send_bunch_packet_locked,
        // which appends to cs.active_batch instead of framing immediately
        // whenever one is open (game_server_send.inl). TickBatchScope
        // (net/connection/outgoing_packet.h) opens one per eligible
        // connection -- native mode, CONNECTED, past world entry -- and
        // flushes every one when it goes out of scope at the bottom of
        // this same locked region: everything this one tick sends to one
        // connection, across every tick_* call and the per-connection
        // loops below, packs into as few packets as kMaxAppendBits
        // allows instead of one each. GameServer only forwards: the
        // eligibility check and the cs.active_batch bookkeeping live in
        // the scope, not here.
        aoc::net::TickBatchScope batches(
            clients_, config_.native_mode,
            [this](const ClientState& cs, const uint8_t* data, size_t len) {
                return send_to_client_impl(data, len, cs.addr);
            });

        // Retail sends the world clock about twelve times a second; at a
        // 16 ms tick, every fifth is 80 ms.
        const bool world_clock_due = ++world_clock_tick_ % 5 == 0;
        // Every three seconds at a 16 ms tick.
        const bool cooldown_probe_due = cooldown_probe_ && world_clock_tick_ % 188 == 0;
        // Before anything that can kill, not after: a death queued by this
        // pass belongs to the next one. `tick_lingering_zones` runs inside
        // the pass, so flushing further down sent a field's kill in the
        // same frame as the number that was meant to be drawn for it --
        // which is the very thing the queue exists to prevent.
        tick_stage_guard_.run(aoc::metrics::TickPart::Deaths, [&] {
            for (auto& [client_key, cs] : clients_) {
                if (cs.phase < ClientState::CONNECTED) continue;
                flush_deaths(cs, cs.addr, client_key);
            }
            // What a freshly opened mob is worth, before anything can hit it.
            flush_npc_health();
        });
        server_load_.lap(aoc::metrics::TickPart::Deaths);
        tick_stage_guard_.run(aoc::metrics::TickPart::Population, [&] {
            tick_monster_population();
            tick_population_gates();
        });
        server_load_.lap(aoc::metrics::TickPart::Population);
        tick_stage_guard_.run(aoc::metrics::TickPart::Gathering, [&] {
            // Before tick_foliage_cells()/tick_gatherable_actors(): a suppression this call applies (an Add) and the rare's
            // own first open must land in the same combat tick as each other -- the next pass of the population cadence both
            // ticks keep, not this one (only a harvest's depletion reopens at once: foliage_cell_reopen_now).
            tick_gatherable_spawns();
            // A harvest is paid the tick it falls due, as retail pays it: one server tick past ServerStartTime + Duration
            // in every captured tree harvest (+0.001 to +0.029 s, docs/gathering-wire.md "Harvest timing"). Left to the
            // connection's 200 ms heartbeat alone it came 0.16-0.34 s late (live probe 2026-10-12). Before
            // tick_foliage_cells, so the depleted instance's reopen goes out in the same tick.
            for (auto& [client_key, cs] : clients_) {
                if (cs.phase < ClientState::CONNECTED || !cs.gathering || !cs.gathering->due(synchronized_seconds())) continue;
                try {
                    finish_gathering(cs, cs.addr, client_key);
                } catch (const std::exception& ex) {
                    spdlog::error("[Gathering] the harvest of {} due this tick could not be paid: {}", client_key, ex.what());
                }
            }
            tick_foliage_cells();
            tick_loot_piles();
            tick_pile_channels();
            tick_gatherable_actors();
        });
        server_load_.lap(aoc::metrics::TickPart::Gathering);
        tick_stage_guard_.run(aoc::metrics::TickPart::World, [&] {
            if (node_layouts_) {
                static const int node_layout_opens =
                    static_cast<int>(aoc::config::dev_settings::uint("AOC_NODE_LAYOUT_OPENS_PER_TICK"));
                node_layouts_->tick(clients_, population_tick_ms_,
                                    node_layout_opens > 0 ? node_layout_opens : population_opens_per_tick_);
            }
            // Timed plot phases end by themselves (NodePlots::expire_phases); same lock as the RPC path.
            if (node_plots_) node_plots_->expire_phases(static_cast<int64_t>(synchronized_seconds()));
            if (mayor_commissions_) mayor_commissions_->tick();
            if (mayor_node_boons_) mayor_node_boons_->tick();
            if (settlement_generation_) settlement_generation_->tick();
            if (node_maintenance_) node_maintenance_->tick();
            if (freehold_upkeep_) freehold_upkeep_->tick();
            // The lawless zones: who stands in which, held and buffed (features/lawless/net/lawless_zones.h); it gates its own once-a-second
            // cadence on the dt it is given. client_mu_ is held since the lock_guard above, and the pass sends the holds through PvpFlags.
            if (lawless_zones_) {
                const bool passed = lawless_zones_->tick(std::chrono::duration<double>(tick_started - lawless_told_at).count());
                if (passed) settle_ship_zones();   // a pass that ran judges the ships' own places too (boats.cpp)
            }
            // Node wars: phases that ran their time, and who is flagged where (node_wars.inl), at the lawless pass's cadence.
            if (node_wars_) node_wars_->tick(std::chrono::duration<double>(tick_started - lawless_told_at).count());
            lawless_told_at = tick_started;
            warm_ground_near_players(tick_started);   // the collision round the players, read ahead on its own thread (npc_movement.inl)
            if (buy_orders_) buy_orders_->tick();
            if (mayor_elections_) mayor_elections_->tick();  // each node's phases, the pushes, the ban check (elections.inl)
            tick_dynamic_events();  // the world events' timers, respawns, stands and GameState field 32 (dynamic_events.inl)
            tick_creature_adds();   // the creatures an effect stood: stands, retirements, corpses (creature_adds.inl)
            if (marketplace_) marketplace_->tick();
            if (mail_) mail_->tick();  // the 30-day expiry and the owed sales, at most every 60 s (mail.inl)
            if (plot_actors_) plot_actors_->tick(clients_, world_object_radius_cm_, population_tick_ms_, population_opens_per_tick_);
            if (construction_delivery_) construction_delivery_->tick(clients_, std::chrono::steady_clock::now());
            mesh_actors_.tick(clients_, population_tick_ms_, population_opens_per_tick_);
            // The freeholds' wells and houses: who is shown which, on the world objects' radius and cadence; the component gates its
            // own cadence (features/freeholds/net/freehold_buildings.h, docs/freeholds.md "What stands").
            freehold_buildings_.tick(clients_, world_object_radius_cm_, world_object_tick_ms_, world_object_opens_per_tick_);
            // Native mode only: the replay stream's own clients are never shown another character.
            if (config_.native_mode && !is_relay_mode()) {
                if (!remote_switches_initialized_) {
                    remote_players_.nudge_weapons = !aoc::config::dev_settings::flag("AOC_REMOTE_WEAPON_NUDGE_OFF");
                    remote_players_.floor_base = !aoc::config::dev_settings::flag("AOC_REMOTE_FLOOR_BASE_OFF");
                    static const auto& floor_ladder = aoc::config::dev_settings::text("AOC_REMOTE_FLOOR_NUDGE_LADDER_MS");
                    remote_players_.set_floor_ladder(floor_ladder);
                    remote_players_.level_up_views = !aoc::config::dev_settings::flag("AOC_REMOTE_LEVEL_UP_OFF");
                    remote_players_.appearance_views = !aoc::config::dev_settings::flag("AOC_REMOTE_APPEARANCE_OFF");
                    remote_players_.dev_observer_disguise = !aoc::config::dev_settings::flag("AOC_DEV_OBSERVER_DISGUISE_OFF");
                    remote_switches_initialized_ = true;
                }
                remote_players_.tick(clients_, std::chrono::steady_clock::now(), player_radius_cm(),
                                     population_opens_per_tick_, population_tick_ms_);
            }
            tick_world_objects();
            // The lifts' gates and platforms, at their own rate (elevators.inl).
            tick_elevators();
            // Crates on the ground: drops and pick-ups due, who sees which
            // (crate_drop.inl).
            tick_relic_world_spawns();
            tick_dropped_crates();
            // A scheduled !restart: its warnings, and the shutdown at zero (features/operations/net/announce_restart.inl).
            tick_restart_schedule();
            // The trade wagons a GM put into the world: who sees which, on the
            // world objects' cadence (caravans.inl).
            tick_caravans();
            // The players' ships, as they sail, to the players who see them: on
            // the relay's own 67 ms step (ship_views.inl).
            tick_ship_relays();
            // Parked ships stay targetable/sinkable in PvP and pause their logout timer in combat (#1939).
            settle_parked_ship_hulls();
            // A ship's hull whose ship went without it (a connection that restarted or left) leaves the combat world (ship_damage.cpp).
            sweep_ship_hulls();
            // A mount left standing on a ship's deck goes with the ship (ship_views.inl).
            carry_deck_mounts();
            // A quest object being used: its channel's ticks, and its effects
            // when done (quest_objects.inl).
            tick_quest_object_uses();
            // An AFK fishing session's bite, reel, catch and end, on its own clock (fishing.inl).
            tick_fishing();
        });
        server_load_.lap(aoc::metrics::TickPart::World);
        tick_stage_guard_.run(aoc::metrics::TickPart::Abilities, [&] {
            tick_lingering_zones();
            cast_.tick(std::chrono::steady_clock::now());
            world_.tick(std::chrono::steady_clock::now());
        });
        server_load_.lap(aoc::metrics::TickPart::Abilities);
        tick_stage_guard_.run(aoc::metrics::TickPart::Ai, [&] {
            party_service_.tick(std::chrono::steady_clock::now());   // pending party invitations that ran out
            trade_service_.tick(std::chrono::steady_clock::now());    // pending trade requests that ran out, and the P2 that is due
            duels_.tick(std::chrono::steady_clock::now());            // an invite that ran out, a countdown that finished, a duelist brought down (features/duels)
            duel_relay_.pump();                                       // a DuelCenter open a connection could not take whole yet
            // Every character's air: a head under water drains its reserve, an empty one drowns, a surfaced one refills
            // (features/players/net/game_server_breath.cpp, docs/breath.md).
            tick_breath(tick_started);
            // Lava and the kill floors: each Env_Hit_Volume_C's clock, and its hit on the characters it touches
            // (features/players/net/game_server_env_hits.cpp, docs/env-hit-volumes.md).
            tick_env_hits(tick_started);
            tick_wardrobe_mail(tick_started);
            if (guild_service_) guild_service_->tick();               // pending guild invitations that ran out
            // A cached party row is only kept for a character still in a party (offline members included).
            party_frame_.prune([this](const std::string& id) { return party_service_.in_party(id); });
            // After the zones, because a creature killed by a field must not
            // swing in the same pass, and before the per-connection work
            // below, so a blow it lands is replicated by that work rather
            // than waiting a tick.
            // What the creatures cost (docs/monster-ai-cost-results.md): the idle
            // index's switch (world/npc_combat.h `set_indexed`), for the effects'
            // and the respawns' passes.
            npc_combat_.set_indexed(config_.combat.idle_index);
            // The navmesh's regions round the players, read ahead (npc_navmesh.inl).
            tick_nav_read_ahead();
            for (auto& [key, client] : clients_) {
                if (client.phase < ClientState::CONNECTED) continue;
                drain_held_effect_windows(client, client.addr, key);
                drain_deferred_effect_costs(client, client.addr, key);
                drain_intercept_travel(client, client.addr, key);
                drain_contact_windows(client, client.addr, key);
            }
            tick_npc_attacks();
            // Creatures regain health at their own HealthRegeneration, once a
            // second, in and out of combat (`heal.regeneration`,
            // npc_attacks.inl; docs/creature-ai.md, "Health").
            tick_npc_regeneration();
        });
        server_load_.lap(aoc::metrics::TickPart::Ai);
        tick_stage_guard_.run(aoc::metrics::TickPart::World, [&] {
            // Sport fishing: chum landing, the casts, the fish's problems and the counters' ticks, the
            // corpses, every player's grounds radar (sport_fishing.inl).
            tick_sport_fishing();
        });
        server_load_.lap(aoc::metrics::TickPart::World);
        tick_stage_guard_.run(aoc::metrics::TickPart::Movement, [&] {
            // A GM's test walk (`!walk`), after the swings: a creature that
            // died in them stops here, with its stop sent, rather than taking
            // one more step as a corpse.
            tick_ambient_walks();
            tick_npc_movement();
        });
        server_load_.lap(aoc::metrics::TickPart::Movement);
        // Filled by the respawns, read by every connection's pass below.
        std::vector<uint64_t> stood_up;
        tick_stage_guard_.run(aoc::metrics::TickPart::Respawns, [&] {
            // Corpses: their loot's public switch, and taken away on time
            // (mob_loot.inl) -- before the respawns, which (with
            // `respawn.independent_of_corpse` off) wait for them.
            tick_mob_corpses();
            // The population's points (round 2, stage 4,
            // monster_population.inl): every death since the last pass noted
            // on its point, whatever dealt it, and each point whose respawn
            // time has come since its death stands a new actor up, its
            // corpse lying on beside it. The death journal is drained here
            // with the switch off too.
            tick_population_slots(std::chrono::steady_clock::now());
            const auto standing_up = npc_combat().due_to_respawn(std::chrono::steady_clock::now());
            for (const auto actor : standing_up) {
                // A population creature whose point stands a new actor never
                // stands its own corpse back up: one that reached here
                // unnoticed is noted on its point now instead.
                if (creature_ai().respawn.independent_of_corpse && population_respawns_anew(actor)) {
                    note_population_death(actor);
                    continue;
                }
                // Not while its corpse, loot and all, is still there: here the
                // corpse and the creature that stands back up are one actor,
                // so the respawn waits (`respawn.independent_of_corpse` off,
                // and a roster or GM creature always).
                // Nor while a population gate holds it: it stands up, whole, when the gate opens
                // (apply_population_gates) -- or, the corpse gone, as the open gated alternative of its slot if
                // there is one (the slot rule, docs/population-gates.md), never as an ungated one.
                if (population_gate_closed_.count(actor)) {
                    if (!corpse_still_there(actor) && redraw_population_actor(actor)) corpses_gone_.erase(actor);
                    continue;
                }
                if (corpse_still_there(actor)) continue;
                // Opened again as whatever stands up, the corpse being gone.
                corpses_gone_.erase(actor);
                // Draws again for this point first. When the draw lands on a
                // different creature, that one stands up in the old one's
                // place, whole and with no grudge, and the actor is closed on
                // every connection for the population tick to open again as
                // the new class -- so it is not also respawned here, or
                // announced as a respawn.
                if (reroll_population_actor(actor)) continue;
                // Same creature, same actor. A hunting carcass always takes
                // this path. Re-read the node's curve before it stands up, or
                // a rank change since it last stood reopens at the old offset.
                // When the level did change, its views are dropped below: the
                // connections that have it open hold the old level.
                const bool releveled = refresh_population_level(actor);
                if (const auto* corpse = npc_combat().find(actor)) {
                    for (const auto& on : corpse->status.effects) {
                        const auto* rec = effect_records().find(on.name);
                        if (!rec || !rec->hidden()) hide_npc_effect(actor, on);
                    }
                }
                npc_combat().respawn(actor);
                stand_attached_character(actor);
                npc_aggro_.forget(actor);
                if (auto* npc = npc_combat().mutable_find(actor)) {
                    respawn_at_home(*npc);   // npc_movement.inl
                    // After respawn_at_home, which counts this spawn: the spawn grants' draws are seeded by that
                    // count, and rolled before it they repeat the previous life's (the population redraw counts
                    // first too, monster_population.cpp).
                    apply_npc_spawn_effects(actor);
                    // An untouchable actor only ever goes down to a harvest
                    // (npc_combat.h's own `kill`), whose own carcass IC this
                    // respawn leaves locked -- dropping every connection's
                    // population view forces the next population tick to reopen
                    // it from scratch, with a fresh IC content block rather than
                    // the locked delta the harvest's own finish left standing
                    // (docs/gathering-wire.md "Hunting carcass", "Harvest"). The
                    // carcass' own guids (guids.interactable included) are fixed
                    // at mint time and never re-minted -- this is what "fresh"
                    // means here, not a new NetGUID.
                    // A creature that carries hunting ids needs it as much, untouchable
                    // or not (Hunting_Hawk, _Ram, _MountainLion, _Alligator are not):
                    // the emitter opens a dead one WITHOUT its IC (issue #198,
                    // NpcEmitter::build_monster_payload), and only a reopen puts the
                    // IC back -- the in-place respawn below sends health and
                    // is_dead alone. The same reopen also gives a harvested
                    // creature of those classes a fresh IC after its respawn,
                    // where the harvest's lock used to stay on it.
                    const auto pop = population_actors_.find(actor);
                    const bool carcass = pop != population_actors_.end() &&
                                         pop->second.placement.hunting_interactable_component_def != 0;
                    // A level that changed needs the reopen as much (the `else if`):
                    // Level and DynamicLevelAmount (UCharacterInfo handles 13 and 14)
                    // go out in the open (NpcEmitter::npc_info_properties), and
                    // nothing below sends them again. Its own statement, so that the
                    // line it follows stays as test_harvest_interrupt pins it.
                    if (npc->untouchable || carcass) drop_population_views(actor);
                    else if (releveled) drop_population_views(actor);
                    // Its stroll ended with its death (`ambient_walk_.forget`); a creature standing up in place is not opened
                    // again on the connections that already have it, so it is registered here.
                    if (pop != population_actors_.end()) ambient_creature_opened(*npc, pop->second.placement);
                }
                log_population_state(actor, "respawned");
                stood_up.push_back(actor);
                if (const auto* npc = npc_combat().find(actor)) note_event(actor, "revive", {}, {}, npc->health);
            }
        });
        server_load_.lap(aoc::metrics::TickPart::Respawns);
        uint64_t players_in_world = 0;   // arise_players_online: stored after this loop, under client_mu_
        tick_stage_guard_.run(aoc::metrics::TickPart::Players, [&] {
            for (auto& [client_key, cs] : clients_) {
                if (cs.phase < ClientState::CONNECTED) continue;
                for (const auto actor : stood_up) respawn_npc(cs, cs.addr, client_key, actor);
                // A stun or a knockdown that has landed on a caster ends the use
                // still playing, before its hits are drained below
                // (docs/abilities.md, "Cancelling a cast").
                interrupt_locked_uses(cs, client_key);
                // A multi-tick area's own ticks (`pending_sweeps`) are drained
                // there too, and a use that queued only those -- Blizzard
                // standing still -- has no pending hit to get it there
                // (merge of develop, 2026-09-27: it waited for the heartbeat).
                cancel_moved_casts(cs, cs.addr, client_key);
                if (!cs.pending_hits.empty() || !cs.pending_sweeps.empty())
                    drain_pending_hits(cs, cs.addr, client_key);
                release_cast(cs, cs.addr, client_key);
                end_capped_hold(cs, cs.addr, client_key);
                expire_active_ability(cs, cs.addr, client_key);
                // A press parked because another use was still queued ahead
                // of it, tried again now that clock has moved on
                // (`ClientState::parked_trigger`, abilities/parked_trigger.h).
                if (cs.parked_trigger.parked()) retry_parked_trigger(cs, cs.addr, client_key);
                lapse_held_effects(cs, cs.addr, client_key);
                if (world_clock_due) replicate_world_clock(cs, cs.addr, client_key);
                // The time of day of a client on the world clock: its scalars, a jump, and the game time again
                // every ten seconds or so (world_time.inl).
                if (world_clock_due) tick_world_time(cs, cs.addr, client_key);
                advance_cooldowns(cs, cs.addr, client_key);
                // A held Sprint's Stamina, on its own 0.25 s clock. Here
                // rather than in the heartbeat, which is a second apart and
                // would fold four steps into one delta where retail sends
                // four.
                if (!cs.drains.empty()) drain_held_costs(cs, cs.addr, client_key);
                end_rest_if_broken(cs, cs.addr, client_key);
                // A harvest walked away from, or died in (game_server_gathering.inl).
                interrupt_gathering_if_broken(cs, cs.addr, client_key);
                // A loot window walked away from, or whose corpse is gone (mob_loot.inl).
                close_corpse_window_if_left(cs, client_key);
                if (cooldown_probe_due) probe_cooldown(cs, cs.addr, client_key);
            }
            // All combat, vitals and effect mutations for this pass have landed: build the seated-character and
            // party-frame lookup once here under a single WorldState lock so every member reads consistent post-tick
            // state without per-connection WorldState mutex acquisitions.
            party_frame_relay_.begin_pass();
            for (auto& [client_key, cs] : clients_) {
                if (cs.phase < ClientState::CONNECTED) continue;
                const auto* seated = party_frame_relay_.seated(client_key);
                if (seated && !cs.bot) ++players_in_world;
                // A bot has no client to draw a frame (ClientState::bot): its frame could never go out (t_d28a1681).
                if (!cs.bot &&
                    ((seated && bots_.party_viewer(client_key, seated->name)) ||
                     (seated && party_service_.in_party(seated->id)) ||   // a real party (features/party)
                     party_frame_.has_frame(client_key)))
                    party_frame_.tick(client_key, std::chrono::steady_clock::now());
            }
        });
        party_frame_relay_.end_pass();
        aoc::metrics::g_metrics.players_online.store(players_in_world, std::memory_order_relaxed);
        aoc::metrics::g_metrics.connections.store(clients_.size(), std::memory_order_relaxed);
        aoc::metrics::g_metrics.npc_actors.store(population_actors_.size(), std::memory_order_relaxed);
        server_load_.lap(aoc::metrics::TickPart::Players);
        // `batches` flushes and clears every cs.active_batch in its own
        // destructor, right here, still under client_mu_ (it is a local
        // about to go out of scope with the lock).
        } catch (const std::exception& ex) {
            party_frame_relay_.end_pass();   // the pass threw before its own end_pass: no stale index into the next pass
            spdlog::error("[Combat] a combat pass failed and was skipped: {}", ex.what());
        } catch (...) {
            party_frame_relay_.end_pass();
            spdlog::error("[Combat] a combat pass failed and was skipped: {}",
                          aoc::metrics::TickStageGuard::kNotStdException);
        }
        // `batches` flushed every connection's sends on the way out of the try.
        server_load_.lap(aoc::metrics::TickPart::Network);
        server_load_.end();
        // client_mu_ is released: from here its other users have at least
        // the rest before the next pass takes it back.
        schedule.end(std::chrono::steady_clock::now());
        const auto pass_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - tick_started).count();
        aoc::metrics::g_metrics.record_tick(static_cast<uint64_t>(pass_ns));
        last_pass_ms_ = static_cast<double>(pass_ns) / 1e6;
    }
}

void GameServer::respawn_npc(ClientState& cs, const sockaddr_in& addr, const std::string& client_key,
                 uint64_t actor_guid, bool announce) {
    namespace emit = aoc::protocol::emit;
    // See `replicate_npc_health` (game_server_combat.inl): gate on
    // `watching`, not `npc_observed` + `channel_for`, so a GM spawn's
    // respawn is not sent to a connection it was never opened on.
    auto* npc = npc_combat().mutable_find(actor_guid);
    const auto channel = npc ? watching(cs, *npc) : 0;
    if (!npc || !npc->combat_guid || !channel) return;
    replicate_npc_health(cs, addr, client_key, actor_guid);
    const auto block = emit::NpcCombatCodec::is_dead(npc->combat_guid, npc->server_id,
                                                    npc->randomizer, false);
    if (!send_reliable_blocks(cs, addr, client_key, channel, block))
        spdlog::warn("[Combat] The respawn of {} could not be sent", npc->id);
    else if (announce)
        spdlog::info("[Combat] {} stands back up with {} health", npc->id, npc->max_health);
}

// General_Unstuck's hit (key 1, record 0x5429e733ba080001, design/ability-hits.json:36106) lands at 5.7667 s of its montage
// (design/ability-timing.json:13290, "hit_times"); the use may be cancelled with Esc until then (design/ability-cancels.json:1924).
static constexpr double kUnstuckHitSeconds = 5.7667;

bool GameServer::handle_unstuck_use(ClientState& cs, const sockaddr_in& addr, const std::string& client_key,
                                    uint64_t ability_id) {
    if (ability_id != aoc::abilities::kGeneralUnstuckAbility) return false;
    const auto state = character_states_.snapshot(client_key);
    if (!state || state->dead) return false;
    // A second press while the first montage plays is the same use.
    if (!cs.unstuck_due) {
        cs.unstuck_due = std::chrono::steady_clock::now() + std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                                                                std::chrono::duration<double>(kUnstuckHitSeconds));
        spdlog::info("[Combat] {} uses General_Unstuck; its hit lands in {:.2f} s", state->identity.name, kUnstuckHitSeconds);
    }
    return true;
}

void GameServer::settle_unstuck(ClientState& cs, const sockaddr_in& addr, const std::string& client_key) {
    if (!cs.unstuck_due || std::chrono::steady_clock::now() < *cs.unstuck_due) return;
    cs.unstuck_due.reset();
    const auto state = character_states_.snapshot(client_key);
    if (!state || state->dead) return;
    spdlog::info("[Combat] {}'s General_Unstuck lands; entering normal death and respawn flow", state->identity.name);
    character_states_.set_current(state->identity.id, aoc::world::Vital::Health, 0.0f);
    if (telemetry_.on(aoc::telemetry::Family::Combat)) telemetry_death(client_key, aoc::telemetry::DeathCause::Unstuck, {});
    npc_aggro_.forget_player(client_key);
    character_states_.set_in_combat(state->identity.id, false);
    // General_Unstuck drops 100% of crafting materials into the ash pile (0% destroyed, 0% kept) and applies normal death
    // Glint loss (R3) and corrupted drops (R5), so players cannot use Unstuck to fast-travel materials safely (docs/player-death-ashes.md).
    mark_unstuck_death_for_ashes(client_key);
    settle_player_death(cs, addr, client_key);
}

void GameServer::settle_player_death(ClientState& cs, const sockaddr_in& addr, const std::string& client_key) {
    namespace emit = aoc::protocol::emit;
    using Step = aoc::net::PlayerDeathReconciler::Step;
    using Action = aoc::net::DeathAction;
    // Asked of every connection on every pass: the seat's identity and death are read off the character
    // (`WorldState::read`), not a whole snapshot's copy. The steps that want the whole character -- the experience
    // debt, the pools' reset -- copy one when they run.
    struct Seat {
        aoc::world::CharacterIdentity identity;
        bool dead = false;
        std::chrono::steady_clock::time_point died_at{};
    };
    const auto seat = [&] {
        return character_states_.read(client_key, [](const aoc::world::Character& character) {
            return Seat{character.identity(), character.dead(), character.died_at()};
        });
    };
    auto state = seat();
    if (!state) return;
    // Its respawn point is stored as its position while it lies dead, and where it stands once it is up, so a server
    // killed meanwhile does not bring it back alive where it fell (R15-4; `hold_dead_respawn`). First, ahead of
    // every early return below.
    hold_dead_respawn(cs, client_key, state->dead);
    if (state->dead) {
        pvp_hostility_.clear_character(state->identity.id);
        cs.pvp_attack_intent.reset();
    }
    if (config_.native_mode && state->dead) {
        if (const auto whole = character_states_.snapshot(client_key)) settle_experience_debt(cs, client_key, *whole);
        state = seat();
        if (!state) return;
    }
    // Whether the experience debt above can be written at all: `settle_experience_debt` returns without marking the
    // death when the design data it reads is missing (no debt profile, no multiplier curve, no stat to read), and no
    // retry changes that. The same reads, in the same order as its early returns before the write; the write itself
    // failing is the transient case it retries (test_pvp_harm_flag_pins keeps the two lists the same).
    const auto debt_can_settle = [&] {
        try {
            ensure_stat_design();
            const auto& profile = effect_records().experience_debt_profile();
            if (!profile || !stat_design_) return false;
            if (!stat_design_->curve(profile->corruption_multiplier_curve)) return false;
            const auto whole = character_states_.snapshot(client_key);
            if (!whole) return false;
            const auto use = effects().use_of(*whole, 1.0f, true);
            return use.caster_stat(profile->corruption_tier_stat) && use.caster_stat(profile->debt_multiplier_stat);
        } catch (const std::exception& error) {
            // settle_experience_debt has just warned about the same reads on this pass.
            spdlog::debug("[Combat] Experience debt of {} cannot be read; its death settles without it: {}",
                          state->identity.name, error.what());
            return false;
        }
    };
    // The ashes (features/players/net/player_ashes.h, docs/player-death-ashes.md): what the death takes of the bags, once a death. BEFORE the Corruption
    // comes off below -- its first ask latches the Corruption_Tier the death found, which is the tier of the corrupted drop -- and for a bot as for a
    // player (this runs for every connection, the native batch's `actor_transitioned` and the strike paths alike). The Corruption comes off whatever the ask
    // said: the tier read has no failure to wait for (a design without the curve is tier 0, `PlayerAshesRelay::corruption_tier`), and a design that is broken for good must not
    // keep the Corruption on for good.
    if (state->dead) latch_death_kill_credit(cs, client_key, cs.char_id, state->died_at, state->identity.level);
    if (state->dead) settle_player_ashes(cs, client_key);
    // A Combatant who dies is NonCombatant again (docs/pvp-flag.md). After the experience debt above, which reads
    // Combatant for its multiplier; a debt not written yet (it retries) keeps the tier until it is, and a debt that
    // cannot be written (`debt_can_settle`) does not hold it: the Corruption the death takes off and the end of the
    // tier would otherwise wait for a settlement that never comes.
    if (state->dead) {
        const bool debt_open = config_.native_mode
            && cs.experience_debt_death != state->died_at && debt_can_settle();
        if (!debt_open) {
            // A death takes Corruption off once, after the debt that reads the tier and before the Combatant is taken
            // off (docs/pvp-corruption.md); a store that failed leaves the death unsettled and the next pass asks again.
            const float held_before = pvp_flags_.held(cs.char_id).corruption;
            const bool had_corruption = cs.corruption_lost_death != state->died_at && held_before > 0.0f;
            if (cs.corruption_lost_death != state->died_at &&
                (!should_cleanse_corruption_on_death(cs, client_key, cs.char_id, state->identity.name, state->identity.level) ||
                 pvp_flags_.corruption_lost(client_key, cs.char_id, state->identity.name).refused.empty()))
                cs.corruption_lost_death = state->died_at;
            pvp_flags_.died(client_key, cs.char_id, state->identity.name);
            if (had_corruption && cs.corruption_lost_death == state->died_at &&
                pvp_flags_.held(cs.char_id).corruption < held_before)
                record_cleanse_cooldown_on_death(cs.char_id);
            if (cs.corruption_lost_death == state->died_at) {
                hostile_assists_.clear_victim(cs.char_id);
                last_death_kill_credit_.erase(cs.char_id);
            }
        }
    }
    if (state->dead) {
        if (const auto* pet = standing_pet(client_key))
            take_pet_summon_off(client_key, pet->effect_id);
        dismiss_pet(cs, client_key, "its owner died");
    }
    if (state->dead) {
        channel_death_service_.on_target_died(character_actor(client_key));
        channel_death_service_.clear_channels_for_caster(client_key);
    }
    // An Unstuck still owing its hit dies with the character: a dead one is not killed again when the timer was due (handle_unstuck_use).
    if (state->dead) cs.unstuck_due.reset();
    if (state->dead) {
        end_rest(cs, addr, client_key, "died");
        end_held_effect_windows(cs, client_key);
        end_contact_windows(client_key);
        end_intercept_travel(cs, client_key);
        for (auto& receipt : cs.use_receipts) receipt.deferred_cost = false;
        if (cs.emote_use) {
            const auto emote = *cs.emote_use;
            end_ability(cs, addr, client_key, emote.ability);
            send_client_end_ability(cs, addr, client_key, emote.instance);
            aoc::net::take_back_use(cs, emote.ability, emote.instance, std::chrono::steady_clock::now(),
                                    [](const auto&) { return false; });
            aoc::net::forget_receipt(cs, emote.instance);
        }
    }
    // A crate on the back comes off where they died, once a death and
    // whatever killed them (crate_drop.inl, world/death_crate_drop.h):
    // first, so it depends on nothing the wire steps below need -- not
    // a pawn ready, not a flag that went out. A crate mule out is put
    // away below and lays its own crates beside where it stood.
    if (state->dead) settle_death_crate(cs, client_key);
    // The worn gear's wear, once a death (net/durability_service.h, docs/durability.md
    // "A death"): retail's 302 is in the frame of the 112 below.
    if (state->dead) durability().settle_death_wear(cs, client_key);
    // A Rowboat goes with its owner (BP_RowBoatBase's bDestroyIfCreatureOwnerInvalid,
    // client record; the task's despawn on death): put away as by its
    // Desummon, the item and its durability untouched. A ship's rider gets off.
    if (state->dead && cs.riding_boat)
        boat_dismount(cs, client_key, "its rider died");
    if (state->dead && cs.active_boat && cs.active_boat->kind == aoc::net::BoatKind::Rowboat)
        rowboat_put_away(cs, client_key, "its owner died");   // boats.inl
    else if (state->dead) boat_dismount(cs, client_key, "its rider died");   // boats.inl
    // A deploy preview, and the Deploy_Vehicle cast that would place it, end with the death (INFERRED: no capture of a
    // death mid-cast; the client's own cancel, boats.inl cancel_deploy_preview, is the path). Nothing rises, the item
    // is not worn, and the 136 takes the client's marker down, even if a revive lands before the cast would have ended.
    if (state->dead) cancel_deploy_preview(cs, client_key, state->identity.name, "its owner died");   // boats.inl
    // A dead player leaves every creature's map at once, not at that
    // creature's next scanning prune (docs/game/threat.md 5): nobody keeps
    // a grudge on a corpse, a taunt from one ends, and whoever was next
    // on the map is the target on the next combat tick.
    if (state->dead) npc_aggro_.forget_player(client_key);
    if (state->dead && caravans_.drives_a_wagon(client_key))
        caravans_.dismount(cs, client_key, "its driver died");
    // A trade or a request it is in ends once a death, by `died_at`, as the gear's wear above is settled: this runs on every keepalive while it lies dead, and
    // none opens under the death (a request or an answer is refused while either player is dead); a later death ends it (trade_service.h, died; docs/player-trade.md:3469-3481).
    if (state->dead) trade_service_.died(client_key, state->died_at);
    // A duel it is in: the other wins an active one, an unstarted one is dropped (features/duels/net/duel_service.h, died); a duel that is gone makes the repeat a no-op.
    if (state->dead) duels_.died(client_key);
    // And its air: a corpse holds no breath, and General_Drowning, a granted passive, would outlive the death (EffectHolder::reap) and tick on it.
    if (state->dead) clear_breath(cs, client_key);
    const auto now = std::chrono::steady_clock::now();
    // A test bot (`ClientState::bot`, net/test_player.h) has no pawn of its own and never will: `TestPlayerRelay::login`
    // streams nothing to it, so its character replication is never ready. Its death and revive are the server's alone --
    // the reset, the cancelled use, the "has died" line -- and the steps that would tell its own client are settled
    // without a send (docs/open-defects.md, "A player killed by another player does not fall", gap 3). The players who
    // watch it are told by its upkeep (`show_death_to_viewers`, RemotePlayers' vitals), not here.
    const bool pawnless = cs.bot;
    const auto pass = cs.player_death.plan(state->dead, state->died_at, now,
                                           cs.character_replication.ready() || pawnless, config_.player_revive_seconds,
                                           cs.active_mount.has_value(),
                                           cs.respawn.holds_timer(state->dead, state->died_at, now));

    const auto combat_info = allocate_player_block(client_key).base + 22;
    for (const auto action : pass.actions) switch (action) {
    case Action::Revive:
        // What the client's own timer would have sent: the argless
        // Respawn, the server's pick of a respawn point -- once a death.
        // A pick it cannot be moved to, or none at all, and the player is
        // stood up where it lies; so is one whose move was given up
        // (`kTimerHold`) on a later pass: nothing may keep it down.
        if (cs.respawn.first_timeout(state->died_at) &&
            respawn_at_server_pick(cs, addr, client_key, "the server's respawn timer")) {
            spdlog::info("[Respawn] {} has been down {:.0f} s without a respawn from the client; the server's "
                         "Respawn sends them to a respawn point", state->identity.name, config_.player_revive_seconds);
            return;
        }
        revive_player(client_key, fmt::format("after {:.0f} seconds down", config_.player_revive_seconds));
        state = seat();
        // The plan assumed the revive; a character still dead was not
        // stood up, and the next pass asks again.
        if (!state || state->dead) return;
        break;
    case Action::PutMountAway:
        // The dismiss's own teardown (game_server_inventory.inl,
        // `desummon_mount`): off it first -- control back to the
        // character, the rider put down where the mount was, with
        // `position_current`, which the 112 below names -- and then the
        // mount dissolves and its channel is closed once it has gone. It
        // wants `client_mu_` held, as every caller of this holds it: the
        // keepalive, a respawn request, `!revive`.
        spdlog::info("[Mount] {} dies riding; the mount is put away first", state->identity.name);
        desummon_mount(cs, client_key, "its rider died");
        break;
    case Action::SendLocation:
        // Where they fell, for the client's own `LastDeathLocation`.
        // Retail sends the killing blow's impact point, which on a player
        // is the player; this server's best knowledge of that is the last
        // move it was sent.
        if (cs.position_current) {
            const auto& at = *cs.position_current;
            if (!pawnless && !send_pawn_rpc(cs, addr, client_key, kClientSetLastDeathLocation,
                                            emit::LastDeathLocationCodec::parameters(at[0], at[1], at[2])))
                spdlog::warn("[Combat] {}'s last death location could not be sent", state->identity.name);
        }
        break;
    case Action::SendDead:
        if (!pawnless && !send_pawn_blocks(cs, addr, client_key, emit::CombatInfoCodec::player_is_dead(combat_info, true))
            && !cs.closed_by_client) {
            spdlog::warn("[Combat] The death of {} could not be sent; trying again", state->identity.name);
            return;
        }
        cs.player_death.done(Step::Die);
        drop_buff_icons_on_death(cs, addr, client_key);   // a bot's too: its crowd-control clear reaches the viewers
        break;
    case Action::ResetForDeath:
        if (const auto whole = character_states_.snapshot(client_key)) reset_resources(*whole, LifeMoment::Death);
        break;
    case Action::ResetForRevive:
        if (const auto whole = character_states_.snapshot(client_key)) reset_resources(*whole, LifeMoment::Revive);
        break;
    case Action::ReplicateStats:
        // Without the refill on its way the flag would come off a
        // character still standing at zero on the client, which reads as
        // dead to every alive() check there is.
        if (!pawnless && !replicate_character_state(cs, addr, client_key)) {
            spdlog::warn("[Combat] The refilled pools of {} could not be sent; the revive waits for them",
                         state->identity.name);
            return;
        }
        break;
    case Action::SendAlive:
        if (!pawnless && !send_pawn_blocks(cs, addr, client_key, emit::CombatInfoCodec::player_is_dead(combat_info, false))) {
            spdlog::warn("[Combat] The revive of {} could not be sent; trying again", state->identity.name);
            return;
        }
        cs.player_death.done(Step::Revive);
        break;
    }
    if (pass.step == Step::Die) {
        // A use in flight dies with its caster: nothing it would still
        // have launched counts as a launch (`AbilityHistory`), and no field
        // its montage window stood outlives it (`retire_montage_fields`: the
        // retail notify state ends it when the montage is cut).
        cs.ability_history.cancel();
        for (const auto& receipt : cs.use_receipts)
            aoc::net::retire_montage_fields(lingering_zones_, receipt, std::chrono::steady_clock::now());
        spdlog::info("[Combat] {} has died; back on their feet in {:.0f} s unless they ask sooner",
                     state->identity.name, config_.player_revive_seconds);
        note_event(state->identity.name, "death", {}, {});
    } else if (pass.step == Step::Revive) {
        const auto after = character_states_.snapshot(client_key);
        spdlog::info("[Combat] {} is back on their feet with {:.0f} health and {:.0f} mana",
                     state->identity.name, after ? after->health.current : 0.0f,
                     after ? after->mana.current : 0.0f);
    }
    if (state->dead && cs.logout_linger.active() && cs.player_death.shown_dead()
        && cs.corruption_lost_death == state->died_at) {
        // Once a combat-logout lingering player dies and their ashes, debt, and corruption loss have settled,
        // shorten the remaining linger to a short grace window so attackers see the fall-over before reap (#1907).
        cs.logout_linger.shorten_on_death(now, combat_logout_linger_policy());
    }
}

bool GameServer::revive_player(const std::string& client_key, const std::string& why,
                   const std::string& where) {
    const auto state = character_states_.snapshot(client_key);
    if (!state) return false;
    // Stood up where they fell before any keepalive laid their crate
    // down, or with a drop still to be tried again: the last chance this
    // death has to leave it there (crate_drop.inl). Not at an
    // Emberspring: the corpse has been moved there already.
    if (state->dead && where == "in place")
        if (auto* cs = clients_.find(client_key)) settle_death_crate(*cs, client_key, true);
    // The same last chance for the ashes (settle_player_ashes), wherever they are stood up: a death asked before has latched where the body lay, so an
    // Emberspring revive (`where` says so; the corpse has been moved) still lays the pile at the body; a death never asked has no body to offer then.
    if (state->dead)
        if (auto* cs = clients_.find(client_key)) settle_player_ashes(*cs, client_key, true, where != "in place");
    // A death stood up before any keepalive settled it still wears the gear,
    // wherever it is stood up (net/durability_service.h).
    if (state->dead)
        if (auto* cs = clients_.find(client_key)) durability().settle_death_wear(*cs, client_key);
    if (!character_states_.revive(state->identity.id)) {
        spdlog::info("[Combat] {} asked to be revived ({}) and is not dead", state->identity.name, why);
        return false;
    }
    resurrection_.forget(client_key);
    // Up with a full reserve of air, wherever they were when they went down (docs/breath.md).
    if (auto* cs = clients_.find(client_key)) clear_breath(*cs, client_key);
    // And without the Melody the death ended (#1296, docs/bard-music-lifecycle.md). Its Self carrier is granted
    // (`play_music`), so the death's reap leaves it on the corpse, and the music's end could not take it off there
    // (`Character::hold_status` changes nothing on a corpse): it would tick that Melody on beside the next one. Off
    // now, before its next tick, as the breath's General_Drowning is. A Music still playing keeps its own.
    if (auto* cs = clients_.find(client_key)) {
        const auto actor = character_actor(client_key);
        for (const auto& definition : ability_catalog().definitions()) {
            if (definition.shared_cooldown_tag != "Bard_Music") continue;
            const auto* timing = timing_catalog().find(definition.name);
            const auto* list = ability_effect_catalog().find(definition.id);
            if (!timing || !list) continue;
            for (const auto& step : timing->steps)
                for (const auto id : aoc::abilities::sustained_by_step(*list, step, effect_records())) {
                    if (std::find(cs->music_effects.begin(), cs->music_effects.end(), id) != cs->music_effects.end())
                        continue;
                    if (effects().revoke(actor, id))
                        spdlog::info("[Combat] {}'s {} ended with the death; its Self is taken off at the revive",
                                     state->identity.name, definition.name);
                }
        }
    }
    // The Emberspring buff is not granted here: retail gives it on standing up at a respawn whose record names it, to
    // an owner who is neither combatant nor corrupted, so EmberspringService asks for it where the record is known
    // (`grant_respawn_protection`); a revive in place, !revive and the timed revive grant nothing.
    spdlog::info("[Combat] {} is revived {} ({})", state->identity.name, where, why);
    const auto after = character_states_.snapshot(client_key);
    note_event(state->identity.name, "revive", {}, why,
               after ? std::optional<double>(after->health.current) : std::nullopt);
    return true;
}

void GameServer::settle_player_ashes(ClientState& cs, const std::string& client_key, bool reviving, bool body_moved) {
    const auto state = character_states_.snapshot(client_key);
    if (!state || !state->dead) return;
    aoc::net::AshesDeath death;
    death.char_id = state->identity.id;
    death.name = state->identity.name;
    death.class_name = state->identity.class_name;
    death.died_at = state->died_at;
    // Where they lie: the last move the server was sent, where they were last saved when they never moved (as the death crate has it, crate_drop.inl).
    const auto where = cs.position_current ? cs.position_current : cs.position_last_saved;
    if (where && !body_moved) death.body = *where;
    death.yaw_deg = cs.facing_deg;
    // Whether the body died in the air (#1309): the character's newest move (cs.moves, fed by the receive path) was in MOVE_Falling, a jump or a drop. A move on a
    // ship's deck is left out -- the world's ground does not hold the deck, and its floor would be the sea's bed under the ship.
    death.airborne = aoc::world::falling_movement_mode(cs.moves.mode) && !cs.moves.deck;
    player_ashes_.settle(death, std::chrono::steady_clock::now(), reviving);
}

void GameServer::exempt_death_from_ashes(const std::string& client_key) {
    const auto state = character_states_.snapshot(client_key);
    if (!state || !state->dead) {
        // A kill that did not bring the character to dead (an unkillable effect, a death the native batch has not settled yet) has no death to name; the real one is charged as any.
        spdlog::warn("[Ashes] {} is not dead after a kill that costs nothing; no death is exempt", state ? state->identity.name : client_key);
        return;
    }
    player_ashes_.exempt(state->identity.id, state->identity.name, state->died_at);
}

void GameServer::mark_unstuck_death_for_ashes(const std::string& client_key) {
    const auto state = character_states_.snapshot(client_key);
    if (!state || !state->dead) {
        spdlog::warn("[Ashes] {} is not dead after General_Unstuck; skipping drop-all material mark", state ? state->identity.name : client_key);
        return;
    }
    player_ashes_.mark_drop_all_materials(state->identity.id, state->identity.name, state->died_at);
}

// ---- The sink of PlayerAshes (features/players/net/player_ashes.h) ----

std::optional<aoc::items::InventorySnapshot> GameServer::PlayerAshesRelay::inventory_of(const std::string& char_id) {
    return server.inventory_repository().load(char_id);
}

bool GameServer::bags_are_memory_only(const std::string& char_id) const {
    // A `!bot login` bot's bags are held in the TransientInventoryRepository (its `hold` call, "no character row to save an inventory against"): its save never runs a
    // companion write, which a pile's row and a crate's row both are.
    return transient_inventories_ && transient_inventories_->holds(char_id);
}

bool GameServer::PlayerAshesRelay::bags_are_memory_only(const std::string& char_id) {
    return server.bags_are_memory_only(char_id);
}

uint8_t GameServer::PlayerAshesRelay::corruption_tier(const std::string& char_id) {
    const float held = server.pvp_flags_.held(char_id).corruption;
    if (!(held > 0.0f)) return 0;  // none held is tier 0 (design/stat-curves.json:2758), no design asked
    server.ensure_stat_design();
    const auto tier = server.stat_design_ ? aoc::pvp::corruption_rules::corruption_tier(*server.stat_design_, held) : std::nullopt;
    if (!tier) {
        // As the Corruption's damage dampening reads it (corruption_dampening.cpp): a design without the curve is said, and the drop is that of tier 0. This read does not fail:
        // a design that is broken for good would otherwise keep the Corruption on for good (settle_player_death takes it off whatever the ask said).
        spdlog::error("[Ashes] The Corruption of {} cannot be turned into a tier: the stat design lacks the curve {}; the drop is that of tier 0", char_id,
                      aoc::pvp::corruption_rules::kTierCurve);
        return 0;
    }
    return static_cast<uint8_t>(std::clamp(*tier, 0, 255));
}

aoc::pvp::corruption_rules::ItemDropRange GameServer::PlayerAshesRelay::corrupted_drop(uint8_t corruption_tier) {
    if (corruption_tier == 0) return {};  // no design asked: tier 0 drops nothing
    server.ensure_stat_design();
    const auto range = server.stat_design_ ? aoc::pvp::corruption_rules::item_drop_range(*server.stat_design_, corruption_tier) : std::nullopt;
    if (!range) {
        spdlog::error("[Ashes] The entries a Corruption tier {} drops cannot be read: the stat design lacks the curves {} or {}; none are dropped", corruption_tier,
                      aoc::pvp::corruption_rules::kMinItemDropCurve, aoc::pvp::corruption_rules::kMaxItemDropCurve);
        return {};
    }
    return *range;
}

const std::vector<aoc::items::GlintTier>& GameServer::PlayerAshesRelay::glint_tiers() { return server.creature_loot().glint_tiers(); }

uint32_t GameServer::PlayerAshesRelay::glint_destroy_percent() {
    return aoc::config::dev_settings::uint("AOC_GLINT_DEATH_DESTROY_PERCENT");
}

uint32_t GameServer::PlayerAshesRelay::glint_drop_percent() {
    return aoc::config::dev_settings::uint("AOC_GLINT_DEATH_DROP_PERCENT");
}

aoc::players::DeathItemTraits GameServer::PlayerAshesRelay::traits_of(const aoc::items::ItemInstance& item) {
    return aoc::players::death_item_traits(server.design_catalogs().definitions, item);
}

float GameServer::PlayerAshesRelay::max_durability_of(const aoc::items::ItemInstance& item) {
    return aoc::items::max_durability(server.design_catalogs().definitions, item).value_or(0.0f);
}

std::string GameServer::PlayerAshesRelay::account_of(const std::string& char_id) {
    const ClientState* best = nullptr;
    for (const auto& [k, cs] : server.clients_) {
        if (cs.char_id != char_id || cs.account.empty()) continue;
        if (!best || cs.last_activity > best->last_activity) best = &cs;
    }
    if (best) return best->account;
    try {
        return server.character_repository_.account_of(char_id).value_or(std::string{});
    } catch (const std::exception&) {
        return {};
    }
}

std::string GameServer::PlayerAshesRelay::new_id() { return GameServer::random_item_instance_id(); }

std::optional<double> GameServer::PlayerAshesRelay::floor_under(double x_cm, double y_cm, double z_cm) {
    // The world's ground at the point (WorldGround::settle): the landscape -- a node town's own inside its bowl -- and every structure on it. A body that died in the air
    // falls on its own, however high it was, so the reach down has no end. A floor `settle` pushes the point UP onto (the point inside a solid, or buried under the
    // landscape) is no floor under it: nothing then, and the pile stays where it was.
    aoc::world::SettleReach reach;
    reach.down_cm = std::numeric_limits<double>::infinity();
    const auto floor = server.world_ground().settle(x_cm, y_cm, z_cm, {}, reach);
    if (!floor || floor->z > z_cm + aoc::world::WorldGround::kOnFloorCm) return std::nullopt;
    return floor->z;
}

bool GameServer::PlayerAshesRelay::change_fits(const aoc::net::AshesWrite& write) {
    // store's own staging (craft_items) on a copy, writing nothing: the change is new stacks, placed where the vendor's Glint payment places them.
    return !server.equipment_service().craft_items_refusal(write.char_id, write.class_name, write.backpack_capacity, write.takes,
                                                           aoc::net::craft_outputs_of(write.change), write.given_up);
}

bool GameServer::PlayerAshesRelay::nothing_committed(const std::exception& error) {
    return aoc::net::CharacterPersistence::nothing_committed(error);
}

bool GameServer::PlayerAshesRelay::pile_already_stored(const std::exception& error) {
    return dynamic_cast<const aoc::storage::pg::LootPileExists*>(&error) != nullptr;
}

void GameServer::PlayerAshesRelay::resync_inventory(const std::string& char_id) {
    if (!server.postgres_inventory().resync_after_commit(char_id))
        throw aoc::storage::pg::DatabaseError("The death inventory transaction is still completing");
}

std::optional<aoc::net::AshesPile> GameServer::PlayerAshesRelay::stored_pile(const std::string& id) {
    auto row = server.loot_pile_store_.find(id);
    if (!row) return std::nullopt;
    return aoc::net::AshesPile{std::move(row->id), std::move(row->pile), row->x, row->y, row->z, row->yaw};
}

double GameServer::PlayerAshesRelay::pile_lifetime_seconds() {
    return static_cast<double>(GameServer::loot_pile_lifetime_seconds(aoc::world::LootPileKind::Player));
}

aoc::items::InventorySnapshot GameServer::PlayerAshesRelay::store(const aoc::net::AshesWrite& write) {
    // The Glint change is made beside, new stacks (the vendor's Glint payment makes it the same way, vendors.cpp buy_with_glint).
    const auto change = aoc::net::craft_outputs_of(write.change);
    std::optional<aoc::items::InventorySnapshot> after;
    const auto take_and_give_up = [&] {
        server.postgres_inventory().with_reason({aoc::storage::pg::ItemReason::PlayerDeath}, [&] {
            after.emplace(server.equipment_service()
                              .craft_items(write.char_id, write.class_name, write.backpack_capacity, write.takes, change, &GameServer::random_item_instance_id,
                                           GameServer::fdatetime_now_ticks(), write.given_up)
                              .inventory);
        });
    };
    // The pile's rows are the companion of the inventory save (as a take from a pile, loot_piles.inl): the stacks are taken from the bags and the pile is
    // written, or neither -- a crash between two commits would lose the items or duplicate them. INSERTED, not saved over the id: a try made over an earlier try's
    // COMMIT that landed late finds the row (LootPileExists) and takes nothing, where a save would wipe that pile and take the stacks a second time.
    server.postgres_inventory().with_companion(
        [&](aoc::storage::pg::Session& session) {
            // All death writes, including Glint-only losses without a pile row, use an explicit transaction.
            // A potentially durable COMMIT already holds this gate; read-back cannot mistake an in-flight one for a rollback.
            aoc::items::PostgresInventoryRepository::lock_commit(session, write.char_id);
            if (!write.pile) return;
            const auto& pile = *write.pile;
            aoc::storage::pg::LootPileStore::insert_new(session, pile.id, pile.pile, pile.x_cm, pile.y_cm, pile.z_cm,
                                                        GameServer::loot_pile_lifetime_seconds(pile.pile.kind()), pile.yaw_deg);
        },
        take_and_give_up);
    return *after;
}

void GameServer::PlayerAshesRelay::sync_inventory(const std::string& char_id, const aoc::items::InventorySnapshot& after) {
    aoc::net::world_state::CharacterEquipmentSync{server.character_states_, &server.equipment_service()}.apply(char_id, after);
}

bool GameServer::PlayerAshesRelay::register_pile(const aoc::net::AshesPile& pile, double remaining_seconds) {
    // The pile opens to everyone in range from the pile tick that follows (tick_loot_piles), the dead player's own screen included. `remaining_seconds` is
    // the lifetime less the time since the commit, so a try made late does not stand longer than the row does.
    const bool ok = server.register_loot_pile(pile.id, pile.pile, pile.x_cm, pile.y_cm, pile.z_cm, remaining_seconds, pile.yaw_deg,
                                              aoc::net::PlayerPile::stored(pile.pile)).has_value();
    if (ok && pile.pile.owner_corrupted()) server.stamp_corrupted_pile_meta(pile.id, pile.pile.owner_character_id());
    return ok;
}

void GameServer::PlayerAshesRelay::retire_earlier_piles(const std::string& char_id, const std::string& keep_id) {
    // Every other Player pile of this owner that stands in the world: closed (Destroyed) on every connection watching it, its row deleted, forgotten, so a take or an open of it
    // finds no pile (destroy_loot_pile does all four).
    std::vector<uint64_t> older;
    for (const auto& [actor, entry] : server.loot_piles_)
        if (entry.pile.kind() == aoc::world::LootPileKind::Player && entry.pile.owner_character_id() == char_id && entry.id != keep_id) older.push_back(actor);
    for (const auto actor : older) {
        const auto found = server.loot_piles_.find(actor);
        if (found == server.loot_piles_.end()) continue;
        spdlog::info("[Ashes] The earlier pile {} of {} is despawned: the new death's pile {} replaces it", found->second.id, char_id, keep_id);
        server.destroy_loot_pile(actor, found->second);
    }
    // And the rows of one that is not in the world (committed, never registered): it would come back at the next start.
    try {
        server.loot_pile_store_.remove_player_piles_except(char_id, keep_id);
    } catch (const std::exception& error) {
        spdlog::error("[Ashes] The rows of {}'s earlier piles could not be removed: {}", char_id, error.what());
    }
}

void GameServer::PlayerAshesRelay::tell_removed(const std::string& char_id, const aoc::items::InventorySnapshot& before,
                                                const aoc::items::InventorySnapshot& after) {
    const auto key = server.caster_of(char_id);
    auto* cs = key ? server.clients_.find(*key) : nullptr;
    if (!cs) return;  // not on a connection: the next world entry sends the bags whole
    // The Removes of what left the bags, no toast, the dead player's own GUID as the instigator -- the pile's PlayerGuid,
    // as retail's 1921-bit Removes of an own death carry it (docs/gathering-wire.md:694-700).
    if (!server.send_storage_change(*cs, cs->addr, *key, before, after, char_id, "Ashes"))
        cs->equipment_restore_sent = false;  // the containers go out again on the next heartbeat
}

bool GameServer::refused_while_dead(ClientState& cs, const std::string& client_key, std::string_view what) {
    // Asked before every use: the death, its time and the name are all this reads (not a whole snapshot's copy).
    struct Death { std::chrono::steady_clock::time_point at; std::string name; };
    const auto death = character_states_.read(client_key, [](const aoc::world::Character& c) {
        return c.dead() ? std::optional(Death{c.died_at(), c.identity().name}) : std::nullopt;
    });
    if (!death || !*death) return false;
    const auto& name = (*death)->name;
    if (cs.player_death.first_refusal((*death)->at))
        spdlog::info("[Combat] {} is dead and cannot {}; further refusals until the revive are at debug",
                     name, what);
    else
        spdlog::debug("[Combat] {} is dead and cannot {}", name, what);
    return true;
}

bool GameServer::replicate_character_state(ClientState& cs, const sockaddr_in& addr,
                               const std::string& client_key, bool* character_sent) {
    struct FastRead {
        std::string id;
        uint64_t revision = 0;
        bool game_master = false;
        bool alive = true;
        double health_cur = 0.0;
        double health_max = 0.0;
        double mana_cur = 0.0;
        double mana_max = 0.0;
        double common_health_max = 0.0;
        double common_mana_max = 0.0;
    };
    const auto fast = character_states_.read(client_key, [](const aoc::world::Character& c) {
        const auto h = c.health();
        const auto m = c.mana();
        return FastRead{c.identity().id, c.revision(), c.identity().game_master, c.alive(),
                        h.current, h.maximum, m.current, m.maximum,
                        c.common_health_max(), c.common_mana_max()};
    });
    if (!fast) return false;
    const auto now = std::chrono::steady_clock::now();
    bool failed = false;
    // CombatInfo property 14, bPvPForceFlag: declared once, on the class-neutral UCharacterCombatInfo
    // (client type layout, client type layout), so every
    // class's client hears the flag it toggled, not only a Cleric's.
    if (config_.native_mode)
        failed |= !replicate_pvp_force_flag(cs, addr, client_key);
    // The flag's own buff follows it, once the flag itself is out (show_pvp_force_effect, docs/pvp-flag.md "The force
    // flag's icon"): asked on every pass, so a send that failed is tried again and a toggle back is taken off. The echo
    // above goes once per change, to its owner only.
    if (config_.native_mode && cs.pvp_force_sent) show_pvp_force_effect(cs, addr, client_key);
    // The Corruption debuff the character's Corruption says (CorruptionEffect, docs/pvp-corruption.md "The Corruption
    // debuff"): asked on every pass like the icon above, so a tier that moved swaps the effect and a send that failed is tried
    // again. No guard on the character being dead: the records persist through a death, so the pass keeps them standing.
    if (config_.native_mode) {
        ensure_stat_design();
        corruption_effect_.reconcile(client_key, cs.char_id, stat_design_.get());
    }
    const aoc::net::CharacterStateSyncGate::Inputs sync_in{
        .char_id = fast->id,
        .revision = fast->revision,
        .stat_array_key = cs.stat_array_key,
        .owner_info_exported = cs.owner_info_exported,
        .replication_ready = cs.character_replication.ready(),
        .member_status_pending = fast->game_master && (!cs.member_status_sent || !cs.gm_tag_timed),
    };
    if (!cs.character_state_sync.needs_snapshot(sync_in)) {
        // Character revision and replication state are unchanged since the last
        // clean pass: skip the full CharacterSnapshot deep copy while still
        // running lightweight non-snapshot upkeep (throttled remote vitals,
        // combat flags, node roles, tutorials/ignores).
        remote_players_.vitals_changed(clients_, cs.char_id, fast->health_cur, fast->health_max,
                                       fast->mana_cur, fast->mana_max, now,
                                       fast->common_health_max, fast->common_mana_max);
        if (config_.native_mode)
            failed |= !replicate_player_combat_flags(cs, addr, client_key, !fast->alive);
        if (config_.native_mode) {
            const auto& roles = stored_.node_roles(fast->id);
            const auto wire = aoc::nodes::NodeRolesProjection::for_wire(
                roles.mayor, roles.citizen, fast->game_master);
            cs.offer_node_roles(wire.mayor, wire.citizen, [&](int64_t mayor, int64_t citizen) {
                return send_node_roles(cs, addr, client_key, mayor, citizen);
            });
        }
        if (config_.native_mode && cs.character_replication.ready()) {
            tutorials_.tick(client_key, now);
            chat_ignore_.tick(client_key, now);
        }
        if (character_sent) *character_sent = false;
        if (failed) cs.character_state_sync.mark_dirty();
        return !failed;
    }

    auto state = character_states_.snapshot(client_key);
    if (!state) return false;
    if (config_.native_mode)
        remote_players_.name_changed(clients_, cs.char_id, state->identity.name);   // only a successfully saved rename is published
    remote_players_.hands_changed(clients_, cs.char_id, *state);   // the players watching this one see its weapons change
    remote_players_.appearance_changed(clients_, cs.char_id, *state);   // and the gear on its body (a crate delivered)
    remote_players_.vitals_changed(clients_, cs.char_id, *state, now);   // and its health bar
    if (config_.native_mode)
        failed |= !replicate_experience_debt(cs, addr, client_key, *state);
    if (config_.native_mode)
        failed |= !replicate_player_combat_flags(cs, addr, client_key, state->dead);
    // AOC_CERT_OVERRIDE's XP floor (game_server_gathering.inl), applied
    // to this fresh, already-copied snapshot -- never the stored state.
    apply_leveling_experience_overrides(*state);
    // The experience map under its fixed ids (artisan_xp.inl), the same
    // the world entry sent it under.
    const bool any_sent = cs.character_replication.poll(
        *state, {allocate_player_block(client_key).base, experience_ids(), config_.native_mode},
        now, [&](uint32_t channel, const auto& blocks) {
            const bool sent = send_reliable_blocks(cs, addr, client_key, channel, blocks);
            failed |= !sent;
            return sent;
        });
    if (character_sent) *character_sent = any_sent;
    // MemberStatus is owed once the pawn channel is ready, whether or not
    // a stat design is loaded to declare a sheet (issue #3).
    cs.offer_member_status(*state, now, kGmTagDelay,
                           [&] { return send_member_status(cs, addr, client_key); });
    // The wallet, on OwnerInfo like MemberStatus: the whole map once the
    // pawn is up, then whatever changed (trading.inl). A failed send stays
    // owed; it does not hold up a revive. The one wallet replicator
    // (develop-sync D1): develop's copper -- `!gold`, a plot station's
    // charge -- is this same map, so it goes out here too. (A node's
    // treasury is node_inventories, not a player's wallet.)
    bool auxiliary_delivered = replicate_wallet(cs, addr, client_key, *state);
    // The reputation with each node, the same way (node_reputation.inl); native only, where the character is stored.
    if (config_.native_mode) auxiliary_delivered &= replicate_reputation(cs, addr, client_key, *state);
    // The recipe book the same way (recipe_book.inl): the whole list at login and again after a learn.
    if (config_.native_mode) auxiliary_delivered &= replicate_known_recipes(cs, addr, client_key, *state);
    // The mayor/citizen pair !mayor stored for this character
    // (protocol notes), offered once at login and
    // resent until delivered after `!mayor` (ClientState::
    // offer_node_roles; CharacterPersistence caches it at restore, so
    // this never reaches the database itself). Native only: this same
    // function also drains the replay's post-replay keepalive
    // (send_keepalive_for's own comment), which must gain no wire path
    // replay never had.
    if (config_.native_mode) {
        const auto& roles = stored_.node_roles(state->identity.id);
        const auto wire = aoc::nodes::NodeRolesProjection::for_wire(
            roles.mayor, roles.citizen, state->identity.game_master);
        cs.offer_node_roles(wire.mayor, wire.citizen, [&](int64_t mayor, int64_t citizen) {
            return send_node_roles(cs, addr, client_key, mayor, citizen);
        });
    }
    const bool stats_sent = replicate_stat_array(cs, addr, client_key, *state);
    if (config_.native_mode && cs.character_replication.ready()) {
        tutorials_.tick(client_key, now);
        chat_ignore_.tick(client_key, now);
    }
    const bool all_ok = stats_sent && !failed;
    const aoc::net::CharacterStateSyncGate::Inputs post_sync_in{
        .char_id = state->identity.id,
        .revision = state->revision,
        .stat_array_key = cs.stat_array_key,
        .owner_info_exported = cs.owner_info_exported,
        .replication_ready = cs.character_replication.ready(),
        .member_status_pending = state->identity.game_master && (!cs.member_status_sent || !cs.gm_tag_timed),
    };
    cs.character_state_sync.record_sync(post_sync_in, all_ok && auxiliary_delivered);
    return all_ok;
}

void GameServer::regenerate_character(ClientState& cs, const std::string& client_key) {
    const auto now = std::chrono::steady_clock::now();
    // One step a second on a fixed cadence (`world::regen_step`, retail's StatRegenTime). A cost never restarts it,
    // and a full pool banks nothing, so a spend from full is followed by the next regular step only.
    const double seconds = aoc::world::regen_step(cs.last_regeneration, now);
    if (seconds <= 0.0) return;
    // Read only the character id, stamina-hold flags and whether any decaying resource stat is present under the read
    // lock (no full CharacterSnapshot deep copy every second per player).
    const auto& resources = resource_stats();
    struct RegenRead {
        std::string id;
        bool sprint_held = false;
        bool effect_blocked = false;
        bool has_resource_stat = false;
    };
    if (const auto info = character_states_.read(client_key, [&](const aoc::world::Character& character) {
            const auto standing = [&](const auto& rule) { return character.any_effect_record(rule); };
            // Stamina holds while an effect tagged Effect.DisableStamRegen stands -- General_Sprint carries it --
            // *and its bearer moves* (StaminaRegeneration, design/stat-definitions.json; #1796).
            const bool sprint_held = aoc::net::player_moving(cs, now) && standing([&](uint64_t record) {
                return aoc::abilities::tagged_stamina_regen_hold(effect_records(), record);
            });
            const bool effect_blocked = sprint_held || standing(aoc::abilities::stops_stamina_regen);
            bool has_resource = false;
            if (!resources.empty()) {
                const auto& sheet = character.sheet_stats();
                has_resource = std::any_of(resources.begin(), resources.end(), [&](const auto* def) {
                    return std::any_of(sheet.begin(), sheet.end(),
                                       [&](const auto& item) { return item.stat_id == def->id; });
                });
            }
            return RegenRead{character.identity().id, sprint_held, effect_blocked, has_resource};
        })) {
        // Retail's one combat bit (`player_in_combat`: creature hate, or a
        // PvP blow within InCombatTimer), the reading `drain_held_costs`
        // gives Sprint's held cost too. Health/ManaRegeneration's
        // `OutOfCombatBonus` term needs it, or the sheet is always
        // evaluated as out of combat and every regeneration rate is the
        // 5x out-of-combat one for the whole fight. `set_in_combat`
        // itself declines while dead (`world::Character`), so a corpse
        // dropping off the hate map a beat after the killing blow does
        // not flip this and send a stat delta to a client still showing
        // the corpse.
        const bool fighting = player_in_combat(client_key) || sport_fishing_in_combat(client_key);
        // Stamina stands still while a held Guard or a moving Sprint
        // holds it off, and for a second after (`drain_held_costs`,
        // `abilities::StaminaRegenBlock`). Health and Mana go on
        // regardless. Combine `set_in_combat`, `regenerate`, and `age_effects`
        // under one `WorldState` lock instead of three separate acquisitions.
        cs.stamina_regen.tick(info->sprint_held, now);
        const bool stamina = !info->effect_blocked && cs.stamina_regen.open(now);
        character_states_.set_in_combat(info->id, fighting);
        character_states_.regenerate(info->id, std::min(seconds, 5.0), stamina);
        character_states_.age_effects(info->id, std::min(seconds, 5.0));
        // And the resources run on theirs, which is a rate of their own
        // rather than the pools' (only snapshotted for characters that carry a decaying resource stat).
        if (info->has_resource_stat) {
            if (const auto state = character_states_.snapshot(client_key))
                decay_resources(client_key, *state, std::min(seconds, 5.0));
        }
        // The summoned pet regains health on the same clock, at its own HealthRegeneration as its
        // SummonerPet sheet evaluates it (`pet_effect_use`): the owner's inherited rating, x5 out of combat
        // and x1 in it (world/pet_vessel.h). Its blows are noted first, so the sheet reads its IsInCombat.
        // The rates and the Mana maximum are all this reads of the owner (not a whole snapshot's copy).
        struct Owner { aoc::world::RegenerationRates rates; float max_mana; };
        const auto fresh = cs.active_pet && cs.active_pet->pools.health > 0
            ? character_states_.read(client_key, [](const aoc::world::Character& character) {
                  return Owner{character.regeneration(), character.mana().maximum};
              })
            : std::nullopt;
        if (fresh) {
            aoc::world::note_pet_blows(cs.active_pet->pools, now);
            const auto pet_use = pet_effect_use(cs.active_pet->actor.ObjectId, true);
            const auto* regeneration = stat_design_ ? stat_design_->definition_named("HealthRegeneration") : nullptr;
            const auto rate = pet_use && pet_use->caster_stat && regeneration
                ? pet_use->caster_stat(regeneration->id) : std::nullopt;
            auto& pools = cs.active_pet->pools;
            const bool healed = rate && aoc::world::regenerate_pet_pools(pools, std::min(seconds, 5.0), *rate) > 0;
            // Its Mana too, which its kit spends and Siphon Vessel drains (#1230: it never came back). As its
            // health, at the owner's ManaRegeneration as the sheet now reads it (the in-combat rate in a fight,
            // as the owner's own Mana goes on there) scaled to the pet's MaxMana. DESIGN REVIEW: the data gives
            // a pet no Mana regeneration of its own; this reuses the player's.
            const double mana_rate = fresh->rates.mana;
            const float mana_before = pools.mana;
            if (mana_rate > 0 && fresh->max_mana > 0 && pools.max_mana > 0)
                pools.mana = std::min(pools.max_mana, pools.mana + static_cast<float>(mana_rate * pools.max_mana /
                                                                                       fresh->max_mana *
                                                                                       std::min(seconds, 5.0)));
            if (healed || pools.mana > mana_before) send_pet_pools(cs, client_key);
        }
    }
    // The mount out regains health on the same clock, at its own HealthRegeneration (world/mount_vitals.h).
    regenerate_mount(cs, client_key, seconds);
}

const std::vector<const aoc::stats::StatDefinition*>& GameServer::resource_stats() {
    if (resources_read_) return resource_stats_;
    ensure_stat_design();
    resources_read_ = true;
    if (!stat_design_) return resource_stats_;
    for (const auto& [id, definition] : stat_design_->definitions()) {
        if (!definition.has_own_rate()) continue;
        if (std::find(std::begin(aoc::world::kVitalStatIds), std::end(aoc::world::kVitalStatIds), id)
            != std::end(aoc::world::kVitalStatIds)) continue;
        resource_stats_.push_back(&definition);
    }
    spdlog::info("[Stats] {} resource stats have a rate of their own", resource_stats_.size());
    return resource_stats_;
}

const std::vector<const aoc::stats::StatDefinition*>& GameServer::lifecycle_stats() {
    if (lifecycle_read_) return lifecycle_stats_;
    ensure_stat_design();
    lifecycle_read_ = true;
    if (!stat_design_) return lifecycle_stats_;
    for (const auto& [id, definition] : stat_design_->definitions()) {
        if (!definition.has_lifecycle()) continue;
        if (std::find(std::begin(aoc::world::kVitalStatIds), std::end(aoc::world::kVitalStatIds), id)
            != std::end(aoc::world::kVitalStatIds)) continue;
        lifecycle_stats_.push_back(&definition);
    }
    return lifecycle_stats_;
}

void GameServer::reset_resources(const aoc::world::CharacterSnapshot& state, LifeMoment moment) {
    for (const auto* definition : lifecycle_stats()) {
        if (!has_stat(state, definition->id)) continue;
        const auto behaviour = moment == LifeMoment::Spawn ? definition->on_spawn
                             : moment == LifeMoment::Death ? definition->on_death
                                                           : definition->on_revive;
        const std::string* bound = nullptr;
        if (behaviour == aoc::stats::StatReset::SetMin) bound = &definition->value_min;
        else if (behaviour == aoc::stats::StatReset::SetMax) bound = &definition->value_max;
        if (!bound || bound->empty()) continue;
        const auto target = character_states_.evaluate_expression(
            state.identity.id, *bound, "reset of " + definition->name);
        const auto standing = resource_value(state, definition->name);
        if (std::abs(target - standing) < 1e-4f) continue;
        // No bounds to clamp against: the target *is* one of them.
        character_states_.move_effect_stat(state.identity.id, definition->name, target - standing,
                                           std::nullopt, std::nullopt);
        spdlog::info("[Stats] {}'s {} is set to {:.0f} on {}", state.identity.name, definition->name,
                     target, moment == LifeMoment::Spawn ? "spawn"
                             : moment == LifeMoment::Death ? "death" : "revive");
    }
}

bool GameServer::has_stat(const aoc::world::CharacterSnapshot& state, uint64_t stat) {
    return std::any_of(state.sheet_stats.begin(), state.sheet_stats.end(),
                       [&](const auto& item) { return item.stat_id == stat; });
}

float GameServer::resource_value(const aoc::world::CharacterSnapshot& state, const std::string& stat) {
    const auto it = state.effect_stats.find(stat);
    return it == state.effect_stats.end() ? 0.0f : it->second;
}

void GameServer::decay_resources(const std::string& client_key, const aoc::world::CharacterSnapshot& state,
                     double seconds) {
    const auto& resources = resource_stats();
    if (resources.empty()) return;
    const auto actor = character_actor(client_key);
    const auto now = std::chrono::steady_clock::now();
    const auto use = effects().use_of(state, 1.0f, true);
    for (const auto* definition : resources) {
        if (!has_stat(state, definition->id)) continue;
        const auto standing = resource_value(state, definition->name);
        const auto rate = effects().number_of(definition->regen_rate, actor, now,
                                              "regen of " + definition->name, &use);
        if (!rate || *rate == 0) continue;
        const auto by = static_cast<float>(*rate * seconds);
        // A resource at rest is not moved: a stat already at zero that
        // degenerates would otherwise be written every second, and every
        // write is a delta on the wire.
        if (by < 0 && standing <= 0) continue;
        const auto [low, high] = effects().stat_bounds(definition->name, actor, now, &use);
        const auto reached = character_states_.move_effect_stat(state.identity.id, definition->name,
                                                               by, low, high);
        if (reached != standing)
            spdlog::debug("[Stats] {}'s {} moves {:+.2f} to {:.2f}", state.identity.name,
                          definition->name, by, reached);
    }
}

bool GameServer::replicate_stat_array(ClientState& cs, const sockaddr_in& addr, const std::string& client_key,
                          const aoc::world::CharacterSnapshot& state) {
    namespace emit = aoc::protocol::emit;
    if (!state.sheet_declared || !cs.stat_array_key || !cs.character_replication.ready()) return true;
    // Every item is made of the pools, the sheet, the attributes and the worn stats, and the character's revision moves
    // with each of them (world/character.h): at the revision of the last pass the client already holds them all. Building
    // and comparing them again on every pass was 2 % of the combat thread (perf on the live server, 2026-11-02).
    if (cs.stat_items_revision == state.revision) return true;
    const auto items = emit::CharacterReplicationCodec::stat_items(state);
    const bool full = cs.stat_items_sent.size() != items.size() ||
        std::any_of(items.begin(), items.end(), [&](const auto& item) {
            const auto sent = cs.stat_items_sent.find(item.record);
            return sent == cs.stat_items_sent.end() || sent->second.first != item.replication_id;
        });
    // Regenerating pools change once a second and travel as one delta with
    // every changed pool, as the retail server does (docs/stat-system.md).
    std::vector<aoc::wire::StatArrayItem> changed;
    if (full) changed = items;
    else for (const auto& item : items) if (cs.stat_items_sent.at(item.record).second != item.value) changed.push_back(item);
    if (changed.empty() || cs.stat_array_key >= 0x7fffffff) {
        cs.stat_items_revision = state.revision;
        return true;
    }
    const uint32_t key = cs.stat_array_key + 1;
    const auto block = emit::CharacterReplicationCodec::stats_component(
        changed, {allocate_player_block(client_key).base}, key, full ? -1 : static_cast<int32_t>(cs.stat_array_key));
    if (!send_pawn_blocks(cs, addr, client_key, block)) {
        spdlog::warn("[Stats] Stat array update for {} could not be sent", client_key);
        return false;
    }
    cs.stat_array_key = key;
    if (full) cs.stat_items_sent.clear();
    for (const auto& item : changed) cs.stat_items_sent[item.record] = {item.replication_id, item.value};
    cs.stat_items_revision = state.revision;
    if (full) spdlog::info("[Stats] Complete stat sheet of {} items sent to {} (key {})", changed.size(), client_key, key);
    if (full && !cs.chat_welcome_sent) {
        cs.chat_welcome_sent = true;
        if (config_.native_mode) tutorials_.reset_delivery(client_key); // first stat delivery can follow an earlier tutorial report
        send_alignments(cs, addr, client_key, state);
        if (guild_service_) guild_service_->on_login(client_key);  // guild.inl: exports the component, sends the stored state
        // The client mod's go-ahead (docs/mod-protocol.md "Hello"): it holds every request until this arrives.
        if (aoc::client_mod::enabled()) {
            send_controller_rpc(cs, addr, client_key, aoc::client_mod::kReplyField,
                                aoc::client_mod::reply_parameters(aoc::client_mod::kHello));
        }
        if (mail_) mail_->login(client_key);  // mail.inl: exports the SocialComponent, sends NumUnreadMail
        if (config_.native_mode && !is_relay_mode()) friends_.entered(client_key);  // friends.inl: both lists; friends see it online
        // Before the abilities, because a cooldown states a time on this
        // clock and a cooldown that arrives before it is measured against
        // whatever the client started with.
        send_client_time(cs, addr, client_key);
        send_known_abilities(cs, addr, client_key, state);
        send_stored_skills(cs, addr, client_key, state);
        send_actionbar(cs, addr, client_key, state);
        if (state.identity.game_master) {
            if (send_chat_line(cs, addr, client_key, "GM mode active. !help lists the commands you may use, !help <command> what one takes",
                               aoc::protocol::emit::ChatCategory::Motd))
                spdlog::info("[Chat] Welcome line sent to {}", client_key);
        }
        warn_of_gated_mounts(cs, addr, client_key, state);
        deliver_certification_reset_notice(cs, addr, client_key);
    }
    else spdlog::debug("[Stats] {} stat items updated for {} (key {})", changed.size(), client_key, key);
    return true;
}

void GameServer::ensure_stat_design() {
    if (stat_design_checked_) return;
    stat_design_checked_ = true;
    const std::filesystem::path& directory = config_.design_directory;
    try {
        auto data = std::make_shared<const aoc::stats::StatDesignData>(aoc::stats::StatDesignData::load(
            {(directory / "stat-definitions.json").string(), (directory / "stat-initializers.json").string(),
             (directory / "stat-equations.json").string(), (directory / "stat-curves.json").string(),
             (directory / "stat-formulas.json").string()},
            aoc::util::resolve_config_file("design-corrections.json", directory.parent_path() / "config")));
        spdlog::info("[Stats] Design data loaded: {} stat definitions", data->definitions().size());
        // The server keeps its own handle as well: the kill experience
        // curve lives in the same export (docs/abilities.md).
        stat_design_ = data;
        character_states_.set_stat_design(std::move(data));
        const auto* trees = &skill_tree_catalog();
        character_states_.set_skill_of_rank([trees](uint64_t rank) { return trees->skill_of_rank(rank); });
        character_states_.set_weapon_tree_test([trees](uint64_t tree) {
            return trees->is_weapon_tree(tree);
        });
        // Sport_Power's and Sport_Keep_Lure's base, 10 x and 0.001 x the Fishing level (design/stat-definitions.json).
        const auto* levels = &leveling_catalog();
        character_states_.set_profession_level_of([levels](std::string_view name, const std::map<uint64_t, int64_t>& experience)
                                                      -> std::optional<uint32_t> {
            const auto* type = levels->find_by_name("LevelingTypeDef_" + std::string(name));
            if (!type || !type->profession()) return std::nullopt;
            const auto held = experience.find(type->id);
            return type->level_for(held == experience.end() ? 0 : std::max<int64_t>(0, held->second));
        });
    } catch (const std::exception& ex) {
        spdlog::warn("[Stats] No stat design data ({}); the class rule table stays in use", ex.what());
    }
}

void GameServer::seat_character(const std::string& client_key, const std::string& char_id,
                    const aoc::world::CharacterIdentity* transient) {
    ensure_stat_design();
    if (transient) character_states_.login_transient(client_key, *transient);
    else character_states_.login(client_key, char_id);
    character_effects_.bind(character_actor(client_key), char_id);
    if (!transient) {
        // From here the character's inventory is read from memory, not the database; logout drops it again
        // (forget_connection_locked). The login's own load below fills it (docs/persistence.md "Inventory cache").
        postgres_inventory().attach(char_id);
        stored_.restore(char_id);
        // The wagons this character left standing take what the list it was just read with holds (CaravanService::vehicles_read): a wagon outlives its owner's session, and the store it held across a crate move whose
        // outcome could not be read is the database's again -- a read that failed leaves the list held as not read, and the wagons show and move nothing meanwhile (the reviewer review CR4b, finding A).
        if (stored_.vehicles_restored(char_id)) {
            if (const auto owner = aoc::protocol::emit::CharacterGuidCodec::parse(char_id)) caravans_.vehicles_read(*owner, stored_.vehicles(char_id));
            // ... and the piles of its placed rows that stand no more -- a placement whose outcome could not be read -- stand again (CaravanDeploy::vehicles_read, the review of the caravans, C1).
            if (const auto seated = character_states_.snapshot(client_key)) caravan_deploy_.vehicles_read(char_id, seated->identity.name, stored_.vehicles(char_id));
        }
        // A character that kept the tag from an earlier session in this
        // process would spawn with it already true, and the client
        // would never hear about it; it is raised after login to
        // whatever the player last chose.
        character_states_.hide_gm_tag_for_login(char_id);
        if (config_.restore_equipment_at_login) {
            restore_equipment_appearance(char_id);
            // The constructor filled the pools before any gear was
            // worn; worn MaxHealth/MaxMana/MaxStamina raises a maximum
            // but never `current` with it (`Character::fill_vitals`),
            // so a character wearing such gear needs this to actually
            // enter the world full.
            character_states_.fill_vitals(char_id);
        }
    }
    // The resources take their spawn value last, so the bounds they are
    // set to are evaluated against the sheet the skills and the
    // equipment have just finished filling: a Fighter spawns with no
    // Momentum and a Ranger with full Focus (`EStatResetBehavior`,
    // docs/abilities.md).
    if (const auto fresh = character_states_.snapshot(client_key)) {
        if (auto* cs = clients_.find(client_key)) cs->gm_idle_exempt = fresh->identity.game_master;
        reset_resources(*fresh, LifeMoment::Spawn);
    }
}

aoc::world::CharacterSnapshot GameServer::initial_pawn_state(aoc::world::CharacterSnapshot state) {
    // The GM tag is raised later, never in the spawn state: the client
    // only reacts to a *change* of bShowGMTag, and at spawn time its HUD
    // does not listen yet (docs/gm-mode.md).
    state.show_gm_tag = false;
    state.show_dev_tag = false;
    state.character_title_declared = false;
    state.equipment_stats.clear();
    state.equipment_stats_declared = false;
    state.sheet_stats.clear();
    state.sheet_declared = false;
    // A full set of worn armor and jewelry pushed the ClientRestart past
    // the budget (7737 bits with 14 appearance entries); the appearance
    // and held-item lists arrive with the first reliable character update.
    state.appearance.clear();
    state.appearance_declared = false;
    state.held_items.clear();
    state.held_items_declared = false;
    // The customization is one command of 1607 bits, and the appearance
    // component is sent for it alone. It has to follow the same rule as
    // the lists above, or the client is possessed by nothing at all: the
    // whole bunch is rejected and the player waits on the loading screen.
    state.customization_declared = false;
    return state;
}

aoc::items::DesignCatalogs& GameServer::design_catalogs() {
    if (!design_catalogs_) {
        auto catalogs = aoc::items::DesignCatalogs::load(config_.design_directory);
        auto enchanting = aoc::enchanting::EnchantingCatalog::load_if_present(
            (config_.design_directory / aoc::enchanting::EnchantingCatalog::kFile).string());
        const bool enchanting_present = enchanting.has_value();
        // The owner's rune rule (config/items-tuning.json): applied to the one catalog every stack limit and every
        // new instance's quality reads. Native mode only -- the replay path stays retail.
        if (config_.native_mode && !is_relay_mode()) {
            const std::filesystem::path configured = aoc::config::dev_settings::text("AOC_ITEMS_TUNING");
            const auto paths = aoc::util::resolve_config_files(configured);
            const auto tuning = paths.empty()
                ? aoc::items::ItemsTuning::load(aoc::util::resolve_config_file(configured))
                : aoc::items::ItemsTuning::load_layered(paths);
            tuning.apply(catalogs.definitions);
            tuning.apply_stat_overrides(catalogs.definitions);
            custom_items_ = tuning.custom_items;
            for (const auto& table : tuning.disabled_creature_loot_tables) disabled_creature_loot_tables_.insert(table.table_id);
            linked_creature_loot_tables_ = tuning.linked_creature_loot_tables;
            custom_creature_loot_tables_ = tuning.custom_creature_loot_tables;
            replaced_creature_loot_subtables_ = tuning.replaced_creature_loot_subtables;
            appended_creature_loot_items_ = tuning.appended_creature_loot_items;
            pruned_empty_reward_tables_ = tuning.pruned_empty_reward_tables;
        }
        // Which rarity a gear set's threshold reads (items/set_bonus_catalog.h): the k-th best worn piece's, as the
        // client and retail's server read it, unless AOC_SET_BONUS_TIER=lowest. Before any EquipmentService reads it.
        if (aoc::config::dev_settings::choice("AOC_SET_BONUS_TIER") == "lowest") {
            catalogs.set_bonuses.set_tier_rule(aoc::items::SetBonusCatalog::TierRule::Lowest);
            spdlog::info("[SetBonus] AOC_SET_BONUS_TIER=lowest: every set threshold reads the lowest worn piece's rarity");
        }
        design_catalogs_.emplace(std::move(catalogs));
        enchanting_catalog_.emplace(std::move(enchanting).value_or(aoc::enchanting::EnchantingCatalog{}));
        enchanting_rules_.emplace(*enchanting_catalog_);
        spdlog::info("[Items] Design data loaded from {}: {} item definitions, {} of them quest items",
                     config_.design_directory.string(), design_catalogs_->definitions.all().size(),
                     design_catalogs_->definitions.quest_item_count());
        // Without quest-items.json nothing is a quest item (items/design_catalogs.h): new quest items land in the
        // backpack, and the login's sort is off, so the Quest Items tab keeps what it holds rather than being emptied
        // into the backpack at every login (EquipmentService::prepare_durable_equipment).
        if (!design_catalogs_->definitions.quest_item_count())
            spdlog::error("[Items] NO QUEST ITEMS: {} has no quest-items.json (or it names no item defined here). "
                          "Quest items go to the backpack and the quest storage is not sorted; copy design/"
                          "quest-items.json there and restart", config_.design_directory.string());
        // Without enchanting.json the server runs on an empty catalog (features/enchanting/data/enchanting_catalog.h):
        // nothing is enchantable and a stored level adds no stats. A missing file is named, not fatal, as the quest
        // items' file is above: an older design directory must not take every login down with it.
        if (!enchanting_present)
            spdlog::error("[Enchanting] NO ENCHANTING DATA: {} has no enchanting.json. No item can be enchanted, "
                          "a scroll opens no window and a stored level adds nothing to a worn item's stats; copy "
                          "design/enchanting.json there and restart", config_.design_directory.string());
    }
    return *design_catalogs_;
}

/// The database repository itself: the transactional pairs (with_companion, store_with_money) live on it, not on the in-memory bot wrapper.
aoc::items::PostgresInventoryRepository& GameServer::postgres_inventory() {
    inventory_repository();
    return *inventory_repository_;
}

aoc::items::TransientInventoryRepository& GameServer::inventory_repository() {
    if (!inventory_repository_) {
        inventory_repository_.emplace(config_.require_database());
        inventory_repository_->set_write_blocked([this](const std::string& owner) {
            return carried_crate_drop_.writes_blocked(owner);
        });
    }
    if (!transient_inventories_) {
        transient_inventories_.emplace(*inventory_repository_);
        transient_inventories_->set_write_blocked([this](const std::string& owner) {
            return carried_crate_drop_.writes_blocked(owner);
        });
    }
    return *transient_inventories_;
}

aoc::items::EquipmentService& GameServer::equipment_service() {
    if (!equipment_service_) {
        auto& catalogs = design_catalogs();
        equipment_service_.emplace(catalogs, inventory_repository(),
            [this](uint64_t item_id,uint32_t level,uint64_t stat_id,float base) {
                return enchanting_rules_->stat_bonus(item_id,level,stat_id,base);
            });
        // The durability service counts for it (net/durability_service.h); its first read says whether a broken
        // item still counts, as config/durability.json says, from the first worn stats on.
        durability_ = std::make_unique<aoc::net::DurabilityService>(
            design_catalogs().definitions, *equipment_service_, durability_relay_,
            aoc::util::resolve_config_file("durability.json"));
        (void)durability_->settings();
    }
    return *equipment_service_;
}

std::optional<aoc::net::IStationCraftSink::Player> GameServer::StationCraftRelay::player(const std::string& client_key) {
    const auto state = server.character_states_.snapshot(client_key);
    return state ? std::optional(Player{state->identity.id, state->identity.class_name}) : std::nullopt;
}

std::optional<aoc::net::IDeconstructionSink::Player> GameServer::DeconstructionRelay::player(const std::string& client_key) {
    const auto state = server.character_states_.snapshot(client_key);
    return state ? std::optional(Player{state->identity.id, state->identity.name, state->identity.class_name}) : std::nullopt;
}

int GameServer::DeconstructionRelay::held_certification_tier(const std::string& character_id, uint64_t leveling_type) {
    // The character's own tier, through the one lookup every gate shares (effective_certification, game_server_gathering.inl):
    // the override, else what a trainer promoted it to, else Novice.
    return server.leveling_catalog().tier_of(server.effective_certification(character_id, leveling_type)).value_or(0);
}

void GameServer::DeconstructionRelay::inventory_changed(const std::string& client_key, const aoc::items::InventorySnapshot& before,
                                                         const aoc::items::InventorySnapshot& after,
                                                         const std::vector<uint64_t>& acquired) {
    // The three calls of every stored inventory change (handle_select_reward, consumables.inl): the replicated character state, the
    // storage events (Remove for the kit and the gear, Add for each reward) and the quest items. The 243 follows from the service.
    auto* cs = server.clients_.find(client_key);
    const auto state = server.character_states_.snapshot(client_key);
    if (!cs || !state) return;
    aoc::net::world_state::CharacterEquipmentSync{server.character_states_, &server.equipment_service()}.apply(state->identity.id, after);
    if (!server.send_trade_storage_events(*cs, cs->addr, client_key, *state, before, after))
        cs->equipment_restore_sent = false;
    server.story_items_changed(*cs, client_key, "an item deconstructed", acquired);
}

int64_t GameServer::StationCraftRelay::store_with_copper(const std::string& id, int64_t delta, const std::function<void()>& goods,
                          const TreasuryCredit& credit) {
    return server.postgres_inventory().with_reason({aoc::storage::pg::ItemReason::StationCraft}, [&] { return store(id, delta, goods, {}, credit); });
}

int64_t GameServer::StationCraftRelay::store_job_with_copper(const aoc::storage::pg::ProcessingJobRecord& job, int64_t delta,
                              const std::function<void()>& goods, const TreasuryCredit& credit) {
    return server.postgres_inventory().with_reason({aoc::storage::pg::ItemReason::StationProcess}, [&] {
        return store(job.character_id, delta, goods,
                     [&](aoc::storage::pg::Session& session) {
                         aoc::storage::pg::ProcessingJobStore::write(session, job);
                     },
                     credit);
    });
}

int64_t GameServer::StationCraftRelay::store(const std::string& id, int64_t delta, const std::function<void()>& goods,
              const std::function<void(aoc::storage::pg::Session&)>& also, const TreasuryCredit& credit, uint64_t currency) {
    if (!server.stored_.wallet_restored(id))
        throw std::runtime_error("the stored wallet of " + id + " was not read this session");
    std::vector<aoc::net::CharacterPersistence::MoneyChange> changes;
    if (delta) changes.push_back({currency ? currency : server.copper_currency(), delta, {aoc::storage::pg::MoneyReason::StationFee}});
    const int64_t scaled_credit = aoc::live_rates::scale_settlement_treasury_credit(credit.copper);
    const int64_t credited =
        server.node_plots_ && scaled_credit > 0 ? server.node_plots_->creditable(credit.node, scaled_credit) : 0;
    int64_t treasury = 0;
    server.stored_.store_with_money(
            server.postgres_inventory(), id, changes, goods, [&](aoc::storage::pg::Session& session) {
            if (also) also(session);
            if (credited > 0)
                treasury = aoc::storage::pg::NodePlotStore::credit_copper(
                    session, credit.node, credited, {aoc::storage::pg::MoneyReason::StationTax, aoc::storage::pg::PartyKind::Character, id});
        });
    if (credited > 0) server.node_plots_->adopt_copper(credit.node, treasury);
    return credited;
}

bool GameServer::StationCraftRelay::nothing_committed(const std::exception& failure) {
    return aoc::net::CharacterPersistence::nothing_committed(failure);
}

void GameServer::StationCraftRelay::resync_inventory(const std::string& id) { server.postgres_inventory().resync(id); }

const std::vector<aoc::items::GlintTier>& GameServer::StationCraftRelay::glint_tiers() { return server.creature_loot().glint_tiers(); }

uint64_t GameServer::StationCraftRelay::currency_balance(const std::string& id, uint64_t currency) {
    return server.stored_.wallet_restored(id) ? server.stored_.currency(id, currency) : 0;
}

int64_t GameServer::StationCraftRelay::store_with_currency(const std::string& id, uint64_t currency, int64_t delta, const std::function<void()>& goods,
                                                           const TreasuryCredit& credit) {
    // store()'s transaction with the purse tier's adjust in place of the copper's: the goods, the fee, the treasury's share.
    return server.postgres_inventory().with_reason({aoc::storage::pg::ItemReason::StationCraft},
                                                   [&] { return store(id, delta, goods, {}, credit, currency); });
}

int64_t GameServer::StationCraftRelay::store_with_credit(const std::string& id, const std::function<void()>& goods, const TreasuryCredit& credit) {
    // A Glint fee moves no purse, so no stored wallet is asked for: the pack's one inventory save carries the treasury's credit as its companion.
    const int64_t scaled_credit = aoc::live_rates::scale_settlement_treasury_credit(credit.copper);
    const int64_t credited =
        server.node_plots_ && scaled_credit > 0 ? server.node_plots_->creditable(credit.node, scaled_credit) : 0;
    if (credited <= 0) {
        goods();
        return 0;
    }
    int64_t treasury = 0;
    server.postgres_inventory().with_reason({aoc::storage::pg::ItemReason::StationCraft}, [&] {
        server.postgres_inventory().with_companion(
            [&](aoc::storage::pg::Session& session) {
                treasury = aoc::storage::pg::NodePlotStore::credit_copper(
                    session, credit.node, credited, {aoc::storage::pg::MoneyReason::StationTax, aoc::storage::pg::PartyKind::Character, id});
            },
            goods);
    });
    server.node_plots_->adopt_copper(credit.node, treasury);
    return credited;
}

int64_t GameServer::StationCraftRelay::treasury_copper_of(uint64_t tier, int64_t amount) {
    return amount > 0 ? server.treasury_income().copper_of(tier, static_cast<uint64_t>(amount)) : 0;
}

bool GameServer::StationCraftRelay::send_storage_change(ClientState& cs, const sockaddr_in& addr, const std::string& client_key,
                         const aoc::items::InventorySnapshot& before, const aoc::items::InventorySnapshot& after,
                         const std::string& transaction, bool grant_toast) {
    return server.send_storage_change(cs, addr, client_key, before, after, "", "Crafting", grant_toast, transaction);
}

// The events of a commodity crate pack that retail names the character on (design generator:11, :15, :19, :23 the materials' Removes, :42 the crate's Add):
// built by aoc::world::craft_storage_events, as a harbour's pack and the world's stations build theirs, with the character as the instigator (harbours.inl: `emit::CharacterGuidCodec::parse(id) ? id : ""`) and the
// toast the server writes for every craft; one 236 an event, by the one sender. A change that cannot be described is not sent, and the pack says so.
bool GameServer::StationCraftRelay::send_craft_events(ClientState& cs, const sockaddr_in& addr, const std::string& client_key,
                         const aoc::items::InventorySnapshot& before, const aoc::items::InventorySnapshot& after,
                         const std::vector<std::string>& taken_ids, const std::vector<std::string>& made_ids, const std::string& transaction) {
    namespace emit = aoc::protocol::emit;
    const std::string instigator = emit::CharacterGuidCodec::parse(before.owner_id) ? before.owner_id : "";
    std::vector<emit::ItemStorageEventWire> events;
    try {
        events = aoc::world::craft_storage_events(server.storage_event_replies(cs, client_key), before, after, instigator, taken_ids, made_ids, transaction,
                                                  [&](const emit::PlainItemWireState& item, uint8_t type) { return server.loot_toast(item, type); });
    } catch (const std::exception& ex) {
        spdlog::warn("[Crafting] What {}'s pack moved cannot be described as storage events: {}", before.owner_id, ex.what());
        return false;
    }
    return events.empty() || server.send_storage_events(cs, addr, client_key, events, "Crafting", before.owner_id);
}

bool GameServer::StationCraftRelay::send_stack_takes(ClientState& cs, const sockaddr_in& addr, const std::string& client_key,
                         const aoc::items::InventorySnapshot& before,
                         const std::vector<aoc::protocol::emit::StorageEventReplies::Take>& takes) {
    std::vector<aoc::protocol::emit::ItemStorageEventWire> events;
    try {
        events = server.storage_event_replies(cs, client_key).removals(before, takes, "");
    } catch (const std::exception& ex) {
        spdlog::warn("[Crafting] Takes from {} cannot be described as storage events: {}", before.owner_id, ex.what());
        return false;
    }
    return server.send_storage_events(cs, addr, client_key, events, "Crafting", before.owner_id);
}

bool GameServer::StationCraftRelay::send_currency_callout(ClientState& cs, const sockaddr_in& addr, const std::string& client_key, uint64_t tier,
                           int64_t delta) {
    return server.send_controller_rpc(cs, addr, client_key, aoc::protocol::emit::CraftingStationCodec::kCurrencyCalloutField,
                                      aoc::protocol::emit::CraftingStationCodec::currency_callout(tier, delta)).has_value();
}

void GameServer::StationCraftRelay::refuse_craft(ClientState& cs, const std::string& client_key, const std::string& callout, const std::string& why,
                                                  bool interrupt) {
    const auto state = server.character_states_.snapshot(client_key);
    const std::string who = state ? state->identity.name : client_key;
    server.refuse_craft(cs, client_key, who, callout, why, interrupt, "[Crafting]");
}

void GameServer::StationCraftRelay::offer_wallet(ClientState& cs, const sockaddr_in& addr, const std::string& client_key, uint64_t) {
    if (const auto state = server.character_states_.snapshot(client_key))
        server.replicate_wallet(cs, addr, client_key, *state);
}

// A dead player gets no words, as at the world's stations: refused_while_dead says whether the player is dead and logs it, and `interrupt` has the 174 end the craft bar the client began
// (crafting_stations.inl:716-719 at a 943, :832-835 when the craft is due; a processing station's 943 and claim send none, :733-735 and processing_jobs.inl:525-527).
bool GameServer::StationCraftRelay::dead(ClientState& cs, const std::string& client_key, std::string_view what, bool interrupt) {
    if (!server.refused_while_dead(cs, client_key, what)) return false;
    if (interrupt) server.send_interrupt_craft(cs, client_key);
    return true;
}

bool GameServer::StationCraftRelay::send_station_update(ClientState& cs, const sockaddr_in& addr, const std::string& client_key,
                         const aoc::protocol::emit::FIntrepidNetworkGUID& station,
                         const std::vector<aoc::protocol::emit::CraftItemState>& states) {
    return server.send_controller_rpc(cs, addr, client_key, aoc::protocol::emit::CraftItemStateCodec::kUpdateUiField,
                                      aoc::protocol::emit::CraftItemStateCodec::update_ui(station, states)).has_value();
}

bool GameServer::StationCraftRelay::send_storage_batch(ClientState& cs, const sockaddr_in& addr, const std::string& client_key,
                        const aoc::items::InventorySnapshot& before,
                        const aoc::items::InventorySnapshot& after) {
    return server.send_storage_change(cs, addr, client_key, before, after, "", "Processing", true, "", true);
}

// A Claim to Warehouse's 240: the events the door built (processing_warehouse.inl), through the one sender every storage event goes out by.
bool GameServer::StationCraftRelay::send_event_batch(ClientState& cs, const sockaddr_in& addr, const std::string& client_key,
                                                     const std::vector<aoc::protocol::emit::ItemStorageEventWire>& batch) {
    const auto state = server.character_states_.snapshot(client_key);
    return server.send_storage_events(cs, addr, client_key, batch, "Processing", state ? state->identity.id : client_key, true);
}

void GameServer::StationCraftRelay::grant_experience(const std::string& client_key, uint64_t leveling_type, int64_t amount) {
    const auto state = server.character_states_.snapshot(client_key);
    if (!state) return;
    if (!leveling_type) {
        server.character_states_.grant_experience(state->identity.id, leveling_type, amount);
        if (server.telemetry_.on(aoc::telemetry::Family::Progression)) server.telemetry_.xp(state->identity.id, aoc::telemetry::XpSource::Station, "", 0, amount, amount);
    } else {
        const auto grant = server.character_states_.add_leveling_experience_capped(state->identity.id, leveling_type, amount,
                                                                                   server.profession_experience_cap(state->identity.id, leveling_type));
        if (grant && server.telemetry_.on(aoc::telemetry::Family::Progression)) server.telemetry_.xp(state->identity.id, aoc::telemetry::XpSource::Station, "", leveling_type, amount, grant->granted());
    }
}

aoc::storage::pg::ProcessingJobStore& GameServer::plot_processing_job_store() {
    if (!plot_processing_job_store_) plot_processing_job_store_.emplace(config_.require_database());
    return *plot_processing_job_store_;
}

aoc::net::ProcessingJobs& GameServer::processing_jobs() {
    station_craft();
    return *processing_jobs_;
}

aoc::net::StationCraft& GameServer::station_craft() {
    if (!station_craft_) {
        station_craft_.emplace(catalogs_.crafting_recipes(config_.design_directory), design_catalogs().definitions,
                               equipment_service(), station_craft_relay_, kBackpackStorage.capacity);
        processing_jobs_.emplace(catalogs_.crafting_recipes(config_.design_directory), design_catalogs().definitions,
                                 equipment_service(), station_craft_relay_, kBackpackStorage.capacity);
        station_craft_->attach(*processing_jobs_);
        station_craft_->attach(commodity_crates());
        station_craft_->set_reach_cm(plot_reach_cm());
        processing_jobs_->set_reach_cm(plot_reach_cm());
        // A town's or a plot's job reads the crafter's Processing Speed as the starting places' do (AOC_PROCESSING_SPEED,
        // artisan_xp.inl processing_speed_on; docs/crafting.md "Processing Speed").
        processing_jobs_->set_processing_speed(processing_speed_on());
        // And it rolls the crafter's Processing Quantity and Rarity as theirs do, at every bench tier (AOC_BENCH_PROCESSING_RATINGS,
        // artisan_xp.inl bench_processing_ratings_on; docs/crafting.md "Processing ratings at every station").
        processing_jobs_->set_processing_ratings(bench_processing_ratings_on());
    }
    return *station_craft_;
}

aoc::net::DeconstructionService& GameServer::deconstruction() {
    if (!deconstruction_)
        deconstruction_.emplace(catalogs_.deconstruction(config_.design_directory), design_catalogs().definitions,
                                equipment_service(), deconstruction_relay_, loot_dice_, kBackpackStorage.capacity);
    return *deconstruction_;
}

aoc::net::world_state::InventoryEditInbox& GameServer::inventory_edits() {
    if (!inventory_edits_)
        inventory_edits_.emplace(equipment_service(), character_states_,
                                 aoc::net::world_state::CharacterEquipmentSync{character_states_, &equipment_service()},
                                 config_.data_directory / "inventory_edit.json",
                                 &GameServer::random_item_instance_id, &GameServer::fdatetime_now_ticks,
                                 [this](aoc::storage::pg::ItemTag tag, const std::function<void()>& edit) {
                                     postgres_inventory().with_reason(std::move(tag), edit);
                                 });
    return *inventory_edits_;
}

uint64_t GameServer::fdatetime_now_ticks() {
    return 621355968000000000ULL+static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count()/100);
}

void GameServer::restore_equipment_appearance(const std::string& character_id) {
    try {
        const auto inventory = inventory_repository().load(character_id);
        if (!inventory) {
            // First login: the equipment is granted a moment later by
            // restore_equipment, which re-derives the appearance itself.
            spdlog::info("[Appearance] No persisted inventory for {} yet; the starting grant will declare it", character_id);
            return;
        }
        if (!aoc::net::world_state::CharacterEquipmentSync{character_states_, &equipment_service()}.apply(character_id, *inventory)) return;
        const auto state = character_states_.find(character_id);
        if (!state) return;
        spdlog::info("[Appearance] {} equipment appearance entries and {} held items from persisted inventory of {}",
                     state->appearance.size(), state->held_items.size(), character_id);
    } catch (const std::exception& ex) {
        spdlog::warn("[Appearance] Cannot derive appearance for {}: {}", character_id, ex.what());
    }
}

bool GameServer::once_per_second(std::chrono::steady_clock::time_point& last) {
    const auto now = std::chrono::steady_clock::now();
    if (now - last < std::chrono::seconds(1)) return false;
    last = now;
    return true;
}

void GameServer::poll_inventory_edits() {
    if (!config_.restore_equipment_at_login) return;
    if (!once_per_second(last_inventory_edit_poll_)) return;   // one file for the whole server (finding 16)
    std::optional<std::string> changed;
    try { changed = inventory_edits().poll(); }
    catch (const std::exception& ex) { spdlog::warn("[Inventory] Local edit I/O failed: {}", ex.what()); return; }
    if (!changed) return;
    for (auto& [key, client] : clients_)
        if (client.char_id == *changed) client.equipment_restore_sent = false;
    spdlog::info("[Inventory] {} changed; container resend queued", *changed);
}

std::array<uint32_t, 4> GameServer::zone_guid_words(uint64_t instance, uint64_t salt) {
    std::array<uint32_t, 4> out{};
    uint64_t hash = instance ^ (salt * 0x9E3779B97F4A7C15ULL);
    for (size_t leaf = 0; leaf < 4; ++leaf) {
        hash ^= hash >> 33; hash *= 0xFF51AFD7ED558CCDULL; hash ^= hash >> 33;
        out[leaf] = static_cast<uint32_t>(hash) | (leaf == 0 ? 1u : 0u);
    }
    return out;
}

aoc::protocol::emit::ObjectReference GameServer::pawn_reference(const std::string& client_key) {
    const auto block = allocate_player_block(client_key);
    return {block.pawn, 60u, aoc::protocol::randomizer_for(block.pawn)};
}

aoc::protocol::emit::ObjectReference GameServer::controller_reference(const std::string& client_key) {
    const auto block = allocate_player_block(client_key);
    return {block.player_controller, 60u, aoc::protocol::randomizer_for(block.player_controller)};
}

std::optional<uint64_t> GameServer::mint_resource_bag_storage_guid(ClientState& cs, const std::string& client_key) {
    if (cs.resource_bag_creations >= kResourceBagStorageSlots) return std::nullopt;
    return allocate_player_block(client_key).base + kResourceBagStorageOffset + 2 * cs.resource_bag_creations++;
}

std::optional<aoc::items::EquipSlot> GameServer::resource_bag_of_storage(const ClientState& cs, uint64_t storage) const {
    for (const auto bag : aoc::items::kResourceBagSlots)
        if (resource_bag_storage_guid(cs, bag) == storage) return bag;
    return std::nullopt;
}

bool GameServer::send_equipment_storage(ClientState& cs, const sockaddr_in& addr, const std::string& client_key,
                            const aoc::protocol::emit::PlainStorageWireState& storage, const char* tag) {
    return send_storage(cs, addr, client_key, kEquipmentStorage, storage, tag);
}

bool GameServer::send_storage(ClientState& cs, const sockaddr_in& addr, const std::string& client_key,
                  const StorageComponent& component,
                  const aoc::protocol::emit::PlainStorageWireState& storage, const char* tag) {
    namespace emit = aoc::protocol::emit;
    const auto seq = cs.last_outgoing_reliable_chseq.find(3);
    if (seq == cs.last_outgoing_reliable_chseq.end()) return false;
    const auto block = allocate_player_block(client_key);
    const uint64_t storage_id = block.pawn + component.index + 1;
    auto entry=emit::ExportEntry::asset(storage_id,component.export_name);
    entry.outer=std::make_unique<emit::ExportEntry>();
    entry.outer->guid=player_guid(block.pawn);
    std::vector<emit::ExportEntry> entries;entries.push_back(std::move(entry));
    emit::BunchWriter exports;
    emit::PackageMapExporter::write_export_section(exports,entries);
    if (!send_export_bunch(cs,addr,client_key,3,exports)) return false;
    // The name is the log's: the quest storage's ContainerName is empty, as retail's is.
    return send_storage_payload(cs,addr,client_key,storage_id,
                                *component.container_name ? component.container_name : component.export_name,storage,tag);
}

bool GameServer::send_export_bunch(ClientState& cs, const sockaddr_in& addr, const std::string& client_key,
                       uint32_t channel, const aoc::protocol::emit::BunchWriter& exports) {
    namespace emit = aoc::protocol::emit;
    const auto seq = cs.last_outgoing_reliable_chseq.find(channel);
    if (seq == cs.last_outgoing_reliable_chseq.end()) return false;
    emit::BunchWriter bunch;
    bunch.write_bit(0);bunch.write_bit(0);bunch.write_bit(1); // control, paused, reliable
    bunch.write_sip(channel);bunch.write_bit(1); // package map exports
    bunch.write_bit(0);bunch.write_bit(0); // must-be-mapped GUIDs, partial
    bunch.write_bits((seq->second+1)&1023,10);
    bunch.write_bit(1);bunch.write_sip(102); // NAME_Actor
    bunch.write_serialize_int(static_cast<uint32_t>(exports.bit_pos()), ue5::kBunchDataBitsMax);
    bunch.write_bit_range(exports.data(),0,exports.bit_pos());
    return send_kept(cs,addr,client_key,channel,std::span<const emit::BunchWriter>(&bunch,1));
}

bool GameServer::send_storage_payload(ClientState& cs, const sockaddr_in& addr, const std::string& client_key,
                          uint64_t storage_id, const char* container_name,
                          const aoc::protocol::emit::PlainStorageWireState& storage, const char* tag) {
    namespace emit = aoc::protocol::emit;
    const auto parameters=emit::ItemStorageCodec::parameters(
        {storage_id,0,0},storage,emit::ItemStorageCodec::VectorFormat::Float64);
    const auto fragments=send_controller_rpc(cs,addr,client_key,kClientReceiveStoragePayload,parameters);
    if (!fragments) return false;
    spdlog::info("[{}] {} snapshot sent: {} items, {} bits, {} fragments; receiver acceptance pending",
                 tag,container_name,storage.occupied_slots.size(),parameters.bit_pos(),*fragments);
    return true;
}

bool GameServer::send_reliable_blocks(ClientState& cs, const sockaddr_in& addr, const std::string& client_key,
                          uint32_t channel, const aoc::protocol::emit::BunchWriter& blocks) {
    namespace emit = aoc::protocol::emit;
    const auto seq = cs.last_outgoing_reliable_chseq.find(channel);
    if (seq == cs.last_outgoing_reliable_chseq.end()) return false;
    const auto first=static_cast<uint16_t>((seq->second+1)&1023);
    const auto fragments=emit::ReliableActorFragments::encode(blocks,channel,first);
    if (!send_kept(cs,addr,client_key,channel,fragments)) return false;
    // The tracker is not advanced here: `scan_outgoing_packet_chseq` reads
    // it back out of the packets that were just sent. That scanner has
    // already been caught recording only the first of several fragments
    // once (see send_partial_open_chain), and a sequence reused is a bunch
    // the client drops as a duplicate -- silently. So what was sent and
    // what the tracker made of it are both reported.
    spdlog::trace("[Net] reliable ch={} chSeq={}..{} in {} fragment(s); tracker now {}",
                  channel, first, (first+fragments.size()-1)&1023, fragments.size(),
                  cs.last_outgoing_reliable_chseq[channel]);
    return true;
}

bool GameServer::send_reliable_blocks_with_exports(ClientState& cs, const sockaddr_in& addr, const std::string& client_key,
                                       uint32_t channel, const aoc::protocol::emit::BunchWriter& payload,
                                       size_t exports_end) {
    namespace emit = aoc::protocol::emit;
    const auto seq = cs.last_outgoing_reliable_chseq.find(channel);
    if (seq == cs.last_outgoing_reliable_chseq.end()) return false;
    const auto first=static_cast<uint16_t>((seq->second+1)&1023);
    const auto fragments=emit::ReliableActorFragments::encode(payload,channel,first,exports_end);
    return send_kept(cs,addr,client_key,channel,fragments);
}

void GameServer::release_channel(ClientState& cs, uint64_t actor) {
    cs.population_channels.release(actor);
    // Shared by the population and the world objects (above); only a
    // creature ever has an entry here, and a re-acquire of this actor's
    // channel is this connection seeing it again as if for the first
    // time (`ClientState::crowd_control_sent`).
    cs.crowd_control_sent.erase(actor);
}

size_t GameServer::reclaim_channels(ClientState& cs) {
    const auto reclaimed = cs.population_channels.reclaim(cs.reliable_resend);
    if (reclaimed) cs.population_channel_exhausted = false;
    return reclaimed;
}

uint32_t GameServer::channel_for(const ClientState& cs, uint64_t actor, uint32_t bound) const {
    const auto channel = cs.population_channels.channel_of(actor);
    return channel ? channel : bound;
}

uint32_t GameServer::next_open_sequence(ClientState& cs, uint32_t channel, bool& reopen) {
    const auto last = reliable_sequence_sent(cs, channel);
    reopen = last.has_value();
    return aoc::net::NpcEmitter::first_open_sequence(last);   // the mounts' rule too
}

std::optional<uint16_t> GameServer::reliable_sequence_sent(const ClientState& cs, uint32_t channel) {
    const auto it = cs.last_outgoing_reliable_chseq.find(channel);
    if (it == cs.last_outgoing_reliable_chseq.end()) return std::nullopt;
    return it->second;
}

bool GameServer::deliver_open(ClientState& cs, const std::string& client_key, uint32_t channel,
                  aoc::net::PopulationDelivery& view) {
    return view.deliver([&](const aoc::protocol::emit::BunchWriter& bunch) {
        const auto sequence = send_bunch_packet_locked(cs, client_key, cs.addr, bunch.data(), bunch.bit_pos());
        if (!sequence) return false;
        remember_reliable(cs, client_key, *sequence, channel, bunch.data(), bunch.bit_pos());
        return true;
    });
}

void GameServer::report_branch_offset(ClientState& cs, const std::string& client_key) {
    if (!cs.last_trigger_ability || cs.last_trigger_at.time_since_epoch().count() == 0) return;
    const auto* definition = ability_catalog().find(cs.last_trigger_ability);
    const auto* timing = definition ? timing_catalog().find(definition->name) : nullptr;
    if (!timing || timing->branch_times.empty()) return;
    const auto elapsed = std::chrono::duration<double>(
        std::chrono::steady_clock::now() - cs.last_trigger_at).count();
    // The first branching point of a montage is where its cast bar
    // fills: across every ability that has one, the marker and
    // `AoCProgressEnd` agree to a few milliseconds -- Arcane Volley
    // 1.0000 against 0.9979, Frostbolt 1.3337 against 1.3251, Meteor
    // 2.8667 against 2.8636. `bBranchOnFullProgress` on the progress
    // notify says so in as many words. So the gap between this call and
    // that time is the offset between the server's clock and the
    // client's, and it needs no guessing at which marker was meant.
    const auto cast_end = timing->cast_end > 0 ? timing->cast_end : timing->branch_times.front();
    const auto rate = montage_speed(client_key, definition);
    const auto expected = timing->at_wall(cast_end, rate, 0.0);
    spdlog::info("[Combat] {} finished casting {:.3f}s after its trigger; its montage fills "
                 "at {:.4f}, which at a rate of {:.4f} is {:.3f}s ({:+.0f} ms)",
                 definition->name, elapsed, cast_end, rate, expected,
                 (elapsed - expected) * 1000.0);
    spdlog::info("[Timing] {} cast finished, {:.3f}s measured vs {:.3f}s expected ({:+.0f} ms)",
                 definition->name, elapsed, expected, (elapsed - expected) * 1000.0);
    // A check, not a correction: the difference is the trip from the
    // client's frame to this thread, +2..+15 ms on every cast measured
    // once the rate was right (docs/montage-play-rate-formula.md). While
    // the rate was wrong this read as the branch being 0.4 s late, and
    // moving the hits onto it made them later still.
}

void GameServer::handle_play_emote(const std::string& client_key, const uint8_t* data, size_t pos,
                                   uint64_t payload_bits) {
    std::optional<std::string> word;
    try {
        aoc::protocol::emit::RpcParameterReader in(data, pos + static_cast<size_t>(payload_bits), pos);
        word = in.fstring();
    } catch (const std::exception& ex) {
        spdlog::warn("[Emote] {} sent an unreadable ServerPlayEmote ({} bits): {}", client_key, payload_bits, ex.what());
        return;
    }
    if (!word) return;
    const auto safe_word = aoc::anticheat::escape_log_text(*word, 64);
    const auto ability = catalogs_.emote_commands(config_.design_directory).ability_of(*word);
    if (!ability) {
        spdlog::info("[Emote] {} /{}: no such emote", client_key, safe_word);
        return;
    }
    if (auto* cs = clients_.find(client_key); cs && cs->resting_ability == *ability) {
        end_rest(*cs, cs->addr, client_key, "stood up");
        return;
    }
    // A use like any other (the loadout holds the granted emotes, AbilityLoadout::shared_abilities): its refusals
    // are the ability pipeline's, its start reaches the viewers through RemotePlayers::cast_started.
    const auto pressed = cast_.press_now(client_key, *ability);
    spdlog::info("[Emote] {} /{}: {} {}", client_key, safe_word, ability_catalog().label(*ability),
                 pressed.accepted ? "plays" : "refused");
}

void GameServer::handle_summon_mount(ClientState& cs, const std::string& client_key, const uint8_t* data, size_t data_len,
                         size_t pos, uint64_t payload_bits) {
    if (refused_while_dead(cs, client_key, "summon a mount")) return;
    const size_t end = pos + static_cast<size_t>(payload_bits);
    try {
        aoc::protocol::emit::RpcParameterReader in(data, end, pos);
        uint64_t mount_class = 0, class_server = 0, class_randomizer = 0;
        if (in.present()) {
            mount_class = in.leaf(64);
            class_server = in.leaf(32);
            class_randomizer = in.leaf(32);
        }
        const bool immediately = in.boolean();
        std::array<uint32_t, 4> item{};
        if (in.present())
            for (auto& part : item) part = static_cast<uint32_t>(in.leaf(32));
        spdlog::info("[Mount] {} summons mount class {:#x} (server {}, rnd {:#x}), immediately {}, "
                     "item {:08x}{:08x}{:08x}{:08x}, {} of {} bits read",
                     client_key, mount_class, class_server, class_randomizer, immediately,
                     item[0], item[1], item[2], item[3], in.position() - pos, payload_bits);
    } catch (const std::exception& ex) {
        spdlog::warn("[Mount] Summon request from {} not decoded ({} bits): {}", client_key, payload_bits, ex.what());
    }
    (void)data_len;
}

void GameServer::handle_ability_trigger(ClientState& cs, const sockaddr_in& addr, const std::string& client_key,
                            const uint8_t* data, size_t data_len,
                            size_t payload_start, uint64_t payload_bits, uint32_t field) {
    const auto state = character_states_.snapshot(client_key);
    if (!state) return;
    cs.current_use.begin(0);
    // The decode accepts a record from either weapon set's RecordsToLoad,
    // not only KnownAbilities: a trigger for the set that was just drawn
    // out of, still in flight when the swap lands, must not be dropped
    // just because KnownAbilities now names only the other set.
    const auto weapons = equipped_weapons_of(state->identity.id);
    const auto known = loadout_for(*state, weapons).records;
    auto trigger = aoc::protocol::emit::AbilityTriggerCodec::decode(
        data, data_len, payload_start, static_cast<size_t>(payload_bits),
        [&](uint64_t id) { return std::find(known.begin(), known.end(), id) != known.end()
                                  || sport_fishing_owns(id); });
    if (!trigger) {
        // Which call it was, and enough of it to recognise: a block that
        // names no ability is otherwise indistinguishable from every
        // other one, and the interesting ones -- what a held ability
        // sends when it is let go -- are exactly those.
        std::string head;
        for (size_t bit = payload_start; bit < payload_start + std::min<uint64_t>(payload_bits, 64); bit += 8)
            head += fmt::format("{:02x} ", static_cast<unsigned>(ue5::read_bits_at(
                data, data_len, bit,
                std::min<size_t>(8, payload_start + payload_bits - bit))));
        spdlog::debug("[Combat] {} sent field {} on the ability component, {} bits, no known "
                      "ability: {}", state->identity.name, field, payload_bits, head);
        // `trigger` is empty here: there is no ability id to label.
        if (cs.refusals.say(0, aoc::abilities::Refusal::NotInLoadout))
            note_refusal(client_key, state->identity.name, "", aoc::abilities::Refusal::NotInLoadout,
                         "the trigger names no ability this character knows");
        return;
    }
    if (aoc::net::WireJournal::instance().enabled() && payload_start % 8 == 0)
        aoc::net::WireJournal::instance().record(
            "trigger", data + payload_start / 8, static_cast<size_t>(payload_bits));
    // What the use reads of the wire past the decode -- an item's cast
    // names its item (`item_cast_for`) -- kept for this use alone, since
    // `use_ability` and a parked retry run without the datagram
    // (ClientState::trigger_payload).
    {
        ClientState::TriggerPayload payload;
        payload.instance = trigger->client_instance_id;
        const size_t first_byte = payload_start / 8;
        const size_t last_byte = std::min(data_len, (payload_start + static_cast<size_t>(payload_bits) + 7) / 8);
        if (first_byte < last_byte) payload.bytes.assign(data + first_byte, data + last_byte);
        payload.start = payload_start % 8;
        const size_t held_bits = payload.bytes.size() * 8;
        payload.bits = held_bits > payload.start ? std::min<uint64_t>(payload_bits, held_bits - payload.start) : 0;
        cs.trigger_payload = std::move(payload);
    }
    // Sport fishing's cast, counters and release answer themselves (sport_fishing.inl): retail runs
    // them outside the ability pipeline's requirement, which the evaluator cannot read.
    if (sport_fishing_owns(trigger->ability_id)) {
        sport_fishing_trigger(cs, addr, client_key, *state, *trigger);
        return;
    }
    // Summon_Mount is loaded, not known, and still triggered: a mount
    // item's cast (`with_mount_records`, which is why the decode above
    // accepts it). Summoned here, ahead of the use's gates, where the
    // playtest branch summons (verified in game) -- the trigger's own
    // payload names the mount item, and only this path has it -- but not
    // by a dead, stunned or knocked-down character, who uses nothing
    // (develop 4e9c4bba, `lock_refusing_use`); the press itself is
    // refused, and said so, by `use_ability`'s gates (merge of develop,
    // 2026-09-27 and develop-sync).
    if (trigger->ability_id == kSummonMountAbility && !state->dead
        && !aoc::world::lock_refusing_use(*state, false, std::chrono::steady_clock::now())) {
        cs.mount_summon_locked = false;
        summon_from_trigger(cs, client_key, *state, data, data_len, payload_start, payload_bits);
        // A dead mount inside its self-revive lock (GameServer::mount_summon_refused, docs/mounts.md "Health"): the
        // player has been told, and the client's own predicted Summon_Mount is ended rather than confirmed, as any
        // refused trigger is -- no summon animation for a mount that does not come.
        if (std::exchange(cs.mount_summon_locked, false)) {
            end_refused_trigger(cs, addr, client_key, trigger->client_instance_id);
            return;
        }
        // The Destinies' first mount summon; UNVERIFIED that it should wait for the summon to succeed.
        destinies_.on_event(client_key, aoc::destinies::event::notify("PlayerFirstMountSummon"));
    }
    // Deploy_Vehicle / Desummon_Vehicle: the Rowboat's casts (boats.inl),
    // before the use's own gates, which then confirm the cast as for any.
    if (is_boat_cast(trigger->ability_id) && !state->dead)
        boat_cast_from_trigger(cs, client_key, *state, *trigger, data, data_len, payload_start, payload_bits);
    use_ability(cs, addr, client_key, state, std::move(trigger));
}

void GameServer::use_ability(ClientState& cs, const sockaddr_in& addr, const std::string& client_key,
                 const std::optional<aoc::world::CharacterSnapshot>& state,
                 std::optional<aoc::protocol::emit::AbilityTrigger> trigger) {
    if (!state || !trigger) return;
    const auto* definition = ability_catalog().find(trigger->ability_id);
    // The same press again (a resent bunch): the use on record is that press. Dropped before it can pay, spend a
    // charge or land twice, and before a refusal could end the instance that is running (#664).
    if (aoc::net::resent_activation(cs, trigger->ability_id, trigger->client_instance_id,
                                    definition && definition->held,
                                    aoc::net::CastCommand::made_by_server(trigger->client_instance_id))) {
        spdlog::info("[Combat] {} sent {} (instance {}) again: the use is already running; ignored",
                     state->identity.name, definition ? definition->name : std::to_string(trigger->ability_id),
                     trigger->client_instance_id);
        return;
    }
    cs.current_use.begin(trigger->client_instance_id, trigger->ability_id);
    spdlog::debug("[Combat] {} sent {} ({:#x}), record at payload bit {}", state->identity.name,
                  definition ? definition->name : std::string("an unnamed record"),
                  trigger->ability_id, trigger->guid_offset);
    // The combo judge is the detection module's (module.h `combo_refuses`, docs/anticheat.md entry 17): the client counts its own combo, so the press its step
    // stands at must follow from the press before it. Handed over ahead of EVERY refusal of this function, the swing that gives way to a parked
    // skill below included: the client appends the instance to its AbilityHistory in TriggerAbility, before any answer (protocol-ref-b05),
    // and ClientEndAbility -> EndAbility_Local (protocol-ref, protocol-ref) neither removes the entry nor writes its ComboStep, so a press
    // the server refuses is counted all the same and the next one is refused + 1. Until 2026-11-18 the gate stood below the parked-skill
    // return and never saw those swings: a live week had 89 of 250 accounts "press skipped or repeated" (1 -> 3, 2 -> 2, 4 -> 2). Only a
    // resent bunch (the same instance, above) is not a press. A swing is refused only when the module says so (`combo.enforce`, off as shipped);
    // a `!cast` (made by the server) is not judged.
    if (definition && definition->name.rfind("WeaponCombo_", 0) == 0 && !aoc::net::CastCommand::made_by_server(trigger->client_instance_id)) {
        if (const auto* timing = timing_catalog().timing_of(ability_catalog(), trigger->ability_id)) {
            const int bare_len = static_cast<int>(aoc::abilities::combo_chain_steps(*timing, false, false).size());
            const int press = bare_len ? aoc::abilities::combo_press_of(*timing, trigger->animation_index) : 0;
            if (press > 0) {
                ensure_stat_design();
                if (aoc::anticheat::combo_refuses(
                        cs.anticheat.watch,
                        {.ability = trigger->ability_id, .ability_name = definition->name, .character = state->identity.name,
                         .step = trigger->animation_index, .press = press, .bare_len = bare_len,
                         .extended = extended_finisher_standing(skill_tree_catalog(), stat_design_.get(), *state, cs.weapon_skill_line),
                         .now_s = steady_seconds(std::chrono::steady_clock::now()),
                         .lock_s = animation_seconds(client_key, definition, trigger->animation_index)},
                        client_key)) {
                    end_refused_trigger(cs, addr, client_key, trigger->client_instance_id);
                    return;
                }
            }
        }
    }
    // Summon_Mount's own summon happened in `handle_ability_trigger`,
    // which has the payload that names the mount item (develop-sync).
    // A trigger parked from an earlier press -- refused only because
    // another use was still queued ahead of it (`admit`'s own "one is
    // already queued", retail's `CastInProgress`) -- is superseded the
    // instant a new one arrives, whatever this one's own fate turns out
    // to be: retail's own `ServerTriggerAbility_Implementation` ends a
    // trigger still queued from before at the very top, ahead of
    // anything else (protocol-ref-protocol-ref,
    // protocol notes).
    // But an auto-attack swing never takes a parked skill's place (`aoc::abilities::yields_to_parked`): the swing is
    // ended and the skill runs once the swing in front of it is over.
    // Nor does a held press's own key repeat (`aoc::abilities::repeats_parked`): it is dropped, the press stays parked.
    if (definition && aoc::abilities::repeats_parked(cs.parked_trigger.ability(), cs.parked_trigger.instance(),
                                                     definition->held, trigger->ability_id,
                                                     trigger->client_instance_id))
        return;
    if (const auto parked = cs.parked_trigger.ability(); parked && definition) {
        const auto* waiting = ability_catalog().find(*parked);
        if (waiting && aoc::abilities::yields_to_parked(aoc::abilities::is_basic_attack(definition->name),
                                                        aoc::abilities::is_basic_attack(waiting->name))) {
            spdlog::debug("[Combat] {}'s {} gives way to {}, parked", state->identity.name, definition->name,
                          waiting->name);
            end_refused_trigger(cs, addr, client_key, trigger->client_instance_id);
            return;
        }
    }
    const bool instant_flash_cure_press = definition && definition->name == "Cleric_FlashCure";
    const bool simultaneous_sprint_press = definition && definition->name == "General_Sprint";
    const bool instant_blood_fusion_press = definition && definition->name == "Fighter_BloodFusion";
    const bool instant_no_montage_press = definition
        && catalogs_.montage_choices(config_.design_directory).has_instant(definition->name, definition->id)
        && !timing_catalog().find(definition->name);
    const bool modifies_cast_press = definition && modifies_running_cast(*definition);
    const bool concurrent_emote_press = definition && definition->montage_group == "EmoteGroup"
        && definition->class_name != aoc::abilities::AbilityLoadout::kEmoteClass && !definition->held;
    const bool off_slot_press = instant_flash_cure_press || simultaneous_sprint_press
        || instant_blood_fusion_press || instant_no_montage_press || modifies_cast_press
        || concurrent_emote_press;
    if (!off_slot_press) {
        if (const auto stale = cs.parked_trigger.instance()) {
            cs.parked_trigger.clear();
            end_refused_trigger(cs, addr, client_key, *stale);
        }
    }
    // A corpse casts nothing, heals nothing and pulls no creature onto
    // itself. Retail's dead client sends no ability traffic at all -- only
    // its moves, in the guard and PvP captures alike -- so this is mostly
    // for a client that has not been told yet, and it spends nothing.
    // Asked after the decode, not before, so the refusal can still end
    // the client's own predicted instance the way every other refusal
    // here does -- retail's `CanUseAbility` answers a dead caster the
    // same way it answers any other failure, on the trigger it already
    // queued.
    if (refused_while_dead(cs, client_key, "use an ability")) {
        end_trigger_of_dead_caster(cs, addr, client_key, state->identity.name, trigger->client_instance_id);
        return;
    }
    // A record this server has no definition for has no rules either: may_use and pay_for_use below run only when `definition` is set, so
    // the use would be free and ungated. The only unnamed records a client may trigger are the mount's and the boat's casts (their own
    // handlers ran in handle_ability_trigger); the sport-fishing cast never gets here. A GM's `!cast` is the server's own word.
    if (!definition && anticheat_tuning_.abilities.enabled && !aoc::net::CastCommand::made_by_server(trigger->client_instance_id) &&
        trigger->ability_id != kSummonMountAbility && !is_boat_cast(trigger->ability_id)) {
        aoc::anticheat::report(aoc::anticheat::Kind::ability, client_key,
                               fmt::format("{} uses the unnamed record {:#x}; refused", state->identity.name, trigger->ability_id));
        end_refused_trigger(cs, addr, client_key, trigger->client_instance_id);
        return;
    }

    // Blocking is a held ability, and the client repeats its trigger for
    // as long as the key is down. The hold exists to recognise those
    // repeats; it does not refuse anything else. An attack asked for
    // during a block goes through and the block gives way -- confirming
    // the attack takes the block out of the active ability array by
    // itself, since only one entry is ever live.
    //
    // Refusing it instead was tried and could not be made to work. The
    // refusal reached the client correctly in the end -- right field,
    // right parameters, no complaint in its log -- and the client went on
    // offering the attack every 34 ms regardless, because its own
    // `CanUseAbility` allows one out of a block. Two authorities
    // disagreeing every frame is what the flicker was.
    const auto now = std::chrono::steady_clock::now();
    // A hold whose repeats have stopped is over: the key came up. Nothing
    // else says so -- the client sends no end-of-use for a held ability --
    // so its entry has to come out here or the block would stay in the
    // array for good.
    if (aoc::net::capped_hold_over(cs, now)) end_capped_hold(cs, addr, client_key);
    else if (cs.holding.ability_id && now >= cs.holding.until) end_lapsed_hold(cs, addr, client_key);
    // A stunned or knocked-down character uses nothing, whether or not
    // the catalog knows the ability (world/crowd_control.h,
    // `lock_refusing_use`). Asked before a hold is recorded: a block
    // pressed under a lock and still held when the lock runs out has to
    // reach this again as a fresh use, and a hold noted for the refused
    // press would have made every repeat after it a continuation that
    // never gets here. A repeat of a block already running is not a use
    // and passes. Every frame of a held key is a trigger, so the refusal
    // is said once per lock, not thirty times a second.
    const auto* sprint_drain = simultaneous_sprint_press ? cs.drains.find(trigger->ability_id) : nullptr;
    // A trigger the hold would read as the key still down is the next charge
    // when the held use's shot is already away (features/combat/data/held_press.h,
    // #1561: Multi Scatter Shot's second arrow). It is a use like any other
    // press: the lock below may refuse it.
    bool next_charge = false;
    if (definition && definition->held && cs.last_trigger_ability == trigger->ability_id
        && aoc::abilities::renews_hold(cs.holding, trigger->ability_id, now)) {
        aoc::combat::HeldUse held{cs.last_trigger_ability, cs.last_trigger_instance, {}};
        const int step = cs.last_trigger_animation;
        const auto* record = timing_catalog().find(definition->name);
        const auto fills = cast_duration_for(client_key, definition, step);
        const auto rate = montage_speed(client_key, definition, step);
        if (record && fills > 0 && rate > 0)
            held.fills_at = cs.ability_start + std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                std::chrono::duration<double>(record->for_step(step).at_wall(fills, rate, 0.0)));
        // A pool the held use spent from, with a charge still in it: an
        // ability with no cooldown has no entry and never qualifies.
        const auto pool = cs.cooldowns.find(cooldown_key(cs, trigger->ability_id));
        const bool spare_charge = pool != cs.cooldowns.end() && cooldown_ready(cs, trigger->ability_id);
        next_charge = aoc::combat::presses_again(held, trigger->ability_id, trigger->client_instance_id,
                                                 spare_charge, now);
        if (next_charge)
            spdlog::info("[Combat] {} pressed {} again inside its hold (instance {} after {}): its next charge",
                         state->identity.name, definition->name, trigger->client_instance_id, held.instance);
    }
    const bool continuing = (definition && definition->held && !next_charge
        && aoc::abilities::renews_hold(cs.holding, trigger->ability_id, now))
        || (sprint_drain && sprint_drain->instance == trigger->client_instance_id);
    const auto breaks = effect_break_plan(client_key, *state, definition, now);
    if (const auto lock = lock_after_planned_breaks(*state, breaks, continuing, now)) {
        end_trigger_of_locked_caster(cs, addr, client_key, state->identity.name, definition, *trigger, *lock, now);
        return;
    }
    if (sprint_drain && sprint_drain->instance == trigger->client_instance_id) return;
    // A queued skill must not replace a still-playing Whirlwind and end its animation at the press (#595).
    // Park the actual trigger until the current animation ends, before changing a hold or paying for the next use.
    // Explicit ForceAnimCancel abilities keep their ordinary cancellation path (design/ability-cancels.json).
    const auto* running_spin = cs.last_trigger_live ? ability_catalog().find(cs.last_trigger_ability) : nullptr;
    if (definition && running_spin && running_spin->name == "Fighter_Whirlwind"
        && trigger->ability_id != cs.last_trigger_ability && !definition->force_anim_cancel
        // CacheDB Fighter_BloodFusion, Cleric_FlashCure and General_Sprint have empty
        // AbilityAnimationSoftPaths; null montage skips same-slot CanCancel
        // (protocol notes,920-925). They take no spin slot.
        && !off_slot_press
        && !cs.last_trigger_client_ended
        && (now < cs.animation_free_at
            || (!cs.cast_released && aoc::net::hold_live(cs, running_spin->id, now)))) {
        cs.parked_trigger.park_until_cast_ends(*trigger);
        return;
    }
    if (definition && definition->held && !simultaneous_sprint_press) {
        // Every repeat renews the hold; only the first one is a use.
        // Answering the rest at all -- confirming them or refusing them --
        // is what took the block away from the player who was holding it.
        const bool still_down = aoc::abilities::renews_hold(cs.holding, trigger->ability_id, now) && !next_charge;
        const auto left = aoc::abilities::hold_left(cs.holding, now);
        // The first hold spans the ability's own animation. The client
        // sends nothing while that plays -- 620 ms of silence measured
        // after a block starts -- and a grace alone lapses in the gap.
        if (still_down) {
            cs.holding = aoc::abilities::renew(cs.holding, trigger->ability_id, now, aoc::abilities::kHoldGrace);
            cap_hold(cs);
            // Repeats do not replace the press's drain identity: its
            // release still names the original use, even after a repeat.
            // Once per hold, the first repeat that names a different
            // instance than the press (`HoldRepeats::other`): a repeat
            // naming the press's own instance is not news.
            const bool names_other = cs.hold_repeats.ability_id == trigger->ability_id
                && trigger->client_instance_id != cs.hold_repeats.instance;
            const bool first_other = names_other && cs.hold_repeats.other == 0;
            cs.hold_repeats.repeated(trigger->ability_id, trigger->client_instance_id);
            if (first_other)
                spdlog::info("[Timing] {} pressed while its hold still stands ({} ms left)",
                             state->identity.name, left.count());
            return;
        }
    }
    // Doing anything else gets a sitting character up, on the client
    // without a word to the server.
    if (cs.resting_ability && trigger->ability_id != cs.resting_ability)
        end_rest(cs, addr, client_key, definition ? definition->name.c_str() : "another ability");
    if (trigger->ability_id != aoc::abilities::kGeneralGuard && cs.drains.find(aoc::abilities::kGeneralGuard)) {
        end_ability(cs, addr, client_key, aoc::abilities::kGeneralGuard);
        if (const auto ended = cs.drains.stop(aoc::abilities::kGeneralGuard))
            end_drain(cs, client_key, *ended, "used another ability");
        cs.holding = aoc::abilities::let_go(cs.holding, aoc::abilities::kGeneralGuard, now);
    }
    // And one sitting to eat (consumables.inl).
    interrupt_item_casts(cs, client_key, trigger->ability_id);
    const auto weapons = equipped_weapons_of(state->identity.id);
    // A swing of the other set's worn weapon, from a client that drew that
    // set: the client's own `CanUseAbility` refuses it before sending
    // whenever the other set is drawn, so it names the set the client has
    // drawn, and the server's flag is the stale one. Live 2026-09-29 a Bard
    // was refused sixteen swings of its Scepter in 103 s because the server
    // held the ranged set and the client never had it. Not a `!cast`, which
    // the server made and which names nothing about the client's hand.
    // Refusing it stays retail's rule (`may_use`); what is decided here is
    // whose word the drawn set is (abilities/weapon_set_policy.h).
    if (definition && !aoc::net::CastCommand::made_by_server(trigger->client_instance_id)) {
        if (const auto set = aoc::abilities::WeaponSetPolicy::set_to_adopt(
                &weapon_attack_catalog(), definition->id, weapons.primary, weapons.ranged,
                state->using_ranged_weapon, cs.since_weapon_set_answered(std::chrono::steady_clock::now()))) {
            spdlog::info("[WeaponSet] {} swings {}, the attack of its {} weapon, while the server holds the {} "
                         "set drawn: the client's word stands", state->identity.name, definition->name,
                         *set ? "ranged" : "melee", *set ? "melee" : "ranged");
            apply_weapon_set(cs, addr, client_key, *set);
            // The gates below ask the set the client has drawn.
            if (const auto ruled = character_states_.snapshot(client_key)) {
                run_admitted_trigger(cs, addr, client_key, ruled, definition, weapons.primary, weapons.ranged,
                                     std::move(trigger));
                return;
            }
        }
    }
    run_admitted_trigger(cs, addr, client_key, state, definition, weapons.primary, weapons.ranged, std::move(trigger));
}

void GameServer::end_trigger_of_dead_caster(ClientState& cs, const sockaddr_in& addr, const std::string& client_key,
                                const std::string& caster_name, int32_t client_instance_id) {
    if (cs.refusals.say(0, aoc::abilities::Refusal::Dead)
        || aoc::net::CastCommand::made_by_server(client_instance_id))
        note_refusal(client_key, caster_name, "", aoc::abilities::Refusal::Dead, "the character is dead");
    end_refused_trigger(cs, addr, client_key, client_instance_id);
}

void GameServer::end_trigger_of_locked_caster(ClientState& cs, const sockaddr_in& addr, const std::string& client_key,
                                  const std::string& caster_name,
                                  const aoc::abilities::AbilityDefinition* definition,
                                  const aoc::protocol::emit::AbilityTrigger& trigger,
                                  const aoc::world::StatusEffect& lock,
                                  std::chrono::steady_clock::time_point now) {
    if (lock.name != cs.refused_under || lock.expires != cs.refused_until
        || aoc::net::CastCommand::made_by_server(trigger.client_instance_id)) {
        spdlog::info("[Combat] {} cannot use {}: {} stands on them for {:.1f}s more",
                     caster_name, definition ? definition->name : std::string("an unnamed record"),
                     lock.name, std::chrono::duration<double>(lock.expires - now).count());
        cs.refused_under = lock.name;
        cs.refused_until = lock.expires;
        note_refusal(client_key, caster_name, ability_catalog().label(trigger.ability_id),
                     aoc::abilities::Refusal::Locked,
                     fmt::format("locked by {}, {:.1f}s left", lock.name,
                                 std::chrono::duration<double>(lock.expires - now).count()));
    }
    end_refused_trigger(cs, addr, client_key, trigger.client_instance_id);
}

void GameServer::run_admitted_trigger(ClientState& cs, const sockaddr_in& addr, const std::string& client_key,
                          const std::optional<aoc::world::CharacterSnapshot>& admitted_state,
                          const aoc::abilities::AbilityDefinition* definition,
                          uint64_t primary_weapon, uint64_t ranged_weapon,
                          std::optional<aoc::protocol::emit::AbilityTrigger> trigger) {
    drain_held_effect_windows(cs, addr, client_key);
    drain_deferred_effect_costs(cs, addr, client_key);
    drain_intercept_travel(cs, addr, client_key);
    drain_contact_windows(cs, addr, client_key);
    // Earlier consumption reactions and refused uses must not borrow the
    // preceding cast's target. Delayed work owns its own immutable copy.
    auto previous_pvp_intent = std::move(cs.pvp_attack_intent);
    const auto pvp_intent_ticket = cs.ticket_serial;
    bool pvp_use_started = false;
    struct RestoreIntentOnRefusal {
        std::function<void()> restore;
        ~RestoreIntentOnRefusal() { restore(); }
    } restore_pvp_intent{[&] {
        if (pvp_use_started) return;
        if (auto* current = clients_.find(client_key);
            current && current->ticket_serial == pvp_intent_ticket)
            current->pvp_attack_intent = std::move(previous_pvp_intent);
    }};
    cs.pvp_attack_intent = {};
    auto previous_trigger_target = std::move(cs.trigger_target_override);
    const bool previous_trigger_pvp_force = cs.trigger_pvp_force;
    cs.trigger_target_override = trigger ? resolve_trigger_target(cs, client_key, trigger->targets) : std::nullopt;
    cs.trigger_pvp_force = trigger && trigger->pvp_force_flag;
    if (!cs.trigger_target_override && hover_casting_enabled(cs) && cs.hover_target_guid)
        cs.trigger_target_override = resolve_character_guid_target(cs, client_key, *cs.hover_target_guid);
    struct RestoreTriggerTarget {
        std::function<void()> restore;
        ~RestoreTriggerTarget() { restore(); }
    } restore_trigger_target{[&] {
        if (auto* current = clients_.find(client_key);
            current && current->ticket_serial == pvp_intent_ticket) {
            current->trigger_target_override = std::move(previous_trigger_target);
            current->trigger_pvp_force = previous_trigger_pvp_force;
        }
    }};
    const auto fresh = character_states_.snapshot(client_key);
    const auto& state = fresh ? fresh : admitted_state;
    if (!state || state->dead) {
        end_refused_trigger(cs, addr, client_key, trigger->client_instance_id);
        return;
    }
    // This authored recast resolves its live marked creature (or player, `pet_pvp`) in dimensional_bolt_recast, not the current selection.
    const bool bolt_moves_pet = cs.active_pet
        && aoc::world::bolt_recast(trigger->ability_id, trigger->animation_index) != aoc::world::BoltRecast::None;
    std::optional<HitRecipient> resolved_unit_recipient;
    aoc::abilities::MontageChoiceResult resolved_montage_choice;
    if (definition && !bolt_moves_pet
        && catalogs_.montage_choices(config_.design_directory).contains(definition->name, definition->id)) {
        const bool unit = targeting_catalog().aim_mode(definition->id) == "unit"
            && targeting_catalog().target_requirement(definition->id) == "Always";
        if (unit) resolved_unit_recipient = unit_use_recipient(cs, client_key, *definition, cs.trigger_target_override);
        resolved_montage_choice = select_instant_use_choice(cs, client_key, *state, *definition, resolved_unit_recipient ? &*resolved_unit_recipient : nullptr);
        bool instant = resolved_montage_choice.choice && resolved_montage_choice.choice->animation_paths.empty();
        bool reachable = !unit || resolved_unit_recipient.has_value();
        if (reachable && resolved_unit_recipient && !instant) {
            aoc::world::NpcCombatant body;
            body.actor_guid = resolved_unit_recipient->actor;
            body.x = resolved_unit_recipient->at[0]; body.y = resolved_unit_recipient->at[1]; body.z = resolved_unit_recipient->at[2];
            const auto* npc = npc_combat().find(resolved_unit_recipient->actor);
            reachable = target_in_reach(cs, definition->id, npc ? *npc : body);
            // If an out-of-range friendly target caused an animated choice to fail reach
            // on a SelfOnly fallback ability (e.g. Tank_Intercept with a stale defensive
            // target, #1366), fall back to Self and re-evaluate the montage choice.
            if (!reachable && resolved_unit_recipient->actor != character_actor(client_key)
                && targeting_catalog().fallback_target(definition->id) == "SelfOnly") {
                const auto mask = targeting_catalog().applicable_targets(definition->id);
                if (mask && (*mask & aoc::world::affected_target::kSelf)) {
                    if (const auto self = hit_recipient_of(cs, client_key, character_actor(client_key))) {
                        resolved_unit_recipient = self;
                        resolved_montage_choice = select_instant_use_choice(
                            cs, client_key, *state, *definition, &*resolved_unit_recipient);
                        instant = resolved_montage_choice.choice
                            && resolved_montage_choice.choice->animation_paths.empty();
                        reachable = true;
                    }
                }
            }
        }
        if (!reachable || resolved_montage_choice.refused || (resolved_montage_choice.known && !resolved_montage_choice.choice)
            || (resolved_unit_recipient && !ability_use_in_sight(cs, client_key, *definition, resolved_unit_recipient->actor))) {
            note_refusal(client_key, state->identity.name, definition->name,
                         aoc::abilities::Refusal::Requirement, "actual target or montage is unavailable");
            end_refused_trigger(cs, addr, client_key, trigger->client_instance_id);
            return;
        }
        // Server-authoritative guard for mixed single-target/AoE animated abilities
        // (e.g. Rogue Lacerate, Kick, Thrash, Doublestrike): if a trigger names an AoE
        // step whose authored montage-choice condition evaluates false on the server
        // (such as missing Rogue_Advantage or Rogue_Trounce), downgrade to the matching
        // single-target locked-melee step before admission and hit scheduling.
        if (!resolved_montage_choice.choice) {
            const auto& montage_choices = catalogs_.montage_choices(config_.design_directory);
            const auto* timing = timing_catalog().find(definition->name);
            const auto* choices = montage_choices.choices_for(definition->name, definition->id);
            if (timing && choices && choices->size() == timing->steps.size()
                && aoc::abilities::mixes_locked_melee_and_area(definition->id, *timing, ability_hits())) {
                const auto caster_actor = character_actor(client_key);
                const auto choice_now = aoc::world::EffectClock::now();
                auto choice_use = effects().use_of(*state, 1.0f, true);
                choice_use.owner_key = client_key;
                choice_use.target_is_instigator = true;
                choice_use.caster_at = cs.position_current;
                choice_use.target_at = cs.position_current;
                choice_use.target_facing_deg = cs.facing_deg;
                const int resolved_step = montage_choices.resolve_animated_aoe_step(
                    definition->name, trigger->animation_index,
                    [&](size_t step_idx) {
                        return aoc::abilities::step_targets_locked_melee(
                            definition->id, timing->steps[step_idx].hits, ability_hits());
                    },
                    [&](const std::string& expression) {
                        return effects().number_of(expression, caster_actor, choice_now,
                                                   definition->name + " animated montage choice", &choice_use);
                    },
                    definition->id);
                if (resolved_step != trigger->animation_index) {
                    spdlog::debug("[Combat] {} {} montage step {} downgraded to {} (server choice gate false)",
                                  state->identity.name, definition->name, trigger->animation_index, resolved_step);
                    trigger->animation_index = resolved_step;
                }
            }
        }
    }
    // Recompute from the caster as it stands, including a parked retry.
    // Only locks this plan will actually remove may be bypassed.
    const auto break_now = std::chrono::steady_clock::now();
    const auto breaks = effect_break_plan(client_key, *state, definition, break_now);
    if (const auto lock = lock_after_planned_breaks(*state, breaks, false, break_now)) {
        end_trigger_of_locked_caster(cs, addr, client_key, state->identity.name, definition, *trigger, *lock, break_now);
        return;
    }
    // Refused before anything else happens. Confirming a use, applying
    // its effects and swinging at the target are what a use *is*, so a
    // gate that runs after them gates nothing.
    // Too early is not the same as not allowed, and only the second is
    // worth answering. The client offers a use every 30 ms and the gate
    // lets one through every 400; cancelling the rest cancels an
    // animation the client has already started, which is the flicker the
    // wire journal caught -- one confirmation followed by twenty-seven
    // `ClientEndAbility` calls in 840 ms. The extra offers are dropped.
    // No charge left, no use. The ledger is the server's, so it has to be
    // the server that refuses -- a count it keeps but does not enforce is
    // decoration. An ability whose record names no cooldown is never
    // refused here.
    // Cost alternatives may take zero charges. Their admission checks the
    // selected price and native timed-cooldown flag together in pay_for_use.
    // Other callers still need cooldown_ready's actual ledger state.
    if ((!definition || definition->costs.empty()) && !cooldown_ready(cs, trigger->ability_id)) {
        spdlog::info("[Combat] {} has no charge of {} left", state->identity.name,
                     definition ? definition->name : std::to_string(trigger->ability_id));
        if (const auto owed = cs.cooldowns.find(cooldown_key(cs, trigger->ability_id)); owed != cs.cooldowns.end())
            note_refusal(client_key, state->identity.name, ability_catalog().label(trigger->ability_id),
                         aoc::abilities::Refusal::Cooldown,
                         aoc::abilities::cooldown_left_text(
                             aoc::abilities::charge_back_in(owed->second.refill_at, owed->second.due_at,
                                                            owed->second.seconds, synchronized_seconds()),
                             owed->second.remaining, owed->second.maximum));
        end_refused_trigger(cs, addr, client_key, trigger->client_instance_id);
        return;
    }
    // What the record says must hold before anything is paid for: a
    // Summoner's pet, a weapon in the right hand, an enemy selected.
    // Checked before the cost so a refused use costs nothing.
    if (definition
        && !may_use(cs, client_key, *state, *definition, primary_weapon, ranged_weapon, trigger->animation_index)) {
        end_refused_trigger(cs, addr, client_key, trigger->client_instance_id);
        return;
    }
    // An item's cast -- a food, a salve, a scroll, a loot box's
    // Open_Lootbox -- is cast from an item the character holds, and the
    // item has gates of its own (consumables.inl, `item_cast_for`). The
    // trigger's own payload names the item where the client sent one
    // (`ClientState::trigger_payload`, this use's alone); a `!cast` and a
    // trigger whose payload is gone fall back to the stack a ServerItemUsed
    // named, then to the first carried stack that casts it. Refused like
    // every other gate here: the client's predicted instance is ended.
    std::optional<ItemCastUse> item_cast;
    if (definition && item_activations().is_item_cast(trigger->ability_id)) {
        const auto* payload = cs.trigger_payload && cs.trigger_payload->instance == trigger->client_instance_id
            ? &*cs.trigger_payload : nullptr;
        item_cast = payload
            ? item_cast_for(cs, client_key, *state, trigger->ability_id, payload->bytes.data(), payload->bytes.size(),
                            payload->start, payload->bits)
            : item_cast_for(cs, client_key, *state, trigger->ability_id, nullptr, 0, 0, 0);
        if (!item_cast) {
            end_refused_trigger(cs, addr, client_key, trigger->client_instance_id);
            return;
        }
    }
    // The animation queue refuses a use too -- one already waiting its
    // turn (abilities/animation_gate.h) -- and that refusal used to come
    // after the payment, so a press the queue turned away had paid for a
    // use that never began. Asked here first, moving nothing: `admit`
    // refuses only while the queued use's start is still ahead of `now`,
    // only `begin_animation` moves that start, and `now` only grows, so a
    // press admitted here is admitted there too. That property of
    // `admit` is pinned (`an_admitted_press_stays_admitted` in
    // test_ability_cost); this order -- asked here, before `pay_for_use`
    // -- is not, because no test reaches the handler. Held abilities are
    // priced at the press now (`abilities::price_of`), so this matters
    // for them as much as for a pressed one.
    //
    // Unless this press cancels what is playing: a dodge rolled during a
    // cast (`bForceAnimCancel`; net/connection/use_cancel.h, docs/abilities.md
    // "Cancelling a cast"). Retail's `CanUseAbility` marks the running
    // instance cancelled rather than answering `CastInProgress`, so the roll
    // is not queued behind the cast. Decided here, done only once the press
    // has paid below: a roll refused for its Stamina cancels nothing.
    //
    // Never a use that modifies the running cast (Divine Infusion,
    // `modifies_running_cast` below): it is there to complete that cast, not
    // to end it. Its record carries no `bForceAnimCancel`
    // (design/ability-cancels.json does not list it), so this only says so.
    const bool modifies_cast = definition && modifies_running_cast(*definition);
    const bool instant_blood_fusion = definition && definition->name == "Fighter_BloodFusion";
    const bool instant_flash_cure = definition && definition->name == "Cleric_FlashCure";
    const bool simultaneous_sprint = definition && definition->name == "General_Sprint";
    const bool concurrent_emote = definition && definition->montage_group == "EmoteGroup"
        && definition->class_name != aoc::abilities::AbilityLoadout::kEmoteClass && !definition->held;
    const auto gate_now = std::chrono::steady_clock::now();
    const bool foreground_busy = cs.ability_start > gate_now
        || (cs.last_trigger_live && (cs.holding.ability_id != 0 || gate_now < cs.animation_free_at));
    // Any admitted montage-less choice (e.g. Tank_Intercept self-shield, Tank_Grit,
    // Tank_Aegis/Protect cancel, Rogue_Adrenaline, Ranger_LightningReload, #1366)
    // fires off-slot without queueing behind or clobbering an active swing/hold.
    const bool instant_choice_off_slot = definition && foreground_busy
        && !instant_blood_fusion && !instant_flash_cure && !simultaneous_sprint && !modifies_cast
        && !concurrent_emote
        && !item_cast && !bolt_moves_pet && !definition->held && !is_dismount(trigger->ability_id)
        && definition->shared_cooldown_tag != "Bard_Music"
        && resolved_montage_choice.choice && resolved_montage_choice.choice->animation_paths.empty()
        && !resolved_montage_choice.choice->hit_keys.empty()
        && aoc::world::pet_command_from_ability(trigger->ability_id) == aoc::world::PetCommandKind::Unknown;
    const bool off_slot_use = instant_blood_fusion || instant_flash_cure || simultaneous_sprint
        || instant_choice_off_slot || concurrent_emote;
    // A press with no montage cuts nothing through a weapon swing's AnimCancel
    // window: retail walks `CanCancel` only when the press's montage is not
    // null (protocol notes, 920-925), so the client,
    // which never left the swing, would play it on with its hits taken back
    // here. The timing catalog holds every ability with an animation; Mark
    // Prey, Fortissimo and Essence Infusion are in none of its files.
    const bool press_plays_montage = definition && timing_catalog().find(definition->name) != nullptr;
    const auto cancelling = definition && !modifies_cast && !off_slot_use
        ? aoc::net::cancelled_by(cs, *definition, std::chrono::steady_clock::now(),
                                 [this](uint64_t ability) { return ability_catalog().find(ability); },
                                 [&](uint64_t ability) { return spared_from_cancel(cs, client_key, ability); },
                                 press_plays_montage)
        : std::vector<aoc::abilities::UseReceipt>{};
    // Or unless what is playing stands open to any press: its AnimCancel window
    // (`aoc::net::open_to_anim_cancel`, a Bard's dance). The client has already
    // left it, so this press waits for nothing, a swing no more than a skill.
    // Decided here and done once the press has paid, as a cancel is.
    const bool walks_out = definition && cancelling.empty() && !modifies_cast && !off_slot_use
        && aoc::net::open_to_anim_cancel(cs, std::chrono::steady_clock::now(), definition);
    // A basic attack does not cut a cast (abilities/basic_attack_wait.h: the
    // rule is the card's patch-note line, not a retail finding; what retail
    // shows is only that a refused trigger stays queued, protocol-ref). The
    // gate's three-second shortcut would start the swing now and admitting it
    // would end the cast on the wire; instead the swing waits until the cast
    // has actually finished and then carries on (`retry_parked_trigger`).
    // That is only for a cast that is still running and that the swing would
    // not leave running anyway: not a held ability, which repeats its trigger
    // and would end the parked swing at once (a block is cut by the attack,
    // `use_ability`), not a meal sat down to (any other ability stands the
    // character up), not a use that has ended or been cancelled
    // (`last_trigger_live`, `animation_free_at`) or that the client has itself
    // ended (`last_trigger_client_ended`), and not a combo step against
    // another basic attack, which uses the ordinary gate. Everything else
    // below is develop's path. Not acknowledged until the swing runs.
    if (definition && cancelling.empty() && !walks_out && aoc::abilities::is_basic_attack(definition->name)) {
        const auto* running = cs.last_trigger_ability ? ability_catalog().find(cs.last_trigger_ability) : nullptr;
        const auto* eaten = cs.last_trigger_ability ? item_activations().cast(cs.last_trigger_ability) : nullptr;
        if (aoc::abilities::basic_attack_waits(std::chrono::steady_clock::now(), running, eaten && eaten->cancel_on_move,
                                               cs.last_trigger_live && !cs.last_trigger_client_ended, cs.animation_free_at)) {
            spdlog::info("[Combat] {}'s basic attack waits out {}", state->identity.name,
                         running ? running->name : "the cast");
            if (cs.refusals.say(trigger->ability_id, aoc::abilities::Refusal::Queued)
                || aoc::net::CastCommand::made_by_server(trigger->client_instance_id))
                note_refusal(client_key, state->identity.name, ability_catalog().label(trigger->ability_id),
                             aoc::abilities::Refusal::Queued, "a basic attack waits until the cast finishes");
            cs.parked_trigger.park_until_cast_ends(*trigger);
            return;
        }
    }
    if (definition && cancelling.empty() && !walks_out && !modifies_cast && !off_slot_use
        && aoc::net::awaits_anim_cancel(cs, *definition, std::chrono::steady_clock::now(),
                                        [this](uint64_t ability) { return ability_catalog().find(ability); },
                                        [&](uint64_t ability) { return spared_from_cancel(cs, client_key, ability); },
                                        press_plays_montage)) {
        spdlog::debug("[Combat] {}'s {} waits for the running use's animation cancel window; parked",
                      state->identity.name, definition->name);
        cs.parked_trigger.park_until_cast_ends(*trigger);
        return;
    }
    if (cancelling.empty() && !walks_out && !modifies_cast && !off_slot_use
        && !aoc::abilities::admit({cs.ability_start, cs.animation_free_at}, std::chrono::steady_clock::now()).accepted) {
        spdlog::debug("[Combat] {} asked for another use with one already queued; parked",
                      state->identity.name);
        if (cs.refusals.say(trigger->ability_id, aoc::abilities::Refusal::Queued)
            || aoc::net::CastCommand::made_by_server(trigger->client_instance_id))
            note_refusal(client_key, state->identity.name, ability_catalog().label(trigger->ability_id),
                         aoc::abilities::Refusal::Queued,
                         fmt::format("starts in {} ms", std::chrono::duration_cast<std::chrono::milliseconds>(
                                                            cs.animation_free_at - std::chrono::steady_clock::now())
                                                            .count()));
        // Not dropped: retail leaves it queued for `CastInProgress`
        // (protocol notes) and its own component tick
        // retries it (`retry_parked_trigger`, protocol notes
        // protocol-ref). The slot was already emptied, if it held
        // anything, the moment this trigger arrived (top of
        // `use_ability`), so nothing here is ended twice.
        cs.parked_trigger.park(*trigger);
        return;
    }
    // Independent EmoteGroup gate (e.g. Bard_Misc_Flourish, #2045): gates only
    // against a prior EmoteGroup use, never touching DefaultGroup's clock or parked slot.
    if (concurrent_emote && cs.emote_use
        && !aoc::abilities::admit({cs.emote_use->started, cs.emote_use->free_at}, gate_now).accepted) {
        spdlog::debug("[Combat] {} asked for another {} with one already queued; refused",
                      state->identity.name, definition->name);
        if (cs.refusals.say(trigger->ability_id, aoc::abilities::Refusal::Queued)
            || aoc::net::CastCommand::made_by_server(trigger->client_instance_id))
            note_refusal(client_key, state->identity.name, ability_catalog().label(trigger->ability_id),
                         aoc::abilities::Refusal::Queued,
                         fmt::format("starts in {} ms", std::chrono::duration_cast<std::chrono::milliseconds>(
                                                            cs.emote_use->free_at - gate_now)
                                                            .count()));
        end_refused_trigger(cs, addr, client_key, trigger->client_instance_id);
        return;
    }
    // Nothing to pay with, no use: the pools are the server's ledger as
    // much as the charges are. Paid here, before the animation begins,
    // so a refused use begins nothing -- and once per press: a held
    // ability's repeats returned above, before any gate, and every gate
    // that can refuse this press has had its say.
    // `&cs`: playtest's price reads the connection too (pay_for_use,
    // game_server_abilities.inl).
    // What it pays is kept for its receipt (`remember_use`), so a cancel
    // before it is consumed can give it back -- and what its press does to
    // the caster, so that cancel can take it off or knows it cannot.
    // A ground-placed ability's aim point must be within its range of the caster: the point travels in the trigger and nothing else
    // bounded it (abilities.aim_tolerance_cm over the record's ValidDistance x combat.ranged_reach_scale, and the vertical slack). Asked
    // before the price, so a refused aim costs nothing; the server's own `!cast` is not asked.
    if (definition && trigger->has_location && anticheat_tuning_.abilities.enabled &&
        !aoc::net::CastCommand::made_by_server(trigger->client_instance_id)) {
        // A clicked lunge follows AreaTargetRange, the client's ground decal, rather than its selected-target
        // ValidDistance (Leapstrike: 3000 vs 2000 cm, design/ability-aim.json). Otherwise the ordinary record range
        // or the distance of an unbounded leap's own lunge applies (abilities/aim_reach.h).
        const double aimed_cm = aoc::abilities::aim_reach_cm(targeting_catalog().reach_of(trigger->ability_id),
                                                             timing_catalog().find(definition->name),
                                                             config_.combat.ranged_reach_scale,
                                                             targeting_catalog().area_decal_range(trigger->ability_id));
        if (aimed_cm > 0) {
            const double limit = aimed_cm + anticheat_tuning_.abilities.aim_tolerance_cm;
            if (!aoc::anticheat::aim_in_reach(cs.position_current, {trigger->x, trigger->y, trigger->z}, limit,
                                              anticheat_tuning_.abilities.vertical_slack_cm)) {
                aoc::anticheat::report(aoc::anticheat::Kind::ability, client_key,
                                       fmt::format("aims {} at ({:.0f},{:.0f},{:.0f}), past its {:.0f} cm; refused",
                                                   definition->name, trigger->x, trigger->y, trigger->z, limit));
                end_refused_trigger(cs, addr, client_key, trigger->client_instance_id);
                return;
            }
        }
    }
    // Go To Location's point must be within its record's AreaTargetRange of the owner
    // (Summoner_PetCommand_GotoLocation 4000 in the client's CacheDB, design/ability-aim.json `area_decal_range`):
    // the client's decal stops there, and the record has no ValidDistance for the gate above. Refused before
    // the price and before the order is touched, so the pet keeps doing what it was told last. Not an
    // anticheat switch: this is the command's own rule, so it holds with the ability checks turned off.
    if (trigger->has_location && trigger->ability_id == aoc::world::PetCommandAbilities::kGotoLocation &&
        !aoc::net::CastCommand::made_by_server(trigger->client_instance_id)) {
        const double range = targeting_catalog().area_decal_range(trigger->ability_id);
        if (range > 0 &&
            !aoc::anticheat::aim_in_reach(cs.position_current, {trigger->x, trigger->y, trigger->z},
                                          range + anticheat_tuning_.abilities.aim_tolerance_cm,
                                          anticheat_tuning_.abilities.vertical_slack_cm)) {
            spdlog::info("[Pet] {} pointed Go To Location at ({:.0f},{:.0f},{:.0f}), past its {:.0f} cm; refused",
                         client_key, trigger->x, trigger->y, trigger->z, range);
            end_refused_trigger(cs, addr, client_key, trigger->client_instance_id);
            return;
        }
    }
    // A use only an enemy selected within the ability's own range may take (`lands_on_selected_enemy_only`) is refused
    // here, before the price and the cooldown, when that enemy is out of its reach: `strike_active_target` asks the same
    // `target_in_reach` of the same selection a moment later and lands nothing, so the press was paid for, animated and
    // cooled down for nothing (#1105). The client's predicted instance is ended (`end_refused_trigger`), as for every
    // refusal; the reason goes to the log. No selection, a friendly creature, or an unknown caster position is left to
    // the landing as before; a selected player it may not harm is refused by the next block (#1249).
    if (definition && definition->class_name != "Tank" && !trigger->has_location && cs.position_current
        && cs.harm_target().is_valid()
        && lands_on_selected_enemy_only(targeting_catalog(), projectile_paths(), *definition, trigger->animation_index)) {
        // The bolt's first press with the own pet selected strikes what the pet fights (`bolt_victim`), so that
        // creature's reach is what is checked, as `strike_active_target` checks it a moment later.
        const auto harm_id = cs.harm_target().ObjectId;
        const auto selected = definition->id == aoc::world::kDimensionalBolt && cs.active_pet && !bolt_moves_pet
            ? aoc::world::bolt_victim(harm_id, cs.active_pet->actor.ObjectId,
                                      cs.active_pet->orders.target)
            : harm_id;
        std::optional<aoc::world::NpcCombatant> held;
        const aoc::world::NpcCombatant* aimed = npc_combat().find(selected);
        if (aimed) {
            if (!aimed->alive() || !player_may_harm(cs, *aimed)) aimed = nullptr;
        } else if (const auto player = selected_hostile_player(cs, client_key)) {
            // The stand-in `strike_active_target` asks of a selected player (`player_body`): their place and z, a default body.
            aoc::world::NpcCombatant at{};
            at.actor_guid = player->actor;
            at.id = player->key;
            at.x = player->x;
            at.y = player->y;
            at.z = player->z;
            at.body_radius_cm = aoc::world::kDefaultNpcBodyRadiusCm;
            held = std::move(at);
        } else {
            held = hostile_companion(cs, client_key, selected);
        }
        if (held) aimed = &*held;
        if (aimed && !target_in_reach(cs, definition->id, *aimed)) {
            const auto& from = *cs.position_current;
            note_refusal(client_key, state->identity.name, ability_catalog().label(trigger->ability_id),
                         aoc::abilities::Refusal::Requirement,
                         fmt::format("out of reach: {} is {:.2f} m away, centre to centre", aimed->id,
                                     std::hypot(aimed->x - from[0], aimed->y - from[1]) / 100.0));
            end_refused_trigger(cs, addr, client_key, trigger->client_instance_id);
            return;
        }
    }
    // An enemy-only unit use (`aims_at_selected_enemy`, melee too: Backstab, Rogue_Stab) whose selection is another
    // player it may not harm -- a party member, a NonCombatant without the force flag, a dead one -- is refused here,
    // before the price and the cooldown, and its predicted instance ended: `strike_active_target` lands nothing on such a
    // player, so the press was paid and animated for nothing and showed no number (#1249). Selected creatures keep
    // their landing's own `player_may_harm` answer. Dimensional Bolt's second press with a pet out is not aimed at the
    // selection: `dimensional_bolt_recast` moves the pet to what its bolt marked whatever player is selected.
    if (const auto& explicit_harm = (cs.trigger_target_override && cs.trigger_target_override->is_valid())
                                        ? *cs.trigger_target_override
                                        : cs.active_target;
        definition && definition->class_name != "Tank" && !trigger->has_location && explicit_harm.is_valid()
        && !bolt_moves_pet && !npc_combat().find(explicit_harm.ObjectId)
        && aims_at_selected_enemy(targeting_catalog(), projectile_paths(), *definition, trigger->animation_index)) {
        const auto character = remote_players_.character_at(explicit_harm.ObjectId);
        if (character && *character != cs.char_id && !selected_hostile_player(cs, client_key)) {
            note_refusal(client_key, state->identity.name, ability_catalog().label(trigger->ability_id),
                         aoc::abilities::Refusal::Requirement, "the selected player may not be harmed");
            end_refused_trigger(cs, addr, client_key, trigger->client_instance_id);
            return;
        }
    }
    // An ability that steps its caster to the actor its confirmation names (`steps_to_cast_target`: Shadowstep) moves
    // nobody when it names none: the client's teleport finds no target. Asked here, before the price and the cooldown,
    // with the same `cast_target_actor` the confirmation asks a moment later: a selection out of reach, or one the
    // ability's mask does not admit, used to pay Mana and start 20 s of cooldown for nothing (#1623).
    if (definition && aoc::combat::steps_to_cast_target(definition->name)
        && !cast_target_actor(cs, client_key, definition->id, trigger->animation_index)) {
        note_refusal(client_key, state->identity.name, ability_catalog().label(trigger->ability_id),
                     aoc::abilities::Refusal::Requirement, "no selected target within reach to step to");
        end_refused_trigger(cs, addr, client_key, trigger->client_instance_id);
        return;
    }
    cs.use_paid.clear();
    cs.use_put_on.clear();
    cs.use_renewed = false;
    cs.use_reacted = false;
    cs.toggle_switched_off = false;
    if (definition && !pay_for_use(client_key, *state, *definition, &cs, !defers_effect_consumption(definition))) {
        end_refused_trigger(cs, addr, client_key, trigger->client_instance_id);
        return;
    }
    // A Health price that took the last point is a death like any other
    // (`world::Character::spend`), and the use dies with its caster: no
    // confirmation, no cooldown, no effect and no strike from a corpse.
    if (refused_while_dead(cs, client_key, "finish a use it died paying for")) {
        effects().owner_dies(client_key, character_actor(client_key), character_actor(client_key));
        if (telemetry_.on(aoc::telemetry::Family::Combat)) telemetry_death(client_key, aoc::telemetry::DeathCause::SelfCost, {});
        note_refusal(client_key, state->identity.name, ability_catalog().label(trigger->ability_id),
                     aoc::abilities::Refusal::DiedPaying, "");
        end_refused_trigger(cs, addr, client_key, trigger->client_instance_id);
        return;
    }
    // Server timing policy: the record-backed CC break commits only after
    // all admission gates and payment, so a refused Wings grants no free break.
    for (const auto& on : breaks.effects)
        effects().take_off(character_actor(client_key), on, std::chrono::steady_clock::now());
    if (!breaks.effects.empty())
        effects().flush_taken_off(character_actor(client_key), std::chrono::steady_clock::now());
    // The press stands, so what it cancels ends now: the cast's hits not yet
    // due, its field, its item; its price and its charge back when it had
    // not yet been consumed; and the character free, so the roll plays at
    // once (`cancel_running_uses`).
    if (!cancelling.empty())
        cancel_running_uses(cs, addr, client_key, *state, cancelling, definition->name);
    if (walks_out) {
        const auto now = std::chrono::steady_clock::now();
        if (auto* left = aoc::net::open_to_anim_cancel(cs, now, definition)) {
            spdlog::info("[Combat] {} leaves {} {:.2f}s in through its animation cancel, for {}: its hits and field run on",
                         state->identity.name, ability_catalog().label(left->ability),
                         std::chrono::duration<double>(now - left->started).count(), definition->name);
            aoc::net::walk_out_of_use(cs, *left, now);
        }
    }
    if (definition && definition->held && !simultaneous_sprint) {
        const auto hold_now = std::chrono::steady_clock::now();
        auto least = aoc::abilities::kHoldGrace;
        const auto playing = animation_seconds(client_key, definition, trigger->animation_index);
        if (playing > 0)
            least = std::chrono::milliseconds(static_cast<int>(std::lround(playing * 1000.0)));
        cs.hold_cap = definition->max_hold_seconds <= 0 && cast_sections().plays_once(definition->name)
            ? hold_now + least + aoc::abilities::kHoldGrace
            : std::chrono::steady_clock::time_point{};
        cs.holding = aoc::abilities::renew(cs.holding, trigger->ability_id, hold_now, least);
        cap_hold(cs);
        report_hold_repeats(client_key,
                            cs.hold_repeats.pressed(trigger->ability_id, trigger->client_instance_id));
        spdlog::info("[Combat] {} is holding {}", state->identity.name, definition->name);
    }
    // Sitting down: the rest lasts until the character is let go of,
    // moves off the spot or uses anything else (`end_rest`,
    // `end_rest_if_broken`).
    if (definition && is_rest(*definition) && cs.position_current) {
        cs.resting_ability = trigger->ability_id;
        cs.resting_at = *cs.position_current;
    }
    // The use is consumed: what the passives make of that -- a Cleric's
    // Divine Power on an ability tagged for it, and Rogue_Stealth's own
    // break (`Reaction_Stealth_AbilityBreak`, design/effect-reactions.json)
    // reading the ability's own name.
    // Whether that moved anything is kept for the use's receipt: a cancel
    // before the use is consumed cannot take a passive's reaction back, so
    // it leaves the price and the charge where they are (`settle_cancel`;
    // docs/open-defects.md, "A cast cancelled by a roll").
    const bool defer_consume = defers_effect_consumption(definition)
        || defers_ability_consumed(definition, trigger->animation_index);
    if (!defer_consume) {
        const auto before = caster_mark(client_key);
        // A cooldown cut on this very ability waits for its cooldown to start
        // (`modify_cooldown`, `apply_held_cooldown_cuts` below).
        cs.consuming_ability = trigger->ability_id;
        cs.held_cooldown_cuts.clear();
        // Summon_Mount and other unnamed records have no AbilityDefinition, yet
        // still consume an ability and must break Rogue_Stealth / Ranger_Camouflage (#1343).
        effects().ability_consumed(client_key, character_actor(client_key), trigger->ability_id,
                                   definition ? definition->tags : std::vector<std::string>{},
                                   definition ? definition->name : ability_catalog().label(trigger->ability_id));
        cs.consuming_ability = 0;
        if (caster_mark(client_key) != before) cs.use_reacted = true;
    }
    // Stealth comes off when anything but its allow-list is used, from
    // either list -- the engine's reaction above walks the ability
    // path's effects too -- and the client is shown so at once.
    if (!defer_consume) consume_breaks_effects(cs, addr, client_key);
    // A harvest ends only when retail's ActivePredicate fails
    // (PlayerInteractionDef.json, CancelChannelIfActivePredicateEverFails;
    // harvest_ended_by_ability). DefaultGroup does, unless General_Sprint is
    // the ability just admitted or still held. EmoteGroup does, sprint or not.
    // A song, a story, a movement action, a sprint and an ability with no
    // montage do not. A potion, food and a mount are DefaultGroup and come
    // through here, so they do. The groups are keyed by the trigger's id, not
    // the definition: Summon_Mount is triggered with no definition
    // (handle_ability_trigger) and would otherwise not match. A satchel or a
    // certificate never reaches this function. Fishing keeps its own rule. A
    // blow already ends a harvest, which is how hard crowd control arrives; a
    // hunting catch, which a blow does not end, is ended by the crowd control
    // itself on the combat pass (interrupt_gathering_if_broken). A
    // catalog that did not load keeps the older rule: any admitted ability.
    const auto* held = cs.holding.ability_id ? ability_catalog().find(cs.holding.ability_id) : nullptr;
    const bool using_sprint = (definition && definition->name == "General_Sprint") ||
                              (held && held->name == "General_Sprint");
    const auto& groups = montage_groups();
    const auto flags = trigger ? groups.flags(trigger->ability_id)
                               : aoc::abilities::AbilityMontageGroupCatalog::Flags{};
    if (!groups.ok() || aoc::world::harvest_ended_by_ability(flags.default_group, flags.emote_group, using_sprint))
        interrupt_gathering(cs, addr, client_key, "used an ability");
    // The Destinies' ability tasks: this use, with the record's tags and whether the caster is in combat (IsInCombat: creature hate or a recent PvP blow).
    if (definition) destinies_.on_event(client_key, aoc::destinies::event::ability(trigger->ability_id, destiny_relay_.ability_tags(*definition), player_in_combat(client_key)));
    // Blood Fusion's montage-less press is consumed alongside a running use,
    // after the same requirements, payment and reactions as an ordinary press.
    // Never begin_animation/take_trigger: release_cast and the spin's pending
    // notifies still belong to its original instance, including instance zero.
    if (instant_blood_fusion) {
        replicate_cooldown(cs, addr, client_key, *state, trigger->ability_id);
        if (!cs.held_cooldown_cuts.empty()) apply_held_cooldown_cuts(cs, client_key, trigger->ability_id);
        dispatch_instant_blood_fusion(cs, addr, client_key, *state, *trigger);
        cs.use_paid.clear();
        cs.use_put_on.clear();
        cs.use_renewed = false;
        cs.use_reacted = false;
        return;
    }
    if (instant_flash_cure) {
        replicate_cooldown(cs, addr, client_key, *state, trigger->ability_id);
        if (!cs.held_cooldown_cuts.empty()) apply_held_cooldown_cuts(cs, client_key, trigger->ability_id);
        dispatch_instant_flash_cure(cs, addr, client_key, *state, *trigger);
        cs.use_paid.clear();
        cs.use_put_on.clear();
        cs.use_renewed = false;
        cs.use_reacted = false;
        return;
    }
    if (simultaneous_sprint) {
        dispatch_simultaneous_sprint(cs, addr, client_key, *state, *definition, *trigger);
        cs.use_paid.clear();
        cs.use_put_on.clear();
        cs.use_renewed = false;
        cs.use_reacted = false;
        return;
    }
    if (concurrent_emote) {
        dispatch_concurrent_emote_use(cs, addr, client_key, *state, *definition, *trigger);
        cs.use_paid.clear();
        cs.use_put_on.clear();
        cs.use_renewed = false;
        cs.use_reacted = false;
        return;
    }
    if (instant_choice_off_slot) {
        replicate_cooldown(cs, addr, client_key, *state, trigger->ability_id);
        if (!cs.held_cooldown_cuts.empty()) apply_held_cooldown_cuts(cs, client_key, trigger->ability_id);
        if (cs.ability_sync && !cs.bot) {
            aoc::protocol::emit::ActiveAbility item;
            item.ability_id = trigger->ability_id;
            item.server_instance_id = ++cs.ability_item_id;
            item.instigator = pawn_reference(client_key);
            item.animation_counter = ++cs.animation_counter;
            try {
                const auto block = aoc::protocol::emit::ActiveAbilityCodec::active_ability(
                    ability_component_guid(client_key), ++cs.ability_array_key, item.server_instance_id, item);
                if (send_reliable_blocks(cs, addr, client_key, kPawnChannel, block))
                    cs.active_ability_items[trigger->ability_id] = item.server_instance_id;
            } catch (const std::exception& ex) {
                spdlog::warn("[Combat] Instant choice confirmation for {} not built: {}", client_key, ex.what());
            }
        } else if (cs.ability_sync && cs.bot) {
            cs.active_ability_items[trigger->ability_id] = ++cs.ability_item_id;
        }
        cs.current_use.admitted = true;
        const auto off_slot_now = std::chrono::steady_clock::now();
        // Montage-choice off-slot abilities (e.g. Tank_IronAura) select their hits via resolved_montage_choice;
        // press-time apply_ability_effects would misfire the alternate branch's hits (e.g. Tank_IronAura_Dispel, #1553).
        replicate_stealth(cs, addr, client_key);
        if (const bool keep_firing = !cs.toggle_switched_off; keep_firing) {
            const uint64_t self_actor = character_actor(client_key);
            const uint64_t target_actor = resolved_unit_recipient ? resolved_unit_recipient->actor : self_actor;
            const bool on_self_actor = target_actor == self_actor;
            bool spawns = false;
            for (const int key : resolved_montage_choice.choice->hit_keys) {
                const uint64_t hit_id = aoc::abilities::hit_record_id_for(definition->id, key, ability_hits());
                if (!hit_id) continue;
                if (const auto* hit_rec = effect_records().hit_by_id(hit_id))
                    spawns = spawns || !lingering_catalog().spawned_by(hit_rec->name).empty();
                ClientState::PendingHit hit{off_slot_now, target_actor,
                    trigger->ability_id, 0, 0, 1, key, 0, false};
                hit.instance = trigger->client_instance_id;
                hit.animation = trigger->animation_index;
                hit.on_self = true;
                hit.helped = !on_self_actor;
                hit.admitted_instant = true;
                hit.extra_hit = hit_id;
                if (!on_self_actor)
                    if (const auto gen = companion_effect_generation(target_actor)) hit.pet_generation = gen;
                land_hit(cs, addr, client_key, *state, hit);
            }
            if (spawns) leave_lingering_zones(cs, client_key, *state, definition, *trigger, resolved_montage_choice.choice, off_slot_now);
        }
        end_ability(cs, addr, client_key, trigger->ability_id);
        send_client_end_ability(cs, addr, client_key, trigger->client_instance_id);
        cs.refusals.clear();
        cs.use_paid.clear();
        cs.use_put_on.clear();
        cs.use_renewed = false;
        cs.use_reacted = false;
        return;
    }
    // Divine Infusion: no montage of its own, and one hit whose whole work
    // is to complete the cast already running (`modify_running_cast`,
    // game_server_abilities.inl). Nothing below is its: it takes no
    // animation and no `last_trigger_*` slot, supersedes nothing and is never
    // confirmed -- retail gives it no item of its own, and the cast it
    // struck carries the news. Through the rest of this it would have
    // queued behind that cast and ended it as superseded (bug #6).
    if (modifies_cast) {
        modify_running_cast(cs, addr, client_key, *state, *definition, *trigger);
        // It has no montage, so retail consumes it at its trigger, and it
        // leaves no receipt (`remember_use` is never reached): a roll that
        // later cancels the cast it struck gives back that cast's price
        // alone, never Divine Infusion's, and finds the cast consumed once
        // its moved consumption has passed (`move_running_cast`). What its
        // press paid and moved is not kept for the next one either (the next
        // press clears it before it pays in any case).
        cs.use_paid.clear();
        cs.use_put_on.clear();
        cs.use_renewed = false;
        cs.use_reacted = false;
        return;
    }
    // The Saga's notes choose its montage before the animation gate and
    // timing line read the step (abilities/saga_variant.h).
    if (definition && definition->name == "Bard_Saga")
        trigger->animation_index = saga_step(cs, client_key, *state, *definition, trigger->animation_index);
    // Cleric_Judgment splits an enemy-damage step from a friend-heal step.
    // The client sends the montage; a hostile selection takes the damage
    // step and anything else takes the heal (the selected friend, or the
    // caster). Smite's two steps both damage, so its index is left alone.
    if (definition && definition->class_name == "Cleric") {
        if (const auto* record = timing_catalog().find(definition->name)) {
            const auto& rows = damage_catalog().own_hits(definition->id);
            std::vector<std::vector<aoc::abilities::DispositionHit>> steps;
            steps.reserve(record->steps.size());
            for (const auto& step : record->steps) {
                std::vector<aoc::abilities::DispositionHit> disposition;
                for (const auto& event : step.hits) {
                    aoc::abilities::DispositionHit hit;
                    for (const auto& row : rows) {
                        if (row.key != event.key) continue;
                        hit.damages_enemy = row.damages() && (row.targets & aoc::abilities::HitRow::kEnemy);
                        hit.heals_ally = row.heals_health() && (row.targets & aoc::abilities::HitRow::kAlly);
                        break;
                    }
                    disposition.push_back(hit);
                }
                steps.push_back(std::move(disposition));
            }
            // An enemy is a creature the caster may harm, or a player or pet it
            // may: `selects_enemy` knows creatures only, and a Judgment on a
            // flagged player played Judgment_Friend.
            const bool enemy = selects_enemy(cs) || selected_hostile_player(cs, client_key).has_value()
                || hostile_companion(cs, client_key, cs.harm_target().ObjectId).has_value();
            if (const auto want = aoc::abilities::step_for_disposition(steps, trigger->animation_index, enemy))
                trigger->animation_index = *want;
        }
    }
    if (definition) {
        if (!freeze_admitted_use(cs, *definition, trigger->client_instance_id, resolved_montage_choice,
                             resolved_unit_recipient ? &*resolved_unit_recipient : nullptr)) return;
    } else cs.pending_use_choice.reset();
    // A new SongGroup press replaces its previous prediction, while the
    // continuing Self effect is decided by the selected instrument/Off step.
    if (definition && definition->shared_cooldown_tag == "Bard_Music")
        finish_music_use(cs, addr, client_key, true);
    if (!begin_animation(cs, *state, client_key, trigger->ability_id,
                         trigger->animation_index)) return;
    if (telemetry_.on(aoc::telemetry::Family::Actions)) telemetry_ability(cs, trigger->ability_id, trigger->client_instance_id, 0);
    // The character is busy with this until `animation_free_at`, and the
    // client will not repeat a held trigger while that plays. A hold
    // outlives it rather than lapsing into the gap.
    cs.holding = aoc::abilities::busy_until(
        cs.holding, cs.animation_free_at + aoc::abilities::kHoldGrace);
    // A capped hold's own press is over when its animation is, counted
    // from where the use really began: one queued behind a swing starts
    // late, and its cap from the trigger's arrival ended the live
    // Whirlwind at instance 14 while the client still spun
    // (net/connection/predicted_use_end.h).
    aoc::net::anchor_hold_cap(cs, trigger->ability_id);
    if (definition && definition->name == "Tank_Charge" && definition->max_hold_seconds > 0
        && definition->cancel_hold_branch_key) {
        cs.hold_cap = cs.ability_start + std::chrono::duration_cast<std::chrono::steady_clock::duration>(
            std::chrono::duration<double>(definition->max_hold_seconds));
        cs.holding = {definition->id, cs.hold_cap};
    }
    cap_hold(cs);
    prune_hit_tallies(cs);
    cs.hit_tallies.try_emplace({trigger->ability_id, trigger->client_instance_id});
    cs.sweep_clock.restart(trigger->ability_id);
    // Where it was aimed, said out loud. A ground-placed ability carries
    // an FTransform and the confirmation has to echo it back; whether one
    // arrived was visible nowhere, so "no animation played" and "no aim
    // point came" could not be told apart without decoding the payload by
    // hand afterwards.
    spdlog::info("[Combat] {} uses {} ({:#x}), record at payload bit {}, instance {}, "
                 "animation {}, aim {}", state->identity.name,
                 definition ? definition->name : std::string("an unnamed record"),
                 trigger->ability_id, trigger->guid_offset, trigger->client_instance_id,
                 trigger->animation_index,
                 trigger->has_location
                     ? fmt::format("({:.1f},{:.1f},{:.1f})", trigger->x, trigger->y, trigger->z)
                     : std::string("none"));
    cs.refusals.clear();
    if (definition) {
        if (const auto* timing = timing_catalog().find(definition->name)) {
            const auto cast_end = cast_duration_for(definition, trigger->animation_index);
            const auto rate = montage_speed(client_key, definition, trigger->animation_index);
            // The window `charge_held_damage` charges over, only where it
            // would: a held ability none of whose damage records charges
            // (`General_Guard`, `General_Sprint`) has none to report.
            std::string charge_window;
            if (const auto span = timing->charge_span();
                span && definition->held && damage_catalog().charges(trigger->ability_id))
                charge_window = fmt::format(", charge window {:.2f}s..{:.2f}s",
                                            timing->at_wall(span->first, rate, 0.0),
                                            timing->at_wall(span->second, rate, 0.0));
            spdlog::info("[Timing] {} requested (instance {}), expected to finish casting in {:.3f}s{}",
                         definition->name, trigger->client_instance_id,
                         timing->at_wall(cast_end, rate, 0.0), charge_window);
        }
    }
    // A use still running when this one is admitted has no other way to
    // end. The gate frees the character at `animation_free_at`, well
    // before the montage's own end `expire_active_ability` now waits for
    // on a record with a `length` (game_server_abilities.inl,
    // `AbilityTiming::ends_at_length`), so an unqueued trigger arriving
    // in that gap used to overwrite `last_trigger_*` and leave the use it
    // replaced sitting in `ReplicatedActiveAbilities` with its
    // `ClientEndAbility` never sent -- the thirty-second "stood in the
    // cast" defect again, now reachable from any two uses close enough
    // together and not only from a cooldown. A live hold is left alone;
    // it ends on its own lapse, above, not here. Whether the use is still
    // owed its end is `last_trigger_live`, not its id: a character's
    // first use is instance 0 (net/connection/predicted_use_end.h).
    // A fishing session is not ended by another use (retail Sprinted mid-session, Fishing Level up 39
    // pkt14972, and kept fishing); it ends itself (fishing.inl `end_fishing`).
    if (cs.last_trigger_ability && cs.last_trigger_live &&
        !(cs.music_use && cs.music_use->ability == cs.last_trigger_ability
            && cs.music_use->instance == cs.last_trigger_instance) &&
        !aoc::abilities::held_by(cs.holding, cs.last_trigger_ability) &&
        !(cs.last_trigger_ability == aoc::world::fishing::kEconomyFishingCast && fishing_owns_use(client_key))) {
        end_ability(cs, addr, client_key, cs.last_trigger_ability);
        if (const auto superseded = aoc::net::take_use_end(cs))
            send_client_end_ability(cs, addr, client_key, *superseded);
    }
    // An unreleased Concentrated Scatter Shot superseded by another ability was never released:
    // drop its awaiting fallback hits instead of freeing them onto the 3 s nominal clock.
    if (cs.last_trigger_live && !cs.cast_released
        && concentrated_scattershot(client_key, cs.last_trigger_ability)) {
        cs.pending_hits.erase(std::remove_if(cs.pending_hits.begin(), cs.pending_hits.end(), [&](const auto& hit) {
            return hit.ability_id == cs.last_trigger_ability
                && hit.instance == cs.last_trigger_instance && hit.awaits_branch;
        }), cs.pending_hits.end());
        if (cs.holding.ability_id == cs.last_trigger_ability) cs.holding = {};
        cs.cast_released = true;
    }
    // This trigger is about to take the single `last_trigger_*` slot
    // that `rebase_hits_on_branch` and `release_held_hits` resolve a
    // branch or a release by (`release_stranded_awaiting_hits`,
    // net/connection/pending_hit_release.h).
    aoc::net::release_stranded_awaiting_hits(cs.pending_hits, trigger->client_instance_id);
    aoc::net::take_trigger(cs, trigger->ability_id, trigger->client_instance_id);
    capture_pvp_attack_intent(cs, trigger->ability_id);
    pvp_use_started = true;
    cs.last_trigger_animation = trigger->animation_index;
    cs.last_trigger_has_location = trigger->has_location;
    cs.last_trigger_x = trigger->x;
    cs.last_trigger_y = trigger->y;
    cs.last_trigger_z = trigger->z;
    cs.cast_released = false;
    cs.last_trigger_at = handling_time(std::chrono::steady_clock::now());   // the arrival of the datagram, like the movement judge's clock (judge_movement)
    // AFK fishing confirms and drives its own use (fishing.inl, docs/fishing.md): CastDuration 0 as
    // retail sends it, its own loop, its own end -- none of the ability path below.
    if (trigger->ability_id == aoc::world::fishing::kEconomyFishingCast) {
        start_fishing(cs, addr, client_key, *state, *trigger);
        return;
    }
    // When this use looses its first projectile (`GetLastProjectileFireTime`,
    // Ranger_Dash after an arrow) is develop's AbilityHistory's now
    // (19d7d54e, `ability_history.confirm` below); playtest's own
    // `last_projectile_fire` went with the develop sync.
    confirm_ability(cs, addr, client_key, trigger->ability_id, trigger->animation_index);
    if (definition) start_contact_windows(cs, client_key, *definition, trigger->animation_index,
                                           trigger->client_instance_id);
    cs.volley_shots = 1;
    // Confirmed uses alone enter the history. Fire notifies count even
    // when the projectile misses or there is no selected target.
    cs.ability_history.confirm(trigger->ability_id, cs.ability_start, cs.animation_free_at,
        definition ? timing_catalog().find(definition->name) : nullptr, trigger->animation_index,
        montage_speed(client_key, definition, trigger->animation_index),
        definition ? cast_sections().resume_at(definition->name, trigger->animation_index) : 0.0,
        aoc::abilities::held_by(cs.holding, trigger->ability_id));
    // A drain starts with the use it belongs to, and charges nothing yet
    // (`price_of` let it through free): its first tick is 250 ms out.
    // Every other held ability has already paid, once, in `pay_for_use`.
    if (definition && aoc::abilities::drains(*definition))
        start_drain(cs, client_key, *state, *definition, trigger->client_instance_id);
    const auto charges = defers_effect_consumption(definition) ? 0
        : replicate_cooldown(cs, addr, client_key, *state, trigger->ability_id);
    if (!cs.held_cooldown_cuts.empty()) apply_held_cooldown_cuts(cs, client_key, trigger->ability_id);
    // Its receipt: what it paid and took, and where its montage consumes it,
    // for a cancel to give back (`remember_use`). An item's cast is the
    // item's, interrupted its own way (`interrupt_item_casts`).
    if (definition && !item_cast) {
        remember_use(cs, client_key, *definition, *trigger, charges);
        start_intercept_travel(cs, client_key, *definition, trigger->animation_index, trigger->client_instance_id);
    }
    {
        std::optional<double> cooldown;
        if (const auto owed = cs.cooldowns.find(cooldown_key(cs, trigger->ability_id)); owed != cs.cooldowns.end())
            cooldown = owed->second.seconds;
        cs.current_use.traced = true;
        spdlog::info("{}", aoc::net::use_line({state->identity.name, trigger->client_instance_id,
                                               ability_catalog().label(trigger->ability_id), std::nullopt, "",
                                               cs.current_use.cost, cooldown}));
        aoc::net::ActorEvent cast;
        cast.actor = state->identity.name;
        cast.kind = "cast";
        cast.ability = ability_catalog().label(trigger->ability_id);
        cast.use = static_cast<long long>(trigger->client_instance_id);
        events_.record(std::move(cast));
        aoc::net::CastFacts cast_facts;
        cast_facts.use = static_cast<long long>(trigger->client_instance_id);
        cast_facts.client_key = client_key;
        cast_facts.actor = state->identity.name;
        cast_facts.weapon = cs.weapon_skill_line;
        cast_facts.ability = ability_catalog().label(trigger->ability_id);
        cast_facts.combo_step = trigger->animation_index;
        if (definition && definition->name.rfind("WeaponCombo_", 0) == 0)
            if (const auto* timing = timing_catalog().find(definition->name);
                timing && aoc::abilities::combo_step(*timing, 0)) {
                const auto expectation = aoc::abilities::combo_expectation(
                    definition->id, *timing, ability_hits(), effect_records(), damage_catalog());
                cast_facts.chain_press = aoc::abilities::combo_press_of(*timing, trigger->animation_index);
                cast_facts.expect_finisher_press = expectation.finisher_press;
                cast_facts.expect_extended_press = expectation.extended_press;
            }
        cast_facts.cost = cs.current_use.cost;
        aoc::net::CombatLog::instance().emit(aoc::net::cast_event(cast_facts));
    }
    // An item's cast is the item's: one taken off the stack and what its
    // montage puts on the caster at its own times, through the effect
    // engine (consumables.inl) -- none of the ability path's effects at
    // the press, and no strike.
    if (item_cast) {
        use_item_cast(cs, addr, client_key, *state, *item_cast, trigger->animation_index);
        return;
    }
    apply_ability_effects(cs, addr, client_key, *state, trigger->ability_id, trigger->animation_index);
    // What the press put on and did to its caster goes on its receipt
    // (`remember_use` made it above), for a cancel to take off or to know
    // it cannot (`cancel_running_uses`).
    if (auto* receipt = aoc::abilities::receipt_of(cs.use_receipts, trigger->ability_id,
                                                   trigger->client_instance_id);
        receipt && receipt->instance == trigger->client_instance_id) {
        receipt->put_on = std::move(cs.use_put_on);
        receipt->renewed = cs.use_renewed;
        receipt->reacted = cs.use_reacted;
    }
    cs.use_put_on.clear();
    if (definition) play_music(cs, client_key, *state, *definition, trigger->animation_index);
    apply_combo_flags(cs, addr, client_key, *state, trigger->ability_id);
    spend_combo_flags(cs, addr, client_key, *state, trigger->ability_id);
    // Stealth goes on with its effect and comes off when another use
    // breaks it; either way at once rather than at the next heartbeat.
    replicate_stealth(cs, addr, client_key);
    // A pet command is an ability like any other up to here -- charged,
    // cooled down, confirmed -- and then it means something to the pet.
    handle_pet_command(cs, client_key, trigger->ability_id, true);
    handle_vessel_use(cs, client_key, trigger->ability_id);
    handle_pet_buff_use(cs, client_key, trigger->ability_id);
    // Dimensional Bolt pressed again inside its mark moves the pet and fires
    // no second bolt (world/dimensional_bolt.h).
    const bool bolt_recast = dimensional_bolt_recast(cs, client_key, trigger->ability_id, trigger->animation_index);
    handle_pet_ability_use(cs, client_key, trigger->ability_id, true);
    // So is General_DropCrate: its crate comes off the back when the
    // montage puts it down (crate_drop.inl).
    handle_crate_drop_use(cs, client_key, trigger->ability_id);
    if (handle_unstuck_use(cs, addr, client_key, trigger->ability_id)) return;
    if (definition)
        if (const auto* instant = instant_use_choice(client_key, *definition, trigger->client_instance_id)) {
            if (!cs.toggle_switched_off) strike_self(cs, client_key, *state, definition->id, trigger->animation_index);
            bool spawns = false;
            for (const auto key : instant->hit_keys)
                if (const auto* hit = effect_records().hit_by_id(
                        aoc::abilities::hit_record_id_for(definition->id, key, ability_hits())))
                    spawns = spawns || !lingering_catalog().spawned_by(hit->name).empty();
            if (spawns && !cs.toggle_switched_off)
                leave_lingering_zones(cs, client_key, *state, definition, *trigger);
            return;
        }
    // A projectile that flies where it was pointed takes the ability
    // over; everything else is still aimed at the selection. These three
    // remain alternatives to one another.
    // Except a pet's kit ability: the pet lands its hits, at their moments in
    // its own montage (`handle_pet_ability_use`). Struck here as well, the
    // Summoner's self-cast path landed Recreate's heal a second time
    // (round 24 log, 21:54:50 and 21:54:53).
    const bool pets_own = definition && definition->name.rfind("Summoner_Pet_", 0) == 0;
    [[maybe_unused]] const bool struck = pets_own || bolt_recast ||
        sweep_projectiles(cs, client_key, *state, trigger->ability_id,
                          trigger->animation_index)
        || strike_volume(cs, addr, client_key, *state, trigger->ability_id,
                         trigger->animation_index)
        || strike_active_target(cs, addr, client_key, *state, trigger->ability_id,
                                trigger->animation_index);
    // What the use does to the CASTER is not an alternative to any of
    // them. `Cleric_CommunalRestoration` sweeps every mob around it AND
    // heals the Cleric; while this was the else-branch of those three,
    // the sweep claimed the use and every Self hit was dropped, so the
    // heal had no path at all -- 25 caught, nobody healed. The same
    // silence swallowed the Fighter's Battle Cry.
    //
    // Nothing lands twice: `strike_self` queues only what
    // `self_landing` marks for Self and lands it on the caster, while
    // the other three land on NPCs alone (`land_hit` looks its target up
    // in `npc_combat`). Against `queue_self_extras` below it is keyed
    // apart: `strike_self` lands each impact's own key and skips one
    // that gates a recursion (`self_recursions`), and `self_extras`
    // takes only a notify's other keys.
    // Not a pet's kit ability's either: "Summoner casts Summoner_Pet_Mystic_
    // Recreate on themself" was this, the second heal (`pets_own`, above).
    if (!pets_own && !bolt_recast) {
        if (!cs.toggle_switched_off) {
            strike_self(cs, client_key, *state, trigger->ability_id, trigger->animation_index);
            // And what its notifies fire at the caster, whichever took the use.
            queue_self_extras(cs, client_key, trigger->ability_id, trigger->animation_index);
        }
    }
    // A cast whose own Self hit carries a progress modifier (Accelerative
    // Blink's, on four Mage casts) completes itself now its landings are
    // queued; Divine Infusion's, which has no montage, took its own path above.
    if (definition && !pets_own && !bolt_recast && !cs.toggle_switched_off)
        apply_cast_modifiers(cs, addr, client_key, *state, *definition);
    leave_lingering_zones(cs, client_key, *state, definition, *trigger);
    // A dismount is a use like any other up to here -- refused on
    // cooldown, confirmed, its 1.0 s charge started -- and then it is
    // what getting off a mount is: General_Dismount_Elevated in retail's
    // unmounting capture, answered by giving the character back and
    // leaving the mount standing (game_server_inventory.inl,
    // `dismount_mount`). With no mount out it stays the plain, empty use
    // it always was.
    // `dismount_mount` says so itself ("gets off ... : <why>"), once.
    if (is_dismount(trigger->ability_id) &&
        !boat_dismount(cs, client_key, definition ? definition->name : std::string("a dismount")) &&
        cs.active_mount)
        dismount_mount(cs, client_key, definition ? definition->name : std::string("a dismount"));
    // And off a trade wagon it drives: retail's client sends the trigger after its 471 has been answered, so
    // this usually finds the driver already down (CaravanService::dismount does nothing then).
    if (is_dismount(trigger->ability_id))
        caravans_.dismount(cs, client_key, definition ? definition->name : std::string("a dismount"));
}

// ---- The sink of CrateGround (features/commodity_crates/net/crate_ground.h) ----

bool GameServer::CrateGroundRelay::bags_are_memory_only(const std::string& char_id) {
    return server.bags_are_memory_only(char_id);
}

bool GameServer::CrateGroundRelay::nothing_committed(const std::exception& error) {
    return aoc::net::CharacterPersistence::nothing_committed(error);
}

bool GameServer::CrateGroundRelay::row_gone(const std::exception& error) {
    return dynamic_cast<const aoc::storage::pg::GroundCrateGone*>(&error) != nullptr;
}

void GameServer::CrateGroundRelay::resync_inventory(const std::string& char_id) {
    if (!server.postgres_inventory().resync_after_commit(char_id))
        throw aoc::storage::pg::DatabaseError("The crate's inventory transaction is still completing");
}

std::optional<aoc::net::GroundRow> GameServer::CrateGroundRelay::find_row(const std::string& instance_id) {
    auto row = server.ground_crate_store_.find(instance_id);
    if (!row) return std::nullopt;
    return aoc::net::CrateGround::from_row(std::move(*row));
}

void GameServer::CrateGroundRelay::remove_row(const std::string& instance_id, int64_t dropped_at) { server.ground_crate_store_.remove(instance_id, dropped_at); }

void GameServer::CrateGroundRelay::lay_row(aoc::storage::pg::Session& session, aoc::world::DroppedCrate& crate) {
    // The row and its clock are CrateGround's (to_row, row_seconds); the database's clock is the one that counts the seconds. The row's drop stays with the crate in memory: its expiry
    // deletes the row of this drop and no later one.
    crate.row_dropped_at = aoc::storage::pg::GroundCrateStore::insert(session, aoc::net::CrateGround::to_row(crate), aoc::net::CrateGround::row_seconds(crate, server.crate_drop_settings()));
}

std::vector<aoc::net::GroundRow> GameServer::CrateGroundRelay::load_rows() {
    std::vector<aoc::net::GroundRow> out;
    for (auto& row : server.ground_crate_store_.load()) out.push_back(aoc::net::CrateGround::from_row(std::move(row)));
    return out;
}

bool GameServer::CrateGroundRelay::stand(aoc::world::DroppedCrate crate) {
    // The block by the key rule a laid crate has (allocate_crate_block); the crate is added to the ground and seen by each connection from its next crate tick.
    const auto block = server.allocate_crate_block(crate.item.id);
    if (!block.block.is_valid()) return false;
    crate.actor = aoc::net::CargoActorEmitter::mint(block.block);
    crate.guid_key = block.key;
    const auto& added = server.dropped_crates_.add(std::move(crate));
    spdlog::info("[Trade] {} dropped by {} is back on the ground at {} (actor={:#x}, {:.0f} s left, {} crate(s) on the ground)", server.crate_label(added.item),
                 added.dropped_by_name, GameServer::crate_at(added), added.actor.ObjectId,
                 std::chrono::duration<double>(added.expires_at - std::chrono::steady_clock::now()).count(), server.dropped_crates_.size());
    return true;
}

#endif  // AOC_GS_IN(3)
// ---- region 4: note_refusal .. run_loop
#if AOC_GS_IN(4)

void GameServer::note_refusal(const std::string& client_key, const std::string& who, const std::string& ability,
                  aoc::abilities::Refusal why, const std::string& detail) {
    const auto sentence = aoc::abilities::refused_text(
        who, ability.empty() ? std::nullopt : std::optional<std::string>(ability), why);
    spdlog::info("[Timing] {}{}", sentence, detail.empty() ? std::string() : ", " + detail);
    auto* cs = clients_.find(client_key);
    if (cs) cs->current_use.traced = true;
    if (cs && telemetry_.on(aoc::telemetry::Family::Actions)) telemetry_ability(*cs, cs->current_use.ability, cs->current_use.use, 1 + static_cast<int64_t>(why));
    spdlog::info("{}", aoc::net::use_line({who, cs ? cs->current_use.use : 0,
                                           ability.empty() ? std::string("an ability") : ability, why,
                                           detail, "", std::nullopt}));
    aoc::net::RefuseFacts refuse;
    if (cs && cs->current_use.use) refuse.use = cs->current_use.use;
    refuse.client_key = client_key;
    refuse.who = who;
    if (cs) refuse.weapon = cs->weapon_skill_line;
    refuse.ability = ability;
    refuse.reason = aoc::abilities::reason_text(why);
    refuse.detail = detail;
    aoc::net::CombatLog::instance().emit(aoc::net::refuse_event(refuse));
}

void GameServer::retry_parked_trigger(ClientState& cs, const sockaddr_in& addr, const std::string& client_key) {
    const auto state = character_states_.snapshot(client_key);
    if (!state) return;
    const auto now = std::chrono::steady_clock::now();
    using Verdict = aoc::abilities::ParkedTrigger::Verdict;
    // A press parked before its cast's AnimCancel window opened does not sit
    // out the rest: retail's queued trigger is asked again on the tick
    // (protocol notes) and the window answers it -- both a
    // walk-out (`open_to_anim_cancel`) and an ending window (`cancelled_by`,
    // such as Bard_DanceCancel at 0.5 s, #1628).
    const auto* parked_def = cs.parked_trigger.ability() ? ability_catalog().find(*cs.parked_trigger.ability()) : nullptr;
    const bool parked_plays_montage = parked_def && timing_catalog().find(parked_def->name) != nullptr;
    if (aoc::net::anim_cancel_wakes_parked(
            cs, parked_def, now,
            [this](uint64_t ability) { return ability_catalog().find(ability); },
            [&](uint64_t ability) { return spared_from_cancel(cs, client_key, ability); },
            parked_plays_montage))
        cs.parked_trigger.cast_ended();
    auto retry = cs.parked_trigger.retry({cs.ability_start, cs.animation_free_at}, now, *state);
    if (retry.verdict == Verdict::Waiting) return;
    // The parked press is the use now: an undecodable block or a refused `!cast` since it was parked began another number, and the
    // refusal, miss and `[Ability]` lines it may still write read this one.
    cs.current_use.begin(retry.trigger->client_instance_id, retry.trigger->ability_id);
    const auto* definition = ability_catalog().find(retry.trigger->ability_id);
    switch (retry.verdict) {
    case Verdict::Dead:
        // Asked for what it says once per death, in the log, as the
        // handler's own corpse check says it; the caster is dead, so the
        // answer is known.
        refused_while_dead(cs, client_key, "use an ability");
        end_trigger_of_dead_caster(cs, addr, client_key, state->identity.name,
                                   retry.trigger->client_instance_id);
        return;
    case Verdict::Locked: {
        const auto breaks = effect_break_plan(client_key, *state, definition, now);
        if (const auto lock = lock_after_planned_breaks(*state, breaks, false, now)) {
            end_trigger_of_locked_caster(cs, addr, client_key, state->identity.name, definition, *retry.trigger,
                                         *lock, now);
            return;
        }
        break;
    }
    case Verdict::Run:
        break;
    case Verdict::Waiting:
        return;
    }
    const auto weapons = equipped_weapons_of(state->identity.id);
    run_admitted_trigger(cs, addr, client_key, state, definition, weapons.primary, weapons.ranged, retry.trigger);
}

void GameServer::hide_effect(ClientState& cs, const sockaddr_in& addr, const std::string& client_key,
                 uint64_t effect_id) {
    const auto shown = cs.shown_buffs.find(effect_id);
    if (shown == cs.shown_buffs.end()) return;
    end_shown_buff(cs, addr, client_key, shown->second.item);
    cs.shown_buffs.erase(shown);
}

void GameServer::end_shown_buff(ClientState& cs, const sockaddr_in& addr, const std::string& client_key,
                    uint32_t item, const std::string& name) {
    namespace emit = aoc::protocol::emit;
    remote_players_.effect_ended(clients_, cs.char_id, item, name);
    const uint32_t key = ++cs.effect_array_key;
    try {
        const auto block = emit::EffectInstanceCodec::effect_ended(
            allocate_player_block(client_key).base + kStatsComponentOffset, key, item);
        if (send_pawn_blocks(cs, addr, client_key, block))
            spdlog::info("[Combat] Buff entry {} taken off {} (key {})", item, client_key, key);
        else
            spdlog::warn("[Combat] Buff entry {} could not be taken off {}", item, client_key);
    } catch (const std::exception& ex) {
        spdlog::warn("[Combat] Buff removal for {} not built: {}", client_key, ex.what());
    }
}

bool GameServer::ability_effect_already_applies(uint64_t ability_id, uint64_t effect_id) {
    // An entry that moves a stat: develop's own answer (`press_puts_on`).
    if (aoc::abilities::press_puts_on(ability_effect_catalog(), ability_id, effect_id)) return true;
    // One that moves none goes on at the press as a flag too
    // (`apply_ability_effects`, playtest's rule kept by develop-sync)
    // wherever its end applies -- except entries marked `skip_at_press_reason`
    // in design/ability-effects.json (`skipped_at_the_press`) and step/own-key
    // gated Bard/Cleric entries such as Bard_Saga_Pantheon_Mana (#1314).
    const auto* effects = ability_effect_catalog().find(ability_id);
    if (!effects) return false;
    const auto* definition = ability_catalog().find(ability_id);
    const auto* timing = definition ? timing_catalog().find(definition->name) : nullptr;
    for (const auto& effect : effects->effects) {
        if (effect.id != effect_id || !effect.stat_modifiers.empty()) continue;
        if (aoc::abilities::skipped_at_the_press(effect))
            continue;
        if (timing && timing->montages_read && definition
            && (definition->class_name == "Bard" || definition->class_name == "Cleric")) {
            bool gated = false;
            const int steps = static_cast<int>(std::max<size_t>(1, timing->steps.size()));
            for (int step = 0; step < steps && !gated; ++step) {
                gated = aoc::abilities::press_entry_landed_by_own_key(
                    ability_id, *timing, step, effect.id, ability_hits(), effect_records(), damage_catalog(),
                    [this](const std::string& name) { return targeting_catalog().volumes_named(name) != nullptr; });
            }
            if (gated) continue;
        }
        const auto* record = aoc::abilities::own_record(effect_records(), effect);
        if (aoc::abilities::applies(aoc::abilities::effect_end(definition, effect, record,
                                                               temporary_health_stat_id())))
            return true;
    }
    return false;
}

void GameServer::apply_combo_flags(ClientState& cs, const sockaddr_in& addr, const std::string& client_key,
                       const aoc::world::CharacterSnapshot& state, uint64_t ability_id) {
    if (!combo_flags_) combo_flags_ = aoc::abilities::combo_flags(effect_records(), ability_catalog());
    const auto left = combo_flags_->find(ability_id);
    if (left == combo_flags_->end()) return;
    const auto actor = character_actor(client_key);
    const auto use = effects().use_of(state, 1.0f, true);
    const auto now = std::chrono::steady_clock::now();
    for (const auto& flag : left->second) {
        const auto gate = effects().number_of(flag.requirement, actor, now, flag.name, &use);
        if (!gate || !(*gate > 0)) {
            spdlog::debug("[Combat] {} not left on {}: its skill is not bought", flag.name,
                          state.identity.name);
            continue;
        }
        const auto* record = effect_records().find_by_id(flag.effect_id);
        aoc::world::Character::EffectRequest request;
        request.effect_id = flag.effect_id;
        request.ability_id = ability_id;
        request.name = flag.name;
        request.duration = flag.duration;
        request.infinite = flag.infinite;
        request.persists_through_death = record && record->persists_through_death;
        request.fallback_seconds = kDefaultEffectSeconds;
        request.flag = true;
        // The flags share an OverrideAlways effect group: the newest takes the
        // others off, so Double Strike repeats the last Stab, Lacerate or Thump.
        for (const auto& old : aoc::abilities::displaced_by(*combo_flags_, flag)) {
            if (!character_states_.has_effect(state.identity.id, old.effect_id)) continue;
            character_states_.remove_effect(state.identity.id, old.effect_id);
            hide_effect(cs, addr, client_key, old.effect_id);
            spdlog::info("[Combat] {} replaced by {} on {}", old.name, flag.name, state.identity.name);
        }
        if (!character_states_.apply_effect_request(state.identity.id, request)) continue;
        auto seconds = flag.infinite ? 0.0 : static_cast<double>(character_states_.evaluate_expression(
            state.identity.id, flag.duration, "duration of " + flag.name));
        if (!flag.infinite && !(seconds > 0)) seconds = kDefaultEffectSeconds;
        aoc::abilities::AbilityEffect shown;
        shown.id = flag.effect_id;
        shown.name = flag.name;
        shown.duration = flag.duration;
        show_effect(cs, addr, client_key, state, shown, seconds, flag.infinite);
        spdlog::info("[Combat] {} left on {} ({})", flag.name, state.identity.name,
                     flag.infinite ? std::string("until it is used") : fmt::format("{:.0f}s", seconds));
    }
}

void GameServer::spend_combo_flags(ClientState& cs, const sockaddr_in& addr, const std::string& client_key,
                       const aoc::world::CharacterSnapshot& state, uint64_t ability_id) {
    if (!combo_flags_) combo_flags_ = aoc::abilities::combo_flags(effect_records(), ability_catalog());
    for (const auto& flag : aoc::abilities::spent_by(*combo_flags_, ability_id)) {
        if (!character_states_.has_effect(state.identity.id, flag.effect_id)) continue;
        character_states_.remove_effect(state.identity.id, flag.effect_id);
        hide_effect(cs, addr, client_key, flag.effect_id);
        spdlog::info("[Combat] {} spent by {}", flag.name, state.identity.name);
    }
}

bool GameServer::talent_allows(const aoc::world::CharacterSnapshot& state, const std::string& client_key,
                   uint64_t ability_id, uint64_t effect_id, const std::string& effect_name) {
    const auto use = effects().use_of(state, 1.0f, true);
    const auto actor = character_actor(client_key);
    const auto now = std::chrono::steady_clock::now();
    if (const auto* record = effect_records().find_by_id(effect_id);
        record && record->requirement.find("GetSkillPurchased") != std::string::npos &&
        !effects().passes(record->requirement, actor, now, record->name, &use)) {
        spdlog::info("[Combat] {} stays off {}: it needs a talent not bought", effect_name,
                     state.identity.name);
        return false;
    }
    std::vector<uint64_t> own_hits;
    const auto add = [&](uint64_t hit_id) {
        if (hit_id && std::find(own_hits.begin(), own_hits.end(), hit_id) == own_hits.end())
            own_hits.push_back(hit_id);
    };
    if (const auto* keys = ability_hits().find(ability_id)) {
        for (const auto& [key, hit_id] : keys->hits) add(hit_id);
        for (const auto& [key, projectile] : keys->projectiles)
            if (const auto* landed = ability_hits().projectile_hits(projectile))
                for (const auto hit_id : *landed) add(hit_id);
    }
    for (const auto& row : damage_catalog().own_hits(ability_id)) add(row.hit_id);
    for (const auto hit_id : own_hits) {
        const auto* hit = effect_records().hit_by_id(hit_id);
        if (!hit || hit->requirement.find("GetSkillPurchased") == std::string::npos) continue;
        const bool carries = std::any_of(hit->effects.begin(), hit->effects.end(),
                                         [&](const auto& applied) { return applied.effect_id == effect_id; });
        if (!carries) continue;
        if (effects().passes(hit->requirement, actor, now, hit->name, &use)) return true;
        spdlog::info("[Combat] {} stays off {}: {} needs a talent not bought", effect_name,
                     state.identity.name, hit->name);
        return false;
    }
    return true;
}

void GameServer::play_music(ClientState& cs, const std::string& client_key, const aoc::world::CharacterSnapshot& state,
                const aoc::abilities::AbilityDefinition& definition, int32_t animation_index) {
    if (definition.shared_cooldown_tag != "Bard_Music") return;
    const auto* timing = timing_catalog().find(definition.name);
    const auto* list = ability_effect_catalog().find(definition.id);
    if (!timing || !list || !timing->montages_read || timing->steps.empty()) return;
    const auto index = animation_index > 0 && static_cast<size_t>(animation_index) < timing->steps.size()
        ? static_cast<size_t>(animation_index) : 0;
    const auto actor = character_actor(client_key);
    const auto sustained = aoc::abilities::sustained_by_step(*list, timing->steps[index], effect_records());
    const auto press = aoc::abilities::music_press(cs.music_ability, definition.id, !sustained.empty());
    if (!sustained.empty()) {
        cs.music_use = ClientState::MusicUse{definition.id, cs.last_trigger_instance, cs.ability_start};
        // Its recovery gate is short, but the SongGroup montage loops until
        // its own end. Keep its cancellation/field receipt across weaving.
        if (auto* receipt = aoc::abilities::receipt_of(cs.use_receipts, definition.id, cs.last_trigger_instance))
            receipt->cleanup_at = std::chrono::steady_clock::time_point::max();
    }
    if (press == aoc::abilities::MusicPress::PlaysOn) {
        spdlog::info("[Combat] {} plays {} on ({})", state.identity.name, definition.name,
                     timing->steps[index].montage);
        return;
    }
    for (const auto id : cs.music_effects) effects().revoke(actor, id);
    if (cs.music_ability)
        spdlog::info("[Combat] {}'s music stops", state.identity.name);
    cs.music_ability = 0;
    cs.music_effects.clear();
    if (press == aoc::abilities::MusicPress::Stops) return;
    for (const auto id : sustained)
        if (effects().grant(client_key, actor, id)) cs.music_effects.push_back(id);
    if (cs.music_effects.empty()) return;
    cs.music_ability = definition.id;
    spdlog::info("[Combat] {} plays {} ({})", state.identity.name, definition.name, timing->steps[index].montage);
}

int32_t GameServer::saga_step(ClientState& cs, const std::string& client_key, const aoc::world::CharacterSnapshot& state,
                  const aoc::abilities::AbilityDefinition& definition, int32_t client_index) {
    const auto* timing = timing_catalog().find(definition.name);
    if (!timing) return client_index;
    const auto actor = character_actor(client_key);
    const auto use = effects().use_of(state, 1.0f, true);
    const auto now = std::chrono::steady_clock::now();
    const auto choices = aoc::abilities::saga_choices_of(
        catalogs_.montage_choices(config_.design_directory), definition.name, definition.id);
    const auto* variant = aoc::abilities::select_saga_choice(choices, [&](const aoc::abilities::SagaChoice& one) {
        const auto value = effects().number_of(one.expression, actor, now, definition.name + " montage choice", &use);
        return value && *value > 0;
    });
    cs.saga_story.clear();
    if (!variant) {
        spdlog::info("[Combat] {} casts {} with no story its notes spell; the client's montage {} plays",
                     state.identity.name, definition.name, client_index);
        return client_index;
    }
    const int step = aoc::abilities::saga_step_of(*timing, variant->montage);
    if (step < 0) return client_index;
    std::string label = variant->montage;
    if (variant->formula_id) {
        ensure_stat_design();
        if (stat_design_)
            if (const auto* formula = stat_design_->formula(variant->formula_id)) label = formula->name;
    }
    // "Bard_Saga_Creation" -> "Creation", for the `[Saga]` lines.
    const auto sep = label.rfind('_');
    cs.saga_story = sep == std::string::npos ? label : label.substr(sep + 1);
    spdlog::info("[Combat] {} tells {} ({}) from the notes held{}", state.identity.name, label,
                 variant->montage,
                 step == client_index ? "" : fmt::format(", not the client's montage {}", client_index));
    return step;
}

void GameServer::apply_ability_effects(ClientState& cs, const sockaddr_in& addr, const std::string& client_key,
                           const aoc::world::CharacterSnapshot& state, uint64_t ability_id,
                           int32_t animation_index) {
    namespace abilities = aoc::abilities;
    // Named ability_effects, not effects: this function also calls the
    // EffectEngine member effects() below (Rogue_Stealth's Advantage
    // grant), and a local named effects would hide it for the rest of
    // this scope.
    // Aimed at the pet: what it puts on goes there (`handle_pet_buff_use`),
    // never on the Summoner (Summoner pass round 15, Reconstruct). A pet-bar
    // press (Summoner_Pet_Guardian_Guard_Toggle and the like) is the pet's
    // own ability: its self effect belongs on the pet, which
    // `handle_pet_ability_use` -> `put_pet_kit_effects` already puts on and
    // tracks (`ActivePet::kit_effects`). Without this, Guard_Toggle's
    // Summoner_Pet_Guardian_Guard_Effect_v2 (Mitigation 0.6) landed on the
    // Summoner instead of the Guardian (round 24, log L88684).
    const auto* definition = ability_catalog().find(ability_id);
    if (aoc::world::aimed_at_pet(ability_id) ||
        (definition && definition->name.rfind("Summoner_Pet_", 0) == 0))
        return;
    // An admitted instant choice executes only its selected HitKeys.
    // EffectsIds is their lookup table, not a list of press-time grants:
    // Iron Aura's cancel marker must not land on its first activation.
    if (definition && instant_use_choice(client_key, *definition, cs.last_trigger_instance)) return;
    // Bard Melodies (`Bard_Music`) are owned end-to-end by `play_music` -> EffectEngine
    // (`_Self` ticks -> `_Self_Recurse_AoE` -> `_Buff`), so the press path must not put a
    // second ActiveEffect/ShownBuff copy on the Bard or re-apply on Off montages (#1506).
    if (definition && definition->shared_cooldown_tag == "Bard_Music") return;
    const auto* ability_effects = ability_effect_catalog().find(ability_id);
    if (!ability_effects) return;
    const bool toggles = definition && definition->toggle();
    // Which `EffectsIds` keys this ability's own montages ever fire, over
    // every step -- null where the montages were never read at all, which
    // `nothing_puts_it_on` takes as no opinion rather than as a yes.
    const auto* timing = definition ? timing_catalog().find(definition->name) : nullptr;
    // A fresh press of a held ability is a new hold. Whatever the last
    // one put on is over by now -- the tick would say so a frame later --
    // and this hold's effects are about to be recorded in its place.
    // Not a running drain's: Sprint's speed stays through a Blink, and
    // Guard's mitigation through a Lightning Strike, until their own
    // drains end (`end_drain`).
    if (definition && definition->held)
        for (const auto ended : cs.held_effects.ended_by_press(
                 ability_id, [&](uint64_t held) { return cs.drains.find(held) != nullptr; }))
            take_off_held_effects(cs, addr, client_key, ended, "a fresh press of a held ability");
    if (definition && start_held_effect_windows(cs, addr, client_key, state, *definition, animation_index)) return;
    const auto shield = temporary_health_stat_id();
    // The field this ability stands up, if it stands one up -- the first,
    // as `leave_lingering_zones` does.
    const auto zones = definition ? lingering_catalog().left_by(definition->name)
                                  : std::vector<const abilities::LingeringZone*>{};
    const auto* field = zones.empty() ? nullptr : zones.front();
    // What this use's own Self hits will have the engine put on the
    // caster (`self_landing_effects`, game_server_combat.inl).
    const auto landed_on_self = definition ? self_landing_effects(client_key, *definition, animation_index)
                                           : std::set<uint64_t>{};
    // Of those, a Fighter Form's own effect: the engine's entry is the only
    // one it has, and the toggle below switches that one off
    // (`abilities::engine_held_toggle_ids`).
    const auto engine_held = abilities::engine_held_toggle_ids(*ability_effects, definition, landed_on_self);
    // What this press puts on its caster, and why the rest does not go
    // on -- one walk (`abilities::press_effects`), the same one
    // `GameServer::may_use` reads through `toggle_own_effect_ids`; the
    // toggle below reads its ids off this list. On top of develop's walk,
    // playtest's own rules (develop-sync, decision D4): a talent's gate
    // (`talent_allows`), the Hunts' landing toggle (`landing_toggles`) and
    // an entry that moves no stat held as a flag.
    struct GoingOn {
        const abilities::AbilityEffect* effect;
        abilities::EffectEnd end;
        const abilities::EffectRecord* record;
    };
    std::vector<GoingOn> going_on;
    for (const auto& entry : abilities::press_effects(*ability_effects, definition, timing,
                                                      effect_records(), shield, field)) {
        const auto& effect = *entry.effect;
        if (!talent_allows(state, client_key, ability_id, effect.id, effect.name)) continue;
        // Not an effect the landing switches on and off itself. The
        // Hunts' landing (`Ranger_HuntOfTheRaven_Apply`) puts the Hunt on
        // and takes the other two off, and the ability owns a hit that
        // only takes them off; `toggle_off_hit` lands that one whenever
        // the landing's effects already stand. Putting the Hunt on here,
        // at the use, meant it already stood when the landing came, so
        // the first press switched it straight back off -- "A toggle is
        // switched off: Ranger_Hunts_Remove lands instead of
        // Ranger_HuntOfTheRaven_Apply", every time, for Bear, Raven and
        // Tiger alike. Left to the landing, a press turns it on or off
        // against what stood before it. Exactly the three Hunts have this
        // shape; Elemental Empowerment and Defiant Light, which also own
        // an off switch, put their effects on through hits that take
        // nothing off, and are untouched. They never reach the toggle's
        // own switch-off below either, so the effect comes off once, by
        // the landing.
        if (landing_toggles(ability_id, effect.name)) continue;
        // Nor one the data lands on the pet alone (abilities/pet_landings.h):
        // Bond's `Summoner_Bond_Pet` and Amplify's `Summoner_Amplify` went on
        // the Summoner too (full tests 1 and 3, 2026-10-11); the pet gets
        // them in `handle_pet_buff_use`.
        if (abilities::only_the_pet_gets(ability_id, effect.id, ability_hits(), effect_records())) {
            spdlog::info("[Combat] {} of {} is not put on {}: its data lands it on the pet", effect.name,
                         ability_effects->name, state.identity.name);
            continue;
        }
        if (!entry.skip) {
            // A buff one of the ability's other montages puts on through
            // its own hit key: the Saga's BoundingHero is the Hero
            // story's, not every Saga's (abilities/notify_hits.h).
            if (timing && timing->montages_read
                && abilities::press_entry_belongs_to_another_step(ability_id, *timing, animation_index,
                                                                  effect.id, ability_hits(), effect_records())) {
                spdlog::debug("[Combat] {} of {} is not put on {}: another of its montages puts it on",
                              effect.name, ability_effects->name, state.identity.name);
                continue;
            }
            // One of this montage's own keys lands it on the caster (the
            // dance's or Communal Restoration / Wings of Salvation shield,
            // abilities/notify_hits.h).
            if (timing && timing->montages_read && definition
                && (definition->class_name == "Bard" || definition->class_name == "Cleric")
                && abilities::press_entry_landed_by_own_key(
                       ability_id, *timing, animation_index, effect.id, ability_hits(), effect_records(),
                       damage_catalog(), [this](const std::string& name) {
                           return targeting_catalog().volumes_named(name) != nullptr;
                       })) {
                spdlog::info("[Combat] {} of {} is not put on {} at the press: its own key lands it",
                             effect.name, ability_effects->name, state.identity.name);
                continue;
            }
            going_on.push_back({&effect, entry.end, entry.record});
            continue;
        }
        // Said once at info and then quietly: a weapon combo whose list
        // carries a debuff would otherwise say so on every swing.
        const auto said_once = [&] {
            return excluded_effects_reported_.insert(effect.id).second ? spdlog::level::info
                                                                      : spdlog::level::debug;
        };
        // An effect that moves no stat still does plenty by standing:
        // `GetEffectCount` counts it, a reaction hangs off it, a hit's
        // requirement asks for it. Skipping those was dropping 426 of
        // the 882 rows in ability-effects.json -- 195 abilities whose
        // every effect went nowhere, and 74 of the dropped effects carry
        // reactions of their own. It goes on as a flag
        // (`EffectRequest::flag`, below), under the same rules develop's
        // walk gives an entry that moves one -- which it stops asking at
        // `NoModifier`, so they are asked here (playtest's rule, kept by
        // the merges of develop on 2026-09-27 and develop-sync).
        if (*entry.skip == abilities::PressSkip::NoModifier) {
            if (timing && timing->montages_read
                && abilities::press_entry_belongs_to_another_step(ability_id, *timing, animation_index,
                                                                  effect.id, ability_hits(), effect_records())) {
                spdlog::debug("[Combat] {} of {} is not put on {}: another of its montages puts it on",
                              effect.name, ability_effects->name, state.identity.name);
                continue;
            }
            if (timing && timing->montages_read && definition
                && (definition->class_name == "Bard" || definition->class_name == "Cleric")
                && abilities::press_entry_landed_by_own_key(
                       ability_id, *timing, animation_index, effect.id, ability_hits(), effect_records(),
                       damage_catalog(), [this](const std::string& name) {
                           return targeting_catalog().volumes_named(name) != nullptr;
                       })) {
                spdlog::info("[Combat] {} of {} is not put on {} at the press: its own key lands it",
                             effect.name, ability_effects->name, state.identity.name);
                continue;
            }
            if (const auto* instead = abilities::skipped_at_the_press(effect)) {
                spdlog::log(said_once(), "[Combat] {} of {} is not put on {} at the cast: {}", effect.name,
                            ability_effects->name, state.identity.name, instead);
                continue;
            }
            if (abilities::nothing_puts_it_on(timing, effect, effect_records())) {
                spdlog::log(said_once(), "[Combat] {} of {} is not put on {}: nothing in the game puts it on",
                            effect.name, ability_effects->name, state.identity.name);
                continue;
            }
            // An entry that moves no stat and that this use's own Self
            // hit puts on the caster through the engine anyway
            // (`strike_self`) is the engine's to put on: held here as
            // well, as a flag, it was a second entry on a second clock --
            // two icons for one Form, one Poison, one Soothing Glow, and a
            // toggle's second press took off only this copy (merge of
            // develop, 2026-09-27; develop skipped every stat-less entry
            // here, playtest held them all, and this keeps playtest's
            // flag only where no hit of the ability's own lands it).
            if (landed_on_self.count(effect.id)) {
                spdlog::log(said_once(), "[Combat] {} of {} is not put on {} at the cast: its own hit on the "
                            "caster puts it on", effect.name, ability_effects->name, state.identity.name);
                continue;
            }
            // By name, and by id where the name misses: the 2H combos'
            // snare and `Bard_Saga_Pantheon` are listed under names their
            // records do not have (`abilities::own_record`).
            const auto* record = abilities::own_record(effect_records(), effect);
            const auto end = abilities::effect_end(definition, effect, record, shield);
            if (abilities::applies(end) && field && field->puts_on_owner(effect.id)) {
                spdlog::log(said_once(), "[Combat] {} of {} is not put on {} at the cast: {} puts it on its "
                            "caster standing in it", effect.name, ability_effects->name, state.identity.name,
                            field->name);
                continue;
            }
            if (abilities::applies(end)) {
                going_on.push_back({&effect, end, record});
                continue;
            }
            // Rogue_Rope's Fall_Damage_Immune never runs out in its record and nothing exported takes it off, so it
            // is not put on as an effect. What it does is the FallDamage formula's own test, so it is held on the
            // connection until the next landing, which spends it, or kFallDamageImmuneHoldSeconds (docs/fall-damage.md
            // A6): `land_fall` puts it on that landing's sheet.
            if (effect.id == aoc::world::kFallDamageImmuneEffect) {
                cs.fall_immune_until = std::chrono::steady_clock::now() +
                                       std::chrono::milliseconds(static_cast<int64_t>(
                                           aoc::world::kFallDamageImmuneHoldSeconds * 1000.0));
                spdlog::info("[Fall] {} of {} stands on {} until their next landing (at most {:.0f} s): its record "
                             "never runs out", effect.name, ability_effects->name, state.identity.name,
                             aoc::world::kFallDamageImmuneHoldSeconds);
                continue;
            }
            spdlog::log(said_once(), "[Combat] {} of {} is not put on {}: it {}", effect.name,
                        ability_effects->name, state.identity.name, abilities::describe(end));
            continue;
        }
        const auto level = said_once();
        switch (*entry.skip) {
        // Rogue_Advantage is not a montage grant. No rogue montage carries
        // an Effect notify naming it -- 13 scanned, only Rogue_Stealth's
        // own key 3 (Stealth_Interrupt) is ever notified
        // (design generator --exports; round 3
        // scratchpad/stab-advantage-refute/effect_notify_scan.out) -- and of
        // the abilities that list it here (Doublestrike, Kick, Lacerate,
        // Sap, Shadowstep, SleepDart, Stab, Stealth, Throw, Thump,
        // UmbralCloak; design/ability-effects.json) only Stealth has a hit
        // that grants it, at 60s rather than this list's 30
        // (design/effect-records.json "hits" -> "Rogue_Stealth_Apply").
        // Putting it on through this per-press shortcut put Advantage on
        // the rogue at every one of those presses (live 2026-09-24, round
        // 3, investigate/verify:stab-advantage) and in the wrong place
        // besides: `apply_effect_request` below holds it as an
        // `ActiveEffect`. `CharacterSnapshot` now copies its id alone
        // (`press_effect_ids`, for `GetEffectCount(GetInstigator())`),
        // not the modifiers `EffectEngine::damage_coefficient` reads --
        // it still only reads `caster.status_effects` -- so a Stab
        // thrown after it could never read the doubled 2.5. Skipped
        // everywhere; Stealth's grant is landed after this loop instead,
        // through `Rogue_Stealth_Apply`'s own hit record (`EffectEngine::apply_hit`,
        // with `Rogue_Stealth` itself filtered out of it), which writes it
        // where the damage read looks. `abilities::skipped_at_the_press`
        // is the same test `ability_effect_already_applies` runs, so the
        // two cannot drift the way they did here: a hit recursing into
        // this same effect must be told the press skipped it too.
        case abilities::PressSkip::NotAtThePress:
            spdlog::log(level, "[Combat] {} of {} is not put on {} at the cast: {}", effect.name, ability_effects->name,
                        state.identity.name, abilities::skipped_at_the_press(effect));
            break;
        // Nothing in the game's own data puts this entry on at all: no
        // montage of this ability's names its `EffectsIds` key, and no
        // hit anywhere applies its id directly. The three current 2H
        // combos' keys 1 and 2 are the found case -- a snare left over
        // from `Old-WeaponCombo_Melee_Sword_2H_Heavy`, whose own montages
        // carry no effect notify either -- and retail's swinger capture
        // never shows either id landing (docs/open-defects.md).
        case abilities::PressSkip::NothingPutsItOn:
            spdlog::log(level, "[Combat] {} of {} is not put on {}: nothing in the game puts it on",
                        effect.name, ability_effects->name, state.identity.name);
            break;
        // The field's to put on, not the cast's. The list names what the
        // ability's hits put on their targets, and this server puts it on
        // the user when the ability is used. Now that a field lands on the
        // players standing in it, a hit of its own that is for Self puts
        // the same effect on its caster -- `Tank_AbsorptionField_EnterHit`
        // does, Self and Ally -- and putting it on here as well was a
        // second shield on the Tank, stacked over the first. The field's is
        // the game's: on whoever stands in it when it erupts or walks in,
        // once in ten seconds (its ICD), and not on a Tank who threw it
        // somewhere they are not standing. Of all the lists this touches
        // that one effect: `Mage_ArcaneCircle` and `Rogue_SmokeBomb`,
        // which their fields put on their casters too, never go on at the
        // cast (`EffectEnd::Nothing`, `NoEnd` below), and the field's ICD
        // is a debuff.
        // (By name, and by id where the name misses: the 2H combos' snare
        // and `Bard_Saga_Pantheon` are listed under names their records
        // do not have, `abilities::own_record`.)
        case abilities::PressSkip::FieldPutsItOn:
            spdlog::log(level, "[Combat] {} of {} is not put on {} at the cast: {} puts it on its caster "
                        "standing in it", effect.name, ability_effects->name, state.identity.name, field->name);
            break;
        // An endless buff the ability's own field puts on its caster is the
        // field's: on while they stand in it, off as they walk out or the
        // field goes (`release_zone_effects`, `EffectEngine::put_on`'s
        // `held_seconds`), its end list firing either way -- Arcane
        // Circle's takes the element stacks off with it. Put on here for
        // the field's lifetime instead (playtest's rule, 311f2efca), the
        // circle's copy was not the engine's: walking out took nothing off
        // and its clock ran out without its end list, so the element
        // stacks stayed (board MR 6 client round, 2026-10-15). The icon
        // shows no countdown either way (docs/mage-pass.md, "Arcane
        // Circle").
        case abilities::PressSkip::NoEnd:
            if (field && field->puts_on_owner(effect.id))
                spdlog::log(level, "[Combat] {} of {} is not put on {} at the cast: {} puts it on its caster "
                            "standing in it", effect.name, ability_effects->name, state.identity.name, field->name);
            else
                spdlog::log(level, "[Combat] {} of {} is not put on {}: it {}", effect.name, ability_effects->name,
                            state.identity.name, abilities::describe(entry.end));
            break;
        case abilities::PressSkip::NoModifier:
            break;
        }
    }
    // A toggle is on or off as a whole. It used to flip effect by effect,
    // so pressing a Ranger's hunt again took the hunt off and put its
    // eight-second `_Empowered` back on, because that one had already run
    // out. `Tank_IronAura` writes a duration of 10 and carries
    // `bInfiniteDuration`, so nothing but the second press ever takes it
    // away -- it stood for ten seconds and lapsed, where the player
    // expects it to stay until they press the button again (reported
    // live 2026-09-19).
    if (toggles) {
        // The ids of `going_on`, which is `press_effects` less what it
        // skips -- what `abilities::toggle_own_effect_ids` answers
        // `GameServer::may_use`, which decides whether a press even
        // reaches this function -- so both ask the identical question
        // without walking the effects a second time.
        std::vector<uint64_t> ids;
        ids.reserve(going_on.size());
        for (const auto& on : going_on) ids.push_back(on.effect->id);
        const auto actor = character_actor(client_key);
        // And a Fighter Form's, which only the engine holds (`engine_held`,
        // above), asked of the engine: the question `may_use` asked.
        if (abilities::toggle_switches_off(ids, [&](uint64_t id) {
                return character_states_.has_effect(state.identity.id, id); })
            || abilities::toggle_switches_off(engine_held, [&](uint64_t id) {
                   return effects().standing_effect(actor, id).has_value(); })) {
            // Nothing of this use lands on its caster now (`strike_self`):
            // a Form's own Self hit would put it straight back on.
            cs.toggle_switched_off = true;
            const auto now = std::chrono::steady_clock::now();
            for (const auto& on : going_on) {
                if (!character_states_.has_effect(state.identity.id, on.effect->id)) continue;
                if (const auto standing = effects().standing_effect(actor, on.effect->id))
                    effects().take_off(actor, *standing, now);
                character_states_.remove_effect(state.identity.id, on.effect->id);
                hide_effect(cs, addr, client_key, on.effect->id);
                spdlog::info("[Combat] {} switched off for {}", on.effect->name, state.identity.name);
            }
            // Taken off, the Form's entry fires its record's `remove` list
            // -- the ExpireCooldown -- and the engine's next `expire` reaps
            // it and hides its icon.
            for (const auto id : engine_held) {
                const auto standing = effects().standing_effect(actor, id);
                if (!standing) continue;
                effects().take_off(actor, *standing, now);
                spdlog::info("[Combat] {} switched off for {}", standing->name, state.identity.name);
            }
            return;
        }
        // No Form needs the others taken off here: each Form's own hit
        // removes the other two (`removes`, design/effect-records.json).
    }
    for (const auto& [on, end, record] : going_on) {
        const auto& effect = *on;
        // Dodge's Evasion and Tracker land below, under its record's requirement and the pre-payment `state`.
        if (definition && definition->name == "General_Dodge" && aoc::net::EffectEngine::dodge_gated_effect(effect.id))
            continue;
        // Thrash notifies EffectsIds keys 1/2 at zero in all six montages
        // (ability-gates.json). Its Combo stacks in place and fires its own
        // expiry hit; Last carries the native Consume Proc. The legacy
        // ActiveEffect replaces the same record and cannot count Combo2/3.
        if (definition && definition->name == "Rogue_Thrash" && record
            && (record->name == "Rogue_Thrash_Combo" || record->name == "Rogue_Thrash_Last")) {
            const auto actor = character_actor(client_key);
            const bool stood = effects().standing_effect(actor, effect.id).has_value();
            if (actor && effects().put_on_caster(client_key, actor, ability_id, effect.id,
                                                effect.duration, aoc::world::EffectClock::now())) {
                if (stood) cs.use_renewed = true;
                else cs.use_put_on.push_back(effect.id);
            }
            continue;
        }
        aoc::world::Character::EffectRequest request;
        request.effect_id = effect.id;
        request.ability_id = ability_id;
        request.name = effect.name;
        request.duration = effect.duration;
        // Whether the record says it does not run out. `bInfiniteDuration`
        // sits beside a duration that is written anyway -- `Tank_IronAura`
        // says 10 and means forever -- so the flag has to win. The ability
        // effect export does not carry it; the effect records do, found
        // the way `effect_end` found them.
        request.infinite = record && record->infinite_duration;
        request.persists_through_death = record && record->persists_through_death;
        request.fallback_seconds = kDefaultEffectSeconds;
        // An effect that moves no stat is held all the same, as a flag:
        // `EffectRequest::flag` exists for exactly this and
        // `apply_effect_request` honours it (world/character.h), which is
        // how the combo flags are held too.
        // General_Guard carries the authored Block reaction even when its
        // two talent-only stat modifiers both read zero.
        request.flag = effect.stat_modifiers.empty()
            || effect.name == "General_Guard";
        // A scaled magnitude's own actor and use, made once for every
        // modifier of this effect rather than per modifier. `effects()`
        // is the engine accessor (`aoc::net::EffectEngine& effects()`),
        // reached through `this->` because the local `effects` above
        // (`ability_effect_catalog().find(ability_id)`) shadows it for
        // the rest of this function.
        const auto self_actor = character_actor(client_key);
        const auto self_use = this->effects().use_of(state, 1.0f, true);
        for (const auto& modifier : effect.stat_modifiers) {
            // The terms come from the effect records, not from the
            // ability export: `ability-effects.json` carries the
            // expression with its `GetTerm(<id>)` in it and drops the
            // bindings, so the modifier could never be evaluated from
            // that file alone. Both name the magnitude the same way.
            const auto* magnitude = effect_records().magnitude(modifier.name);
            // The self-cast list path used to hand the raw
            // EvalFormula(HealingMod) to the character's StatSheet,
            // whose HealingMod terms call GetHitInProgress/GetActorGuid
            // and throw (stats::evaluate's "Unknown function", stat_sheet.h), so Mage_Shell put no shield
            // on at all (live 2026-09-25, docs/mage-pass.md "Batch 3").
            // A scaled magnitude is read the way the engine reads it
            // instead (`EffectEngine::held_amount`): a coefficient for
            // the caster's power, evaluated here and handed down as a
            // literal number the StatSheet evaluates to itself, no
            // terms. Scope today: the four HealingMod/TempHealth self
            // modifiers (Mage_Shell, Bard_Dance_Shielding,
            // Cleric_WingsOfSalvation, Proc_Ethereal_Ward) --
            // design/ability-effects.json. heal_coefficient
            // (EffectEngine) reads a Health heal a hit lands; this path
            // reads an effect's held stat through held_amount, which
            // put_on also uses -- the same amount_of reading of the
            // magnitude's first term (see amount_of's comment).
            if (magnitude && (magnitude->scaled() || modifier.name == "Tank_Fortify_Mitigation")) {
                // No actor to scale by at all is nothing to hold, the
                // same as `scaled_amount` refusing a use with no caster
                // stat -- not a fallback to the raw formula string.
                if (self_actor == 0) continue;
                const auto amount = this->effects().held_amount(
                    *magnitude, self_actor, std::chrono::steady_clock::now(), &self_use);
                if (!amount) continue;
                request.modifiers.push_back({modifier.stat_id, fmt::format("{:.6f}", *amount), {}});
                continue;
            }
            std::vector<std::pair<uint64_t, std::string>> terms;
            if (magnitude) terms = magnitude->bindings();
            request.modifiers.push_back({modifier.stat_id, modifier.value, std::move(terms)});
        }
        // Whether it already stood, for the use's receipt: one this press
        // put on is a cancel's to take off again; one it only renewed is not
        // (`UseReceipt::put_on`, `UseReceipt::renewed`).
        const bool stood = character_states_.has_effect(state.identity.id, effect.id);
        const bool applied = character_states_.apply_effect_request(state.identity.id, request);
        for (const auto& value : character_states_.take_effect_evaluation(state.identity.id))
            spdlog::debug("[Combat]   stat {:#x} evaluates to {}", value.stat_id, value.value);
        for (const auto& error : character_states_.take_effect_evaluation_errors(state.identity.id))
            spdlog::warn("[Combat]   {}", error);
        if (!applied) {
            spdlog::debug("[Combat] {} changes nothing for {}", effect.name, state.identity.name);
            continue;
        }
        // A hold's own effects come off with the hold (`end_ability`).
        if (end != abilities::EffectEnd::Hold) {
            if (stood) cs.use_renewed = true;
            else cs.use_put_on.push_back(effect.id);
        }
        spdlog::info("[Combat] {} on {}: {} stat modifiers; it {}", effect.name, state.identity.name,
                     effect.stat_modifiers.size(), abilities::describe(end));
        // And what its record fires as it goes on, as the engine's own
        // `put_on` does: Feint's `Rogue_Guile` arms its Advantage this way.
        if (const auto fired = self_actor == 0 ? 0 : this->effects().fire_apply_hits(client_key, self_actor, ability_id, effect.id,
                                                                std::chrono::steady_clock::now()))
            spdlog::info("[Effect] {} on {}: {} apply hit(s) fired", effect.name, state.identity.name, fired);
        // The hold's to take off again, and nothing else's.
        if (end == abilities::EffectEnd::Hold) cs.held_effects.add(ability_id, effect.id);
        // The entry lasts as long as the effect does. The duration is an
        // expression in the design data -- "20" for `Tank_Grit` -- and
        // the same one `apply_effect_request` just evaluated to put the
        // effect on; a display that made up thirty seconds for every
        // buff outlived the short ones and cut the long ones short.
        auto seconds = static_cast<double>(character_states_.evaluate_expression(
            state.identity.id, effect.duration, "duration of " + effect.name));
        if (!(seconds > 0)) seconds = kDefaultEffectSeconds;
        // A toggle shows no countdown. The entry is there until the
        // player takes it off, and a bar draining under it would be a
        // lie the client draws for ten seconds.
        show_effect(cs, addr, client_key, state, effect, seconds, request.infinite);
    }
    // `state` predates the payment (`pay_for_use`), which is the Stamina the Tracker and Evasive Maneuver ask about.
    if (definition && definition->name == "General_Dodge")
        effects().dodge_pressed(client_key, character_actor(client_key), ability_id, state,
                                std::chrono::steady_clock::now());
}

void GameServer::take_off_held_effects(ClientState& cs, const sockaddr_in& addr, const std::string& client_key,
                           uint64_t ability_id, const char* why) {
    end_held_effect_windows(cs, client_key, ability_id);
    const auto held = cs.held_effects.take(ability_id);
    if (held.empty()) return;
    const auto state = character_states_.snapshot(client_key);
    if (!state) return;   // logged out: the character and its effects are gone already
    size_t taken = 0;
    for (const auto effect : held.effects) {
        if (character_states_.remove_effect(state->identity.id, effect)) ++taken;
        hide_effect(cs, addr, client_key, effect);
    }
    const auto* definition = ability_catalog().find(held.ability_id);
    spdlog::info("[Combat] {}'s hold of {} is over ({}): {} of its {} effect(s) taken off",
                 state->identity.name,
                 definition ? definition->name : fmt::format("{:#x}", held.ability_id), why,
                 taken, held.effects.size());
    spdlog::debug("[Timing] {} removed: {}",
                  definition ? definition->name : fmt::format("{:#x}", held.ability_id), why);
}

void GameServer::lapse_held_effects(ClientState& cs, const sockaddr_in& addr, const std::string& client_key) {
    if (cs.held_effects.empty()) return;
    // Dead is the character's own flag, the one that refuses a use while
    // it stands (`refused_while_dead`). A hold is the player's doing, not
    // something done to them, so what their client has been shown of a
    // death is not asked here, as a creature's blow asks it. Read as that
    // flag alone, not copied out as a snapshot (perf on the live server, 2026-11-02).
    const bool alive = character_states_.read(client_key, [](const aoc::world::Character& character) {
        return !character.dead();
    }).value_or(false);
    const auto now = std::chrono::steady_clock::now();
    std::vector<std::pair<uint64_t, aoc::abilities::HoldOver>> over;
    for (const auto& held : cs.held_effects.all()) {
        // A drain -- Sprint, Guard -- is its hold for as long as it runs:
        // the confirmed use sends one trigger and then nothing until the
        // release names it, so `holding` lapses within a second while the
        // key is still down. Its end takes the effects off (`end_drain`),
        // and a dead holder's drain ends on the next drain tick.
        if (cs.drains.find(held.ability_id)) continue;
        // Nor a rest (`is_rest`, General_Rest): held by its record, but
        // the character sits until it is let go of, moves off the spot or
        // uses anything else, and each of those ends it through
        // `end_rest`, which takes its effects off. Lapsed here, with no
        // repeats to renew the hold, its effect would come off while the
        // character still sat.
        if (alive && cs.resting_ability && held.ability_id == cs.resting_ability) continue;
        const auto why = aoc::abilities::hold_over(held, cs.holding, now, alive);
        if (why != aoc::abilities::HoldOver::No) over.emplace_back(held.ability_id, why);
    }
    for (const auto& [ability_id, why] : over)
        take_off_held_effects(cs, addr, client_key, ability_id, aoc::abilities::describe(why));
}

void GameServer::replicate_shields(ClientState& cs, const sockaddr_in& addr, const std::string& client_key) {
    namespace emit = aoc::protocol::emit;
    // Read the character's shields under a single WorldState lock (no second lock or name/id string copies on the
    // common empty-shield heartbeat path).
    const auto held_opt = character_states_.read(client_key, [](const aoc::world::Character& character) {
        return character.shields();
    });
    if (!held_opt) return;
    const auto& held = *held_opt;
    // Nothing to say before there has ever been a shield: an empty item
    // sent at login is an item the client has to hold for nothing.
    if (held.empty() && !cs.shields_declared) { cs.shields_sent.clear(); return; }
    std::vector<std::pair<uint64_t, float>> now;
    now.reserve(held.size());
    for (const auto& shield : held)
        now.emplace_back((static_cast<uint64_t>(shield.guid[1]) << 32) | shield.guid[0],
                         shield.value);
    const auto stat = temporary_health_stat_id();
    if (!stat) return;
    emit::StatFloatArrayEntry entry;
    entry.record_id = stat;
    for (const auto& shield : held)
        entry.values.push_back({shield.guid, shield.value, shield.value, 0.0f});
    if (!cs.shield_item) cs.shield_item = 1;
    if (now != cs.shields_sent) {
        try {
            const uint32_t next_key = cs.shields_array_key + 1;
            const auto block = emit::StatFloatArrayCodec::stat_values(
                allocate_player_block(client_key).base + kStatsComponentOffset,
                next_key, cs.shield_item, entry);
            if (!send_pawn_blocks(cs, addr, client_key, block)) {
                spdlog::warn("[Combat] Shield for {} could not be sent", client_key);
            } else {
                cs.shields_array_key = next_key;
                cs.shields_sent = now;
                cs.shields_declared = true;
                float total = 0;
                for (const auto& shield : held) total += shield.value;
                const auto name = character_states_.name_of(client_key).value_or(client_key);
                spdlog::info("[Combat] {} holds {} shield(s), {:.0f} in all", name,
                             held.size(), total);
            }
        } catch (const std::exception& ex) {
            spdlog::warn("[Combat] Shield for {} not built: {}", client_key, ex.what());
        }
    }
    // Anyone watching this character's health bar needs the same TempHealth
    // array, not only its holder: `kOwnerField` above reaches no one else
    // (#597). Asked every tick, not only on a change for the holder,
    // so a view opened after the shield already stands is still caught up.
    remote_players_.shields_changed(clients_, cs.char_id, cs.shield_item, entry);
}

uint64_t GameServer::temporary_health_stat_id() {
    ensure_stat_design();
    if (!stat_design_) return 0;
    const auto* definition = stat_design_->definition_named(aoc::world::kTemporaryHealthStat);
    return definition ? definition->id : 0;
}

void GameServer::consume_breaks_effects(ClientState& cs, const sockaddr_in& addr, const std::string& client_key) {
    expire_shown_buffs(cs, addr, client_key);
    replicate_stealth(cs, addr, client_key);
}

void GameServer::break_stealth(ClientState& cs, const sockaddr_in& addr, const std::string& client_key) {
    const auto now = aoc::world::EffectClock::now();
    const bool stealthed = character_states_.read(client_key, [](const aoc::world::Character& character) {
        return !character.dead() && aoc::world::is_stealthed(aoc::world::StealthStateProbe::inspect(character));
    }).value_or(false);
    if (!stealthed) return;
    const uint64_t actor = character_actor(client_key);
    if (!actor || !effects().break_stealth(actor, now)) return;
    effects().expire(now);
    consume_breaks_effects(cs, addr, client_key);
    replicate_character_state(cs, addr, client_key);
}

void GameServer::flush_broken_stealth(ClientState& cs, const sockaddr_in& addr, const std::string& client_key) {
    if (!cs.stealth_sent.value_or(false)) return;
    const auto now = aoc::world::EffectClock::now();
    const bool doomed = character_states_.read(client_key, [&](const aoc::world::Character& character) {
        const auto& status = character.status().effects;
        const bool has_doomed = std::any_of(status.begin(), status.end(), [&](const aoc::world::StatusEffect& on) {
            return aoc::world::grants_stealth(on.record) &&
                   on.expires.time_since_epoch().count() != 0 && on.expires <= now;
        });
        return has_doomed || !aoc::world::is_stealthed(aoc::world::StealthStateProbe::inspect(character));
    }).value_or(false);
    if (!doomed) return;
    effects().expire(now);
    consume_breaks_effects(cs, addr, client_key);
    replicate_character_state(cs, addr, client_key);
}

void GameServer::replicate_stealth(ClientState& cs, const sockaddr_in& addr, const std::string& client_key) {
    // On either list: the ability path's, or the engine's -- Stealth's
    // own hit, Rogue_Stealth_Apply, puts it on there as well -- and by
    // the one predicate a creature's perception asks too
    // (`world::StealthStateProbe`, zero-allocation in-place scan): `Rogue_Stealth`,
    // `Ranger_Camouflage` (merge of develop, 2026-09-27) or `Summoner_PhaseOut`.
    // The flags and public level are taken under `WorldState`'s lock with zero allocations;
    // the character name is read only when stealth state actually transitions.
    struct Seen { bool to_observers; bool stealthed; std::optional<float> level; bool camo; };
    const auto state = character_states_.read(client_key, [](const aoc::world::Character& character) {
        const auto effects_on = aoc::world::StealthStateProbe::inspect(character);
        const auto& sheet = character.sheet_stats();
        const auto level = std::find_if(sheet.begin(), sheet.end(),
            [](const auto& stat) { return stat.stat_id == aoc::world::kStealthLevelStat; });
        return Seen{aoc::world::is_stealthed_to_observers(effects_on), aoc::world::is_stealthed(effects_on),
                    level == sheet.end() ? std::nullopt : std::optional<float>(level->value),
                    aoc::world::in_camouflage(effects_on)};
    });
    if (!state) return;
    bool stealthed = state->to_observers;
    // Callers hold client_mu_ (the heartbeat and the receive thread). Viewers
    // of a body already open get the same bInStealth bit on that actor's
    // channel; a first sight draws it from the snapshot instead, and a view
    // whose open is still in flight is sent it when the open completes. An
    // observer's kept target is left alone. Asked every time, before the
    // owner's own flag: the look the observers were sent outlives the
    // connection (a relog inside the idle limit keeps the body present on a
    // fresh `stealth_sent`), and `stealth_changed` sends nothing while that
    // look already agrees.
    remote_players_.camouflage_changed(cs.char_id, state->camo);
    remote_players_.stealth_changed(clients_, cs.char_id, stealthed, state->level);
    stealthed = state->stealthed;
    // Nobody starts in stealth, so a first "no" is already what the
    // client believes and is not worth a bunch.
    if (!cs.stealth_sent && !stealthed) { cs.stealth_sent = false; return; }
    if (cs.stealth_sent == stealthed) return;
    const auto name = character_states_.name_of(client_key).value_or(client_key);
    if (!send_pawn_blocks(cs, addr, client_key, aoc::protocol::emit::StealthCodec::block(stealthed))) {
        spdlog::warn("[Stealth] {}'s stealth state could not be sent", name);
        return;
    }
    cs.stealth_sent = stealthed;
    spdlog::info("[Stealth] {} is {} stealth", name, stealthed ? "in" : "out of");
}

void GameServer::replicate_crate_carry(ClientState& cs, const sockaddr_in& addr,
                                       const std::string& client_key) {
    namespace emit = aoc::protocol::emit;
    // The crate slot is all this reads of the character, every tick: not a copy of the whole snapshot (perf on the live
    // server, 2026-11-02). The outer optional is the seat, the inner the slot.
    const auto seated = character_states_.read(client_key, [](const aoc::world::Character& character) {
        return character.cargo_hold();
    });
    if (!seated) return;
    const auto& cargo_hold = *seated;
    // The slot, not a combat state. bRemovePVPOptInProtection (stats handle 3) stands while a crate is on the back or a
    // crate mule is out (UpdateHasPVPOptInProtectionRemoved protocol-ref: slot 53, the MountablePet's Mount.Ground.Mule tag;
    // a mule here is a mount with saddle bags), with OUR zone rule when switched on, and for the re-grant delay after
    // (features/pvp/data/opt_in_protection.h). pair_permissions reads it; the open views are told (RemotePlayers). The icon
    // is separate: FItemRecord.EquippedEffects grants it only inside the item's rarity gate
    // (design/item-equipped-effects.json, docs/trading.md).
    const bool carrying = cargo_hold.has_value();
    const bool crate_mule_out = cs.active_mount && cs.active_mount->saddle_bags;
    static const bool zone_rule = aoc::config::dev_settings::flag("AOC_PVP_PROTECTION_ZONE_RULE");
    const bool zone_disallows = zone_rule && cs.position_current && creature_loot().has_zone_maps()
        && !aoc::pvp::zone_allows_opt_in_protection(
            creature_loot().zone_at((*cs.position_current)[0], (*cs.position_current)[1], (*cs.position_current)[2]).zoi_id);
    static const auto regrant = std::chrono::seconds(aoc::config::dev_settings::uint("AOC_PVP_PROTECTION_REGRANT_SECONDS"));
    const bool removed = cs.opt_in_removal.update(carrying || crate_mule_out || zone_disallows,
                                                  std::chrono::steady_clock::now(), regrant);
    if (!cs.char_id.empty()) remote_players_.opt_in_removed_changed(clients_, cs.char_id, removed);
    const auto effect_id = emit::CrateCarryFlagCodec::kCrateEquippedEffect;
    if (!cs.opt_in_removed_sent && !removed) {
        cs.opt_in_removed_sent = false;
    } else if (cs.opt_in_removed_sent != removed) {
        const auto stats = allocate_player_block(client_key).base + kStatsComponentOffset;
        const auto block = emit::CrateCarryFlagCodec::owner_block(stats, removed);
        if (!send_pawn_blocks(cs, addr, client_key, block)) return;
        cs.opt_in_removed_sent = removed;
    }
    const bool encumbered = carrying && design_catalogs().definitions.has_equipped_effect(
        cargo_hold->item_id, effect_id, cargo_hold->quality);
    if (encumbered) {
        if (!cs.shown_buffs.count(effect_id)) {
            aoc::abilities::AbilityEffect effect;
            effect.id = effect_id;
            effect.name = emit::CrateCarryFlagCodec::kCrateEquippedEffectName;
            // `show_effect` takes the whole snapshot; only the tick that puts the icon up needs one.
            if (const auto state = character_states_.snapshot(client_key))
                show_effect(cs, addr, client_key, *state, effect, 0.0, true);
            // show_effect marks follows, and the next expire would take the
            // icon off: the engine does not hold this effect. It follows the
            // slot, so the clock (endless) is what keeps it.
            if (auto shown = cs.shown_buffs.find(effect_id); shown != cs.shown_buffs.end())
                shown->second.follows = false;
        }
    } else if (cs.shown_buffs.count(effect_id)) {
        hide_effect(cs, addr, client_key, effect_id);
    }
}

void GameServer::drop_buff_icons_on_death(ClientState& cs, const sockaddr_in& addr,
                                         const std::string& client_key) {
    // Timed icons fall off with the body, not when their clock later runs out.
    // An endless one (a toggle, a passive) stays until the effect itself is
    // gone, and so does the icon of an effect a death leaves standing: a
    // granted passive, or a record that persists through death
    // (`bPersistsThroughDeath`; `Character::reap_status` keeps it on the corpse).
    const auto horizon = std::chrono::steady_clock::now() + std::chrono::hours(24 * 365);
    for (auto it = cs.shown_buffs.begin(); it != cs.shown_buffs.end();) {
        const auto* record = effect_records().find_by_id(it->first);
        if (it->second.until > horizon || (record && record->persists_through_death)) { ++it; continue; }
        end_shown_buff(cs, addr, client_key, it->second.item);
        it = cs.shown_buffs.erase(it);
    }
    const auto state = character_states_.snapshot(client_key);
    if (!state) return;
    const auto actor = character_actor(client_key);
    for (const auto& effect : state->status_effects) {
        if (!effect.item || effect.survives_death()) continue;
        hide_character_effect(actor, effect);
    }
}

void GameServer::expire_shown_buffs(ClientState& cs, const sockaddr_in& addr, const std::string& client_key) {
    namespace emit = aoc::protocol::emit;
    if (cs.shown_buffs.empty()) return;
    const auto now = std::chrono::steady_clock::now();
    size_t follows_count = 0;
    for (const auto& [record_id, entry] : cs.shown_buffs) {
        (void)record_id;
        if (entry.follows) ++follows_count;
    }
    struct BuffCheckRead {
        std::string id;
        uint64_t revision = 0;
    };
    const auto seat = follows_count > 0
        ? character_states_.read(client_key, [](const aoc::world::Character& c) {
              return BuffCheckRead{c.identity().id, c.revision()};
          })
        : std::optional<BuffCheckRead>{};
    const std::optional<std::string> id = seat ? std::optional<std::string>(seat->id) : std::nullopt;
    const bool rev_changed = seat && (seat->revision != cs.shown_buffs_checked_revision ||
                                      follows_count != cs.shown_buffs_checked_follows);
    size_t remaining_follows = 0;
    for (auto it = cs.shown_buffs.begin(); it != cs.shown_buffs.end();) {
        // Its clock, or the effect itself where the entry stands for
        // one. A shield ends by being spent and a toggle by being
        // pressed, and neither moves a clock.
        const bool gone = it->second.follows && id && rev_changed
            && !character_states_.has_effect(*id, it->first);
        if (!gone && it->second.until > now) {
            if (it->second.follows) ++remaining_follows;
            ++it;
            continue;
        }
        end_shown_buff(cs, addr, client_key, it->second.item);
        it = cs.shown_buffs.erase(it);
    }
    if (seat) {
        cs.shown_buffs_checked_revision = seat->revision;
        cs.shown_buffs_checked_follows = remaining_follows;
    } else {
        cs.shown_buffs_checked_follows = 0;
    }
}

float GameServer::tick_seconds_of(uint64_t record_id) {
    const auto* record = effect_records().find_by_id(record_id);
    return record ? static_cast<float>(record->tick_timer) : 0.0f;
}

float GameServer::shown_duration(double seconds) {
    return seconds > 0 ? static_cast<float>(seconds)
                       : aoc::protocol::emit::EffectInstanceCodec::kEndless;
}

float GameServer::shown_duration_for(uint64_t record_id, double seconds) {
    if (seconds > 0) return static_cast<float>(seconds);
    // Retail writes FLT_MAX (`kEndless`) for effects whose client design record
    // has `bInfiniteDuration == true` (which hides the UI timer). Emitting FLT_MAX
    // on a visible non-infinite record makes the client format `FLT_MAX / 60`
    // (`5,671,372,443,975,480,996,861,736,391,408,615,424m`, #1918).
    if (const auto* record = effect_records().find_by_id(record_id);
        record && !record->infinite_duration && !record->hidden()) {
        return 0.0f;
    }
    return aoc::protocol::emit::EffectInstanceCodec::kEndless;
}

void GameServer::show_effect(ClientState& cs, const sockaddr_in& addr, const std::string& client_key,
                 const aoc::world::CharacterSnapshot& state,
                 const aoc::abilities::AbilityEffect& effect, double seconds,
                 bool endless) {
    namespace emit = aoc::protocol::emit;
    if (!cs.buff_ui || !effect.id) return;
    // The same effect again keeps the same item id, but the client keeps
    // the Duration of an update, so the standing entry is ended first and
    // this send is an add. One entry per record either way: a second item
    // here would be a second icon for one effect. The engine's entries
    // follow each record's stacking rule instead (`EffectHolder::hold`).
    const auto standing = cs.shown_buffs.find(effect.id);
    // Do not emit a second press-path icon when the effect engine already
    // displays a live visible entry for this record (mirrors
    // standing_character_effects' cross-store deduplication).
    const auto* record = effect_records().find_by_id(effect.id);
    if (!(record && record->hidden())) {
        if (const auto actor = character_actor(client_key)) {
            if (const auto engine = effects().standing_effect(actor, effect.id);
                engine && engine->item && !engine->removed) {
                if (standing != cs.shown_buffs.end()) {
                    if (standing->second.item != engine->item)
                        end_shown_buff(cs, addr, client_key, standing->second.item, effect.name);
                    cs.shown_buffs.erase(standing);
                }
                return;
            }
        }
    }
    const auto item = standing != cs.shown_buffs.end()
        ? standing->second.item
        : character_states_.reserve_effect_item(state.identity.id);
    if (!item) return;
    // A standing entry is deleted first. The client keeps the Duration of an
    // update, so a second current_effect for the same item leaves the bar
    // stuck or draws a second icon. The add below is then a new entry.
    if (standing != cs.shown_buffs.end())
        end_shown_buff(cs, addr, client_key, item, effect.name);
    emit::EffectInstance instance;
    instance.instance_id = item;
    instance.record_id = effect.id;
    instance.stacks = 1;
    instance.start_time = synchronized_seconds();
    // An icon with no clock on it, which is what an absorb shield, a
    // toggle and a passive all need. Retail writes FLT_MAX for that and
    // never zero (emit::EffectInstanceCodec::kEndless, 990 of the 4324
    // items decoded out of the captures); the alternative was telling
    // the client the buff lasts a hundred years, which is what the
    // number 3153600000 in the log was.
    instance.duration = shown_duration_for(effect.id, endless ? 0.0 : seconds);
    instance.tick_time = tick_seconds_of(effect.id);
    instance.instigator = character_guid_words(state.identity.id);
    instance.source = instance.instigator;
    const uint32_t key = ++cs.effect_array_key;
    try {
        const auto block = emit::EffectInstanceCodec::current_effect(
            allocate_player_block(client_key).base + kStatsComponentOffset, key, item, instance);
        if (!send_pawn_blocks(cs, addr, client_key, block)) {
            spdlog::warn("[Combat] Buff entry for {} could not be sent", client_key);
            return;
        }
        remote_players_.effect_shown(clients_, cs.char_id, item, instance, effect.name);
        // The entry's own clock still runs long for an endless one --
        // what takes it off is the effect going, not time -- but the
        // client is told no clock at all.
        const auto holds = endless ? aoc::world::kForever : seconds;
        cs.shown_buffs[effect.id] = {item, std::chrono::steady_clock::now()
                                     + std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                                           std::chrono::duration<double>(holds)),
                                     true};
        spdlog::info("[Combat] Buff {} shown to {} {} (item {}, key {})", effect.name,
                     client_key,
                     // Two decimals: a Music's 2.5 s buff printed as "2s" read as a wrong duration.
                     endless ? std::string("with no clock") : fmt::format("for {:.2f}s", seconds),
                     item, key);
    } catch (const std::exception& ex) {
        spdlog::warn("[Combat] Buff entry for {} not built: {}", client_key, ex.what());
    }
}

std::array<uint32_t, 4> GameServer::character_guid_words(const std::string& id) {
    std::array<uint32_t, 4> out{};
    if (id.size() < 32) return out;
    for (size_t i = 0; i < 4; ++i) out[i] = static_cast<uint32_t>(std::stoul(id.substr(i * 8, 8), nullptr, 16));
    return out;
}

std::vector<uint64_t> GameServer::effect_records_of(const std::vector<uint64_t>& abilities) {
    std::vector<uint64_t> out;
    for (const auto ability : abilities) {
        const auto* effects = ability_effect_catalog().find(ability);
        if (!effects) continue;
        for (const auto& effect : effects->effects)
            if (effect.id && std::find(out.begin(), out.end(), effect.id) == out.end()) out.push_back(effect.id);
    }
    return out;
}

void GameServer::rearm_ability_refresh(ClientState& cs, const std::string& client_key) {
    const auto state = character_states_.snapshot(client_key);
    const std::string who = state ? state->identity.name : client_key;
    if (!cs.login_weapon_passes.hold_over(std::chrono::steady_clock::now())) {
        spdlog::info("[Abilities] {}'s login hold is over again: the refresh after it has already run", who);
        return;
    }
    spdlog::info("[Abilities] {}'s login hold is over: the ability and weapon refresh runs again from now (its client has finished loading)",
                 who);
}

void GameServer::refresh_abilities(ClientState& cs, const sockaddr_in& addr, const std::string& client_key) {
    namespace emit = aoc::protocol::emit;
    const auto run = cs.login_weapon_passes.take_refresh(std::chrono::steady_clock::now());
    if (!run) return;
    const auto state = character_states_.snapshot(client_key);
    if (!state) return;
    const auto loadout = loadout_for(*state);
    if (loadout.known.empty()) return;
    const auto guid = ability_component_guid(client_key);
    bool ok = send_pawn_blocks(cs, addr, client_key, emit::AbilityComponentCodec::known_abilities_block(guid, {}));
    ok = ok && send_pawn_blocks(cs, addr, client_key, emit::AbilityComponentCodec::records_to_load_block(guid, {}));
    ok = ok && send_pawn_blocks(cs, addr, client_key, emit::AbilityComponentCodec::known_abilities_block(guid, loadout.known));
    ok = ok && send_pawn_blocks(cs, addr, client_key, emit::AbilityComponentCodec::records_to_load_block(guid, loadout.records));
    if (ok) {
        cs.known_abilities = loadout.known;
        cs.records_to_load = loadout.records;
        cs.remote_records_to_load = loadout.remote_records;
    }
    spdlog::info("[Abilities] Arrays re-sent to {} ({}): {} abilities", client_key,
                 ok ? "ok" : "incomplete", loadout.known.size());
    // The general actions bar builds its weapon slot from
    // OnRep_WeaponSkillLineId, and at login it is not listening yet: the
    // icon only appeared after the first weapon swap. Sending the id
    // again once the world is up gives the bar its change to react to.
    cs.weapon_skill_line_sent = 0;
    send_weapon_skill_line(cs, addr, client_key, *state, equipped_weapons_of(state->identity.id));
    // What actually fills the hand and the slot is the nudge
    // (nudge_weapon_slot); this resend alone never did. Seven seconds after
    // this refresh in the first run, ten seconds in; in the run after the
    // login hold one second after it, and once more ten seconds after the
    // end of the hold, where that run's one nudge used to be
    // (net/character/login_weapon_passes.h).
    cs.login_weapon_passes.refreshed(*run, std::chrono::steady_clock::now());
}

void GameServer::nudge_weapon_slot(ClientState& cs, const sockaddr_in& addr, const std::string& client_key) {
    const auto nudge = cs.login_weapon_passes.take_nudge(std::chrono::steady_clock::now());
    if (!nudge) return;
    const auto state = character_states_.snapshot(client_key);
    if (!state) return;
    resend_weapon_set(cs, addr, client_key, *state, /*with_abilities=*/false);
    // "ten seconds in", "at the end of its login hold" or "ten seconds after its login hold".
    spdlog::info("[WeaponSet] {} shown its {} set {}: hand and weapon slot", state->identity.name,
                 state->using_ranged_weapon ? "ranged" : "melee", aoc::net::LoginWeaponPasses::name(*nudge));
}

void GameServer::resend_weapon_set(ClientState& cs, const sockaddr_in& addr, const std::string& client_key,
                       const aoc::world::CharacterSnapshot& state, bool with_abilities) {
    namespace emit = aoc::protocol::emit;
    const bool ranged = state.using_ranged_weapon;
    character_states_.set_using_ranged_weapon(state.identity.id, !ranged);
    replicate_character_state(cs, addr, client_key);
    character_states_.set_using_ranged_weapon(state.identity.id, ranged);
    replicate_character_state(cs, addr, client_key);
    const auto weapons = equipped_weapons_of(state.identity.id);
    if (with_abilities && cs.known_abilities_sent) {
        cs.known_abilities.clear();
        const auto loadout = loadout_for(state, weapons);
        send_changed_abilities(cs, addr, client_key, loadout.known, loadout.records, "a repeated swap request",
                               loadout.remote_records);
    }
    // The bar's weapon slot follows the skill line's RepNotify, which the
    // same id sent again never fires: an empty line first, then the
    // weapon's, now that the mesh is built and the hand holds the weapon.
    if (!send_pawn_blocks(cs, addr, client_key,
                          emit::OwnerInfoCodec::weapon_skill_line_block(owner_info_guid(client_key), 0, 0)))
        spdlog::warn("[Weapon] The empty skill line before the nudge could not be sent to {}", client_key);
    cs.weapon_skill_line_sent = 0;
    send_weapon_skill_line(cs, addr, client_key, state, weapons);
}

std::vector<aoc::protocol::emit::Alignment> GameServer::own_alignments(const std::string& char_id) {
    const auto* starting = alignment_catalog().player();
    return aoc::net::PlayerBody::own_alignments(
        starting ? starting->alignments : std::vector<uint64_t>{},
        aoc::protocol::emit::CharacterGuidCodec::parse(char_id).value_or(std::array<uint32_t, 4>{}));
}

void GameServer::send_alignments(ClientState& cs, const sockaddr_in& addr, const std::string& client_key,
                     const aoc::world::CharacterSnapshot& state) {
    namespace emit = aoc::protocol::emit;
    if (cs.alignments_sent) return;
    const auto* starting = alignment_catalog().player();
    if (!starting) {
        cs.alignments_sent = true;
        spdlog::info("[Alignment] No starting alignments in the design data; nothing sent");
        return;
    }
    // The starting set with the PvP tier in place: a relog keeps the flag (pvp.inl), and a character that holds Corruption
    // is Corrupted (docs/pvp-corruption.md), before the list is built.
    pvp_flags_.restore(cs.char_id, state.corruption, state.corruption_blight);
    const auto alignments = pawn_alignments(client_key);
    if (!send_pawn_blocks(cs, addr, client_key,
                          emit::AlignmentCodec::alignments_block(alignment_component_guid(client_key), alignments,
                                                                 pawn_alignment_timers(client_key)))) {
        spdlog::warn("[Alignment] Alignments for {} could not be sent", client_key);
        return;
    }
    cs.alignments_sent = true;
    std::string names;
    for (const auto& name : starting->names) names += (names.empty() ? "" : ", ") + name;
    names += ", Instigator";
    spdlog::info("[Alignment] {} is {} ({} records sent to {})", state.identity.name, names,
                 alignments.size(), client_key);
}

const aoc::world::RelationshipCatalog* GameServer::expression_relationships() {
    const auto& relationships = relationship_catalog();
    return relationships.empty() ? nullptr : &relationships;
}

void GameServer::send_weapon_skill_line(ClientState& cs, const sockaddr_in& addr, const std::string& client_key,
                            const aoc::world::CharacterSnapshot& state, const EquippedWeapons& weapons) {
    namespace emit = aoc::protocol::emit;
    // What each set holds, for the use check (`may_use`): a class
    // ability needs its weapon kind equipped in either set, only a
    // weapon combo needs its set drawn. Every equip, swap and login
    // passes through here.
    cs.equipped_primary = weapons.primary;
    cs.equipped_ranged = weapons.ranged;
    cs.equipped_known = true;
    // Which set is drawn at login, before the client ever swapped: the
    // melee set when it holds a weapon, else the ranged one. A Mage's
    // starter kit is a wand and no melee weapon; drawing its empty melee
    // set left the HUD without a weapon until the first Q. The flag
    // travels on PlayerCombatInfo with the next character update.
    bool ranged = state.using_ranged_weapon;
    bool ranged_changed = false;
    if (!state.ranged_weapon_declared) {
        // The class's own preference (`WeaponSetPolicy::login_draws_ranged`):
        // the Ranger, the Mage and the Summoner draw the ranged set, read from
        // `LoadCharacter`'s SetUseRangedWeapon(!bPrefersMelee) (CacheDB table
        // 44, +0x41 of the class record); a new Ranger used to log in holding
        // the starter spear because a melee weapon was equipped at all. The
        // Bard draws its melee set, as the retail Bard's login capture does
        // (fixtures/reference trace: `bIsUsingRangedWeapon` never sent). An
        // empty hand still yields to the other one.
        ranged = aoc::abilities::WeaponSetPolicy::login_draws_ranged(state.identity.class_name, weapons.primary,
                                                                     weapons.ranged);
        character_states_.set_using_ranged_weapon(state.identity.id, ranged);
        ranged_changed = true;
        spdlog::info("[WeaponSet] {} draws the {} weapon set at login", state.identity.name,
                     ranged ? "ranged" : "melee");
    } else {
        // Reconcile a saved/pre-declared weapon set against an empty hand so CombatInfo::bIsUsingRangedWeapon
        // agrees with AbilityLoadout::drawn_weapon's fallback and never leaves the client saying "No valid weapon" (#68).
        const bool reconciled = aoc::abilities::WeaponSetPolicy::after_equipment(ranged, weapons.primary, weapons.ranged);
        if (reconciled != ranged) {
            ranged = reconciled;
            character_states_.set_using_ranged_weapon(state.identity.id, ranged);
            ranged_changed = true;
            spdlog::info("[WeaponSet] {} reconciles empty hand to {} weapon set", state.identity.name,
                         ranged ? "ranged" : "melee");
        }
    }
    // Emit CombatInfo::bIsUsingRangedWeapon before OwnerInfo::WeaponSkillLineId so the skill line never overtakes
    // the active-hand flag on login (#68). Poll CharacterReplicator directly to avoid re-entering replicate_stat_array.
    if (ranged_changed && cs.character_replication.ready()) {
        if (auto updated = character_states_.snapshot(client_key)) {
            apply_leveling_experience_overrides(*updated);
            cs.character_replication.poll(
                *updated, {allocate_player_block(client_key).base, experience_ids(), config_.native_mode},
                std::chrono::steady_clock::now(), [&](uint32_t channel, const auto& blocks) {
                    return send_reliable_blocks(cs, addr, client_key, channel, blocks);
                });
        }
    }
    // The same rule `AbilityLoadout::drawn_weapon` uses for KnownAbilities,
    // so the skill line and the KnownAbilities array always name the same
    // weapon: the drawn hand first, the other one when that hand is empty.
    using aoc::abilities::AbilityLoadout;
    AbilityLoadout::Character drawn_character;
    drawn_character.primary_weapon = weapons.primary;
    drawn_character.ranged_weapon = weapons.ranged;
    drawn_character.ranged_drawn = ranged;
    const auto* weapon =
        AbilityLoadout(ability_catalog(), &weapon_attack_catalog()).drawn_weapon(drawn_character);
    const bool empty_told = !weapon && cs.weapon_skill_line_sent == ClientState::kNoWeaponLineSent;
    if (empty_told) return;
    if (!weapon) {
        // INFERRED clear-on-empty policy: "Talents and procs apply only while that weapon is out",
        // approved by Gregory 2026-10-24; investigation attachment 461 (docs/abilities.md).
        // Clear authoritative state even when a bot has no pawn or the empty send fails.
        cs.weapon_skill_line.clear();
        cs.weapon_skill_line_sent = 0;
        character_states_.set_weapon_skill_tree(state.identity.id, 0);
        if (!send_pawn_blocks(cs, addr, client_key,
                              emit::OwnerInfoCodec::weapon_skill_line_block(owner_info_guid(client_key), 0, 0))) {
            if (!client_key.starts_with("bot:")) spdlog::warn("[Weapon] Empty skill line for {} could not be sent", client_key);
        } else {
            cs.weapon_skill_line_sent = ClientState::kNoWeaponLineSent;
        }
        return;
    }
    if (cs.weapon_skill_line_sent == weapon->skill_line_id) return;
    // The server's own notion of the drawn weapon (`!skill`, the passives
    // that stand) does not depend on the client hearing about it: a test
    // bot has no pawn to send to, and with the line only set after a
    // successful send every bot round of every weapon ended in
    // "No single skill" (Weapon pass round 3).
    cs.weapon_skill_line = weapon->skill_line_name;
    // And what `GetCurrentWeaponSkilltree` answers of this character
    // from now on: the tree the line names. Each of CacheDB's fourteen
    // weapon skill line records names the tree of its own name
    // (docs/abilities.md, "A finisher passive answers the Deadly
    // Finisher, from its own weapon's tree").
    const auto* line_tree = skill_tree_catalog().find(weapon->skill_line_name);
    character_states_.set_weapon_skill_tree(state.identity.id, line_tree ? line_tree->id : 0);
    if (!send_pawn_blocks(cs, addr, client_key,
                          emit::OwnerInfoCodec::weapon_skill_line_block(
                              owner_info_guid(client_key), weapon->skill_line_id, weapon->skill_line_type))) {
        if (!client_key.starts_with("bot:")) spdlog::warn("[Weapon] Skill line for {} could not be sent", client_key);
        return;
    }
    cs.weapon_skill_line_sent = weapon->skill_line_id;
    // The same weapon names the tree whose ranks it hands out.
    reconcile_weapon_skills(cs, addr, client_key, state, weapon->skill_line_name);
    spdlog::info("[Weapon] {} wields {} ({}, {:#x}), skill line sent to {}", state.identity.name,
                 weapon->name, weapon->skill_line_name, weapon->skill_line_id, client_key);
}

void GameServer::resend_known_abilities(ClientState& cs, const sockaddr_in& addr, const std::string& client_key,
                            const aoc::items::InventorySnapshot& inventory) {
    const auto state = character_states_.snapshot(client_key);
    if (!state) return;
    const auto weapons = weapons_of(inventory);
    if (!cs.equipped_known || cs.equipped_primary != weapons.primary || cs.equipped_ranged != weapons.ranged) {
        const bool ranged = aoc::abilities::WeaponSetPolicy::after_equipment(
            state->using_ranged_weapon, weapons.primary, weapons.ranged);
        if (ranged != state->using_ranged_weapon) {
            // The loadout already falls back to the remaining weapon. Move the
            // flag with it, before its abilities and skill line, or the client
            // refuses that attack (protocol notes).
            apply_weapon_set(cs, addr, client_key, ranged, /*by_q_key=*/false);
            return;
        }
    }
    send_weapon_skill_line(cs, addr, client_key, *state, weapons);
    if (!cs.known_abilities_sent) return; // the first send is still owed and does the work
    const auto loadout = loadout_for(*state, weapons);
    send_changed_abilities(cs, addr, client_key, loadout.known, loadout.records, "an equipment change",
                           loadout.remote_records);
}

void GameServer::resend_known_abilities(ClientState& cs, const sockaddr_in& addr, const std::string& client_key,
                            const char* why) {
    if (!cs.known_abilities_sent) return; // the first send is still owed and does the work
    const auto state = character_states_.snapshot(client_key);
    if (!state) return;
    const auto loadout = loadout_for(*state);
    send_changed_abilities(cs, addr, client_key, loadout.known, loadout.records, why, loadout.remote_records);
}

void GameServer::send_changed_abilities(ClientState& cs, const sockaddr_in& addr, const std::string& client_key,
                            const std::vector<uint64_t>& known, const std::vector<uint64_t>& records,
                            const char* why, const std::vector<uint64_t>& remote_records) {
    namespace emit = aoc::protocol::emit;
    const bool known_changed = !known.empty() && known != cs.known_abilities;
    const bool records_changed = !records.empty() && records != cs.records_to_load;
    if (!remote_records.empty() && remote_records != cs.remote_records_to_load)
        cs.remote_records_to_load = remote_records;
    if (!known_changed && !records_changed) return;
    const auto guid = ability_component_guid(client_key);
    if (known_changed) {
        if (!send_pawn_blocks(cs, addr, client_key, emit::AbilityComponentCodec::known_abilities_block(guid, known))) {
            spdlog::warn("[Abilities] Changed KnownAbilities for {} could not be sent", client_key);
            return;
        }
        cs.known_abilities = known;
        spdlog::info("[Abilities] {} abilities re-sent to {} after {}", known.size(), client_key, why);
    }
    if (records_changed) {
        const auto effects = effect_records_of(records);
        if (!send_pawn_blocks(cs, addr, client_key,
                              emit::AbilityComponentCodec::records_to_load_block(guid, records, effects))) {
            spdlog::warn("[Abilities] Changed RecordsToLoad for {} could not be sent", client_key);
            return;
        }
        cs.records_to_load = records;
        spdlog::info("[Abilities] {} records to load re-sent to {} after {}", records.size(), client_key, why);
    }
}

void GameServer::send_known_abilities(ClientState& cs, const sockaddr_in& addr, const std::string& client_key,
                          const aoc::world::CharacterSnapshot& state) {
    namespace emit = aoc::protocol::emit;
    if (cs.known_abilities_sent) return;
    const auto weapons = equipped_weapons_of(state.identity.id);
    send_weapon_skill_line(cs, addr, client_key, state, weapons);
    // Read again: with no stored Q choice the skill line has just decided
    // which set is drawn (`WeaponSetPolicy::login_draws_ranged`), and
    // KnownAbilities names that set's attack alone -- `state` still has the
    // flag as it was before. A new Ranger logs in with its bow drawn, and
    // its first KnownAbilities must hold the bow's combo, not the spear's.
    // AOC_DRAWN_SET_ATTACK_OFF=1 builds it from `state` again, as before R4-2.
    static const bool reread = !aoc::config::dev_settings::flag("AOC_DRAWN_SET_ATTACK_OFF");
    const auto drawn = reread ? character_states_.snapshot(client_key) : std::nullopt;
    const auto loadout = loadout_for(drawn ? *drawn : state, weapons);
    if (loadout.known.empty()) {
        cs.known_abilities_sent = true;
        spdlog::info("[Abilities] No ability records for class {}; nothing sent", state.identity.class_name);
        return;
    }
    const auto guid = ability_component_guid(client_key);
    if (!send_pawn_blocks(cs, addr, client_key, emit::AbilityComponentCodec::known_abilities_block(guid, loadout.known))) {
        spdlog::warn("[Abilities] KnownAbilities for {} could not be sent", client_key);
        return;
    }
    cs.known_abilities_sent = true;
    cs.known_abilities = loadout.known;
    cs.login_weapon_passes.first_sent(std::chrono::steady_clock::now());
    spdlog::info("[Abilities] {} {} abilities sent to {}", loadout.known.size(), state.identity.class_name, client_key);
    // The cooldowns this character left running when its last connection went away, told again as they stand.
    if (config_.native_mode)
        for (auto& [ability, owed] : parked_cooldowns_.take(cs.char_id, synchronized_seconds())) {
            cs.cooldowns[ability] = owed;
            send_cooldown(cs, addr, client_key, ability, ability_catalog().label(ability));
            spdlog::info("[Abilities] {} comes back with {} still on cooldown", state.identity.name, ability_catalog().label(ability));
        }
    // The records the client has to stream in before it can use one of
    // them; without this it answers "Unloaded" (docs/abilities.md).
    const auto effects = effect_records_of(loadout.records);
    if (!send_pawn_blocks(cs, addr, client_key,
                          emit::AbilityComponentCodec::records_to_load_block(guid, loadout.records, effects)))
        spdlog::warn("[Abilities] Records to load for {} could not be sent", client_key);
    else {
        cs.records_to_load = loadout.records;
        cs.remote_records_to_load = loadout.remote_records;
        spdlog::info("[Abilities] {} ability and {} effect records to load sent to {}",
                     loadout.records.size(), effects.size(), client_key);
    }
}

std::vector<uint64_t> GameServer::granted_for(const std::string& character) const {
    const auto it = granted_abilities_.find(character);
    return it == granted_abilities_.end() ? std::vector<uint64_t>{} : it->second;
}

std::vector<uint64_t> GameServer::with_mount_records(std::vector<uint64_t> abilities) {
    if (std::find(abilities.begin(), abilities.end(), kSummonMountAbility) == abilities.end())
        abilities.push_back(kSummonMountAbility);
    return abilities;
}

std::vector<uint64_t> GameServer::with_pet_records(std::vector<uint64_t> abilities) {
    for (const auto& pet : pet_catalog().all())
        for (const char* suffix : {"_Attack", "_Attack_Melee"})
            if (const auto* attack = ability_catalog().find_by_name(pet.name + suffix))
                if (std::find(abilities.begin(), abilities.end(), attack->id) == abilities.end())
                    abilities.push_back(attack->id);
    return abilities;
}

GameServer::Loadout GameServer::loadout_for(const aoc::world::CharacterSnapshot& state, const EquippedWeapons& weapons) {
    using aoc::abilities::AbilityLoadout;
    AbilityLoadout::Character character;
    character.class_name = state.identity.class_name;
    character.level = state.identity.level;
    for (const auto& purchase : state.skills) character.purchased_skills.push_back(purchase.rank);
    character.equipped_weapons = weapons.items;
    character.primary_weapon = weapons.primary;
    character.ranged_weapon = weapons.ranged;
    character.ranged_drawn = state.using_ranged_weapon;
    character.granted = with_boat_records(granted_for(state.identity.id));
    // AOC_ABILITY_RULES (docs/dev-settings.md): playtest -- every class active, as every class was played and verified
    // with -- or retail, the skill ranks held (AbilityLoadout::Rules). Of the weapons only the drawn set's attack is
    // known under either, and both sets' are loaded: a Rogue whose daggers stayed known with the bow drawn never fired
    // the bow (R4-2, docs/abilities.md "Only the drawn set's attack is known").
    static const auto rules = aoc::config::dev_settings::choice("AOC_ABILITY_RULES") == "retail"
                                  ? AbilityLoadout::Rules::Retail
                                  : AbilityLoadout::Rules::Playtest;
    // AOC_DRAWN_SET_ATTACK_OFF=1: playtest makes both worn sets' attacks known again, as before R4-2 (retail ignores it).
    static const auto known_attacks = aoc::config::dev_settings::flag("AOC_DRAWN_SET_ATTACK_OFF")
                                          ? AbilityLoadout::KnownAttacks::BothSets
                                          : AbilityLoadout::KnownAttacks::Drawn;
    const AbilityLoadout loadout(ability_catalog(), &weapon_attack_catalog(), &skill_tree_catalog(), rules,
                                 known_attacks);
    // RecordsToLoad carries more than the character's own abilities: the
    // creatures' projectile swings (`with_monster_records`, npc_attacks.inl),
    // without which an archer's shot is "FireProjectile(): Invalid
    // projectile" on the client; Summon_Mount, which every mount item
    // casts; and the pets' attacks. Here, once, so the first send, the
    // re-send at login and every change carry them alike -- and the
    // trigger decode, which accepts what RecordsToLoad names, knows
    // Summon_Mount. And Open_Lootbox with the casts of the items the
    // character carries (consumables.inl, `with_item_cast_records`):
    // without them eating is "Ability not loaded". KnownAbilities takes
    // sport fishing's five counters with the cast (sport_fishing.inl,
    // `with_sport_fishing_known`): the client uses no ability it does not
    // know, loaded or not.
    // Remote player views only need the records THIS character can actually cast
    // (own abilities, weapons, mount/boat/item casts). World creature shots
    // (`with_monster_records`) and pet attacks (`with_pet_records`) are loaded
    // once by every viewer's own local pawn and never cast by a remote player.
    auto remote_records = with_boat_records(
        with_item_cast_records(with_mount_records(loadout.records_to_load(character)), state));
    auto own_records = with_pet_records(with_monster_records(remote_records));
    return {with_sport_fishing_known(loadout.abilities(character)),
            std::move(own_records),
            std::move(remote_records)};
}

GameServer::EquippedWeapons GameServer::weapons_of(const aoc::items::InventorySnapshot& inventory) {
    EquippedWeapons weapons;
    for (const auto& [slot, item] : inventory.equipment) {
        if (!aoc::items::weapon_slot(static_cast<uint8_t>(slot))) continue;
        weapons.items.push_back(item.variant.item_id);
        if (slot == aoc::items::EquipSlot::Primary) weapons.primary = item.variant.item_id;
        if (slot == aoc::items::EquipSlot::Ranged) weapons.ranged = item.variant.item_id;
    }
    return weapons;
}

GameServer::EquippedWeapons GameServer::equipped_weapons_of(const std::string& character_id) {
    try {
        if (const auto inventory = inventory_repository().load(character_id)) return weapons_of(*inventory);
    } catch (const std::exception& ex) {
        spdlog::warn("[Abilities] Cannot read the equipment of {}: {}", character_id, ex.what());
    }
    return {};
}

bool GameServer::send_member_status(ClientState& cs, const sockaddr_in& addr, const std::string& client_key) {
    namespace emit = aoc::protocol::emit;
    const auto block = emit::OwnerInfoCodec::member_status_block(owner_info_guid(client_key),
                                                                emit::OwnerInfoCodec::MemberStatus::Gm);
    if (!send_pawn_blocks(cs, addr, client_key, block)) {
        spdlog::warn("[GM] MemberStatus for {} could not be sent", client_key);
        return false;
    }
    spdlog::info("[GM] MemberStatus GM sent to {}'s exported OwnerInfo; the client's own GM mode unlocks",
                 client_key);
    return true;
}

uint32_t GameServer::loaded_replay_packet_count() const {
    if (!replay_data_) return 0;
    return static_cast<uint32_t>(replay_data_->packets.size());
}

void GameServer::send_keepalive(ClientState& cs, const sockaddr_in& client_addr,
                    const std::string& key) {
    uint8_t buf[128] = {};
    size_t off = 0;

    // ── Packet prefix (outer header + notify + history + custom field)
    write_sc_packet_prefix(buf, sizeof(buf), off, cs, /*handshake=*/false);

    // ── PacketInfo ─────────────────────────────────────────────────
    // AoC client ALWAYS expects bHasPacketInfoPayload=1. Sending 0 causes
    // the handler to misprocess the packet → ZeroLastByte disconnect.
    ue5::write_bits(buf, sizeof(buf), off, 1,    1);  // bHasPacketInfoPayload
    ue5::write_bits(buf, sizeof(buf), off, 1023, 10); // JitterClockTimeMS
    ue5::write_bits(buf, sizeof(buf), off, 0,    1);  // bHasServerFrameTime=0

    // ── Termination ────────────────────────────────────────────────
    ue5::write_bits(buf, sizeof(buf), off, 1, 1); // extra sentinel bit
    size_t pkt_len = ue5::add_termination(buf, sizeof(buf), off);

    uint16_t sent_seq = cs.out_seq;
    cs.out_seq = (cs.out_seq + 1) & ClientState::SEQ_MASK;

    int sent = send_to_client(buf, pkt_len, client_addr);
    if (sent > 0) {
        spdlog::trace("[GameServer] >> KeepAlive to {} ({}B seq={} ack={} custom={})",

                      key, pkt_len, sent_seq, cs.in_ack_seq,
                      cs.custom_field_captured ? "yes" : "no");
        spdlog::trace("[GameServer]    hex: {}", ue5::hex_dump(buf, pkt_len, 64));
    } else {
        spdlog::warn("[GameServer]    KeepAlive send FAILED");
    }

    if (ProxyLogger::instance().enabled())
        ProxyLogger::instance().log_udp("S>C", key, buf, pkt_len, "KeepAlive");
}

void GameServer::send_client_ack_good_move(ClientState& cs, const sockaddr_in& client_addr,
                               const std::string& key, uint64_t server_move_ts) {
    uint8_t buf[128] = {};
    size_t off = 0;

    // ── Packet prefix (outer header + notify + history + custom field)
    write_sc_packet_prefix(buf, sizeof(buf), off, cs, /*handshake=*/false);

    // ── PacketInfo ─────────────────────────────────────────────────
    ue5::write_bits(buf, sizeof(buf), off, 1,    1);  // bHasPacketInfoPayload=1
    ue5::write_bits(buf, sizeof(buf), off, 1023, 10); // JitterClockTimeMS=1023
    ue5::write_bits(buf, sizeof(buf), off, 0,    1);  // bHasServerFrameTime=0

    // ── S>C bunch header: ch=19, unreliable ────────────────────────
    // bControl(1)=0, bIsRepPaused(1)=0, bReliable(1)=0
    ue5::write_bits(buf, sizeof(buf), off, 0, 1); // bControl=0
    ue5::write_bits(buf, sizeof(buf), off, 0, 1); // bIsReplicationPaused=0
    ue5::write_bits(buf, sizeof(buf), off, 0, 1); // bReliable=0
    // ChIndex=19 as SerializeIntPacked: single byte = (19<<1)|0 = 0x26
    ue5::write_bits(buf, sizeof(buf), off, 0x26, 8); // ChIndex=19
    ue5::write_bits(buf, sizeof(buf), off, 0,    1); // bExports=0
    ue5::write_bits(buf, sizeof(buf), off, 0,    1); // bGuids=0
    ue5::write_bits(buf, sizeof(buf), off, 0,    1); // bPartial=0
    // BunchDataBits: 13 bits — matches UE5 BIT_PACKED_BUNCHDATABITS =
    // CeilLog2(MaxPacket*8) = CeilLog2(8192) = 13 and the canonical
    // spec at the top of this file.
    // CL439850 live Character cache: ClientAckGoodMove=28, written against
    // the cache's maximum (PawnRpcCodec::kFieldMax) in eight bits, which
    // the 49 and the 59 count.
    // RPC float parameter = presence bit plus the exact 32-bit timestamp.
    ue5::write_bits(buf, sizeof(buf), off, 59, 13);
    ue5::write_bits(buf, sizeof(buf), off, 2, 2); // actor, no RepLayout
    ue5::write_sip(buf, sizeof(buf), off, 49); // field header + parameters
    ue5::write_serialize_int(buf, sizeof(buf), off, 28, aoc::protocol::emit::PawnRpcCodec::kFieldMax);
    ue5::write_sip(buf, sizeof(buf), off, 33);
    ue5::write_bits(buf, sizeof(buf), off, 1, 1);
    ue5::write_bits(buf, sizeof(buf), off, static_cast<uint32_t>(server_move_ts), 32);

    // ── Termination ────────────────────────────────────────────────
    ue5::write_bits(buf, sizeof(buf), off, 1, 1); // sentinel
    size_t pkt_len = ue5::add_termination(buf, sizeof(buf), off);

    uint16_t sent_seq = cs.out_seq;
    cs.out_seq = (cs.out_seq + 1) & ClientState::SEQ_MASK;

    int sent = send_to_client(buf, pkt_len, client_addr);
    if (sent > 0) {
        spdlog::trace("[S>C] >> ClientAckGoodMove to {} ({}B seq={} ack={} ts36={:#09x})",
                     key, pkt_len, sent_seq, cs.in_ack_seq, server_move_ts);
    } else {
        spdlog::warn("[GameServer]    ClientAckGoodMove send FAILED");
    }

    if (ProxyLogger::instance().enabled())
        ProxyLogger::instance().log_udp("S>C", key, buf, pkt_len, "ClientAckGoodMove");
}

void GameServer::send_periodic_keepalives() {
    const auto now = std::chrono::steady_clock::now();
    if (now - last_keepalive_sweep_ < kKeepaliveSweep) return;   // before the lock: the whole point
    last_keepalive_sweep_ = now;
    const bool replay_active = replay_active_.load();
    std::lock_guard<std::mutex> lk(client_mu_);
    for (auto& [key, cs] : clients_) {
        if (!aoc::net::keepalive_due(cs, replay_active, now)) continue;
        send_keepalive(cs, cs.addr, key);
        cs.last_keepalive_sent = now;
    }
}

aoc::net::Departure GameServer::forget_connection_locked(const std::string& key, bool erase) {
    // A harvest it had running lets go of what it held, before the
    // character's name goes with it (game_server_gathering.inl).
    if (auto* leaving_cs = clients_.find(key)) {
        // Its friends online see it offline (friends.inl), while the connection still names its character.
        if (config_.native_mode && !is_relay_mode()) friends_.left(key);
        const auto current_owner = caster_of(leaving_cs->char_id);
        if (!current_owner || *current_owner == key)
            pvp_hostility_.clear_character(leaving_cs->char_id);
        if (!leaving_cs->char_id.empty() && !leaving_cs->bot && (!current_owner || *current_owner == key) && telemetry_.on(aoc::telemetry::Family::Positions)) telemetry_.presence(leaving_cs->char_id, leaving_cs->account, false);
        leaving_cs->pvp_attack_intent = {};
        leaving_cs->breath = {};   // a restart keeps the record: the Character and its General_Drowning go below, and the client that restarts is told nothing (docs/breath.md, "Logout")
        end_held_effect_windows(*leaving_cs, key);
        end_contact_windows(key);
        end_intercept_travel(*leaving_cs, key);
        for (auto& receipt : leaving_cs->use_receipts) receipt.deferred_cost = false;
        dismiss_pet(*leaving_cs, key,
                    erase ? "its owner left the world" : "its owner's client restarted");
        if (leaving_cs->active_mount) mount_effects_.unbind(leaving_cs->active_mount->actor.ObjectId);
        // Its running cooldowns wait for the character's next login: they are on the synchronized clock, and a relog must not be a reset
        // (`ClientState::init_sequences` clears the table; restored by `send_known_abilities`). Native mode only.
        if (config_.native_mode && !leaving_cs->char_id.empty())
            parked_cooldowns_.park(leaving_cs->char_id, leaving_cs->cooldowns, synchronized_seconds());
        // And the effects whose records keep them over a logout -- a meal's, an elixir's, a scroll's -- with their clocks, read
        // while the character is still seated (world/parked_effects.h; docs/persistence.md "Effects across a relog").
        if (!leaving_cs->char_id.empty()) park_relog_effects(leaving_cs->char_id, key);
        abandon_gathering_on_departure(*leaving_cs, key);
        note_departing_carrier(*leaving_cs, key);  // no logging out with a crate (crate_drop.inl)
        // Nor with a loaded crate mule out: the mule goes with the
        // connection, its crates onto the ground where it stood.
        drop_departing_mule_cargo(*leaving_cs, key,
                                  erase ? "its owner left the world" : "its owner's client restarted");
        // Dead, it comes back at its respawn point, not where it fell (R15-4). After the steps above that read where
        // the body lies (the crate on its back and the mule's cargo go down beside it) and before the character is
        // dropped below.
        respawn_departing_dead(*leaving_cs, key);
        // On a ship's deck, its next login stands it there while the ship is out (boats.inl). Before the helm is left.
        note_departing_deck(*leaving_cs);
        if (leaving_cs->riding_boat || leaving_cs->manning) {
            boat_dismount(*leaving_cs, key, erase ? "its rider left the world" : "its rider's client restarted");
        }
        if (leaving_cs->active_boat && leaving_cs->active_boat->ridden) {
            unboard_boat(*leaving_cs, key, erase ? "its owner left the world" : "its owner's client restarted", false);
        }
        // A ship it had at sea stays there a while, as retail's LogoutDespawnTime keeps it (boats.inl, #1247).
        park_departing_ship(*leaving_cs, key);
    }
    // A party member going away is told to the party while its character is still seated (features/party/net/party_service.h, forget).
    party_service_.forget(key);
    aoc::anticheat::forget_account(key);   // its [Suspect] reports stop counting for the account (anticheat/suspect.h)
    // A trade it was in ends while the character is still seated (features/player_trade/net/trade_service.h, forget; docs/player-trade.md:3458-3459).
    trade_service_.forget(key);
    // A duel it was in ends the same way, while the character is still seated; nothing is sent to the connection that went (features/duels/net/duel_service.h, forget).
    duels_.forget(key);
    resurrection_.forget(key);
    cast_target_capsules_.forget(key);  // a restarted client also needs its capsule export again
    destinies_.forget(key);   // its progress written, its entry dropped (features/destinies)
    sport_fishing_disconnect(key);   // its fish, session and sale (sport_fishing.inl)
    // What the lawless zones' pass owns on it is forgotten, with nothing sent: a relog on this key starts with no effect (the character's
    // session is dropped below), so the pass must put the zone's effects on again instead of believing it still owns them.
    // Also clear any lawless-zone PvP hold so a relog inside a lawless zone receives a fresh zone_enter once bootstrap
    // completes, visibly restoring the HUD/nameplate PvP flag (#1948).
    if (lawless_zones_) lawless_zones_->disconnected(key);
    if (const auto* departing = clients_.find(key); departing && !departing->char_id.empty())
        pvp_flags_.clear_zone_on_disconnect(departing->char_id);
    if (node_wars_) node_wars_->disconnected(key);
    crate_sales_.close(key);         // its open crate sale (crate_sales.inl)
    // A wagon it drove is nobody's to drive again, standing where it was left (docs/caravans.md M7.2): the client that
    // would have to be told is the one that has gone, or starts again.
    caravans_.set_logout_despawn_delay(std::chrono::milliseconds(boat_settings().logout_despawn_ms));
    caravans_.owner_logged_out(key);
    caravans_.forget_connection(key);
    // The caravan events it was in: it comes out of the ones it joined, and the ones it owns go on without it (caravans.inl); the tick seats its owner again once they are back.
    caravan_event_disconnected(key);
    drivers_.retire_key(key);
    auto leaving = aoc::net::forget_connection(clients_, character_states_, character_effects_,
                                               npc_aggro_, native_pc_allocator_, key, erase);
    if (!leaving.character_id.empty()) {
        // Clear online blight decay clock on logout so offline time can never drain Blight, and drop stale death state.
        last_blight_tick_at_.erase(leaving.character_id);
        last_death_kill_credit_.erase(leaving.character_id);
        settled_death_credit_.erase(leaving.character_id);
    }
    // Its own quest spawns (the Helot of The Final Call, a horn it has not blown) go with it, on every departure: they are no
    // one else's, and its next login stands them again from its journal (quest_spawns.inl; docs/starter-quests.md 9.4).
    quest_spawns_forget_character(leaving.character_id);
    // Out of the world events it took part in, nothing sent to it (dynamic_events.inl).
    dynamic_event_disconnected(key);
    // Known by no creature any more: its next meeting with one is a
    // first one, at that creature's gather (world/npc_perception.h).
    npc_detection_.forget_player(key);
    // Nor protected by any guard (world/npc_guards.h).
    npc_protected_.forget_player(key);
    {
        std::lock_guard<std::mutex> lk(gm_spawn_mu_);
        gm_spawners_.erase(key);
    }
    gm_spawn_book_.forget_connection(key);
    {
        std::lock_guard<std::mutex> lk(zone_actor_mu_);
        aoc::net::take_connection(zone_actors_, key);
    }
    if (processing_jobs_) processing_jobs_->forget(key);  // its cached jobs and push state; the store keeps the jobs
    cast_.forget(key);
    world_.forget(key);
    bots_.forget(key);
    party_frame_.forget(key);
    if (citizenship_service_) citizenship_service_->forget(key);
    if (warehouse_service_) warehouse_service_->forget(key);
    if (marketplace_) marketplace_->forget(key);  // its last-opened market (marketplace.inl)
    if (mail_) mail_->forget(key);  // its opened mailbox, header Version and last count (mail.inl)
    friends_exported_.erase(key);
    tutorials_.forget(key);
    chat_ignore_.forget(key);
    mail_pending_items_.erase(key);
    caravan_master_.forget(key);  // its Caravan window (caravan_master.inl)
    caravan_deploy_.forget(key);  // its placement preview (caravan_deploy.inl); the deployables it placed stand, they are its vehicles'
    freehold_planting_.forget(key);  // its Rooting Ball ghost (freehold_planting.inl); the plants it planted stand, they are the estates'
    if (guild_service_) guild_service_->forget(key);
    if (guild_storage_service_) guild_storage_service_->forget(key);
    mod_request_gate_.forget(key);
    if (buy_orders_) buy_orders_->forget(key);
    if (inventory_repository_ && !leaving.character_id.empty()) inventory_repository_->detach(leaving.character_id);
    return leaving;
}

void GameServer::send_control_close_locked(ClientState& cs, const std::string& client_key) {
    if (cs.bot || cs.phase < ClientState::CONNECTED) return;
    // Send both an unreliable control-channel close (processed immediately by UChannel::ReceivedRawBunch
    // regardless of InReliable[0]) and a reliable control-channel close matching the client's own ch=0 close
    // format (EName[255]), so the client tears down its UNetConnection immediately instead of waiting 60s
    // for ConnectionTimeout.
    {
        aoc::protocol::emit::BunchWriter bunch;
        bunch.write_bit(1);  // bControl
        bunch.write_bit(0);  // bOpen
        bunch.write_bit(1);  // bClose
        bunch.write_serialize_int(0, 15);  // CloseReason = Destroyed (0)
        bunch.write_bit(0);  // bIsReplicationPaused
        bunch.write_bit(0);  // bReliable
        bunch.write_sip(0);  // ChIndex = 0 (Control)
        bunch.write_bit(0);  // bHasPackageMapExports
        bunch.write_bit(0);  // bHasMustBeMappedGUIDs
        bunch.write_bit(0);  // bPartial
        bunch.write_serialize_int(0, ue5::kBunchDataBitsMax);  // BunchDataBits = 0
        (void)send_bunch_packet_locked(cs, client_key, cs.addr, bunch.data(), bunch.bit_pos(), /*read_back=*/false);
    }
    {
        const uint32_t next_ch0_seq = [&]() -> uint32_t {
            const auto it = cs.last_outgoing_reliable_chseq.find(0);
            if (it != cs.last_outgoing_reliable_chseq.end() && it->second != 0)
                return static_cast<uint32_t>((it->second + 1) & 0x3FFu);
            return static_cast<uint32_t>(cs.reliable_seq & 0x3FFu);
        }();
        aoc::protocol::emit::BunchWriter bunch;
        bunch.write_bit(1);  // bControl
        bunch.write_bit(0);  // bOpen
        bunch.write_bit(1);  // bClose
        bunch.write_serialize_int(0, 15);  // CloseReason = Destroyed (0)
        bunch.write_bit(0);  // bIsReplicationPaused
        bunch.write_bit(1);  // bReliable
        bunch.write_sip(0);  // ChIndex = 0 (Control)
        bunch.write_bit(0);  // bHasPackageMapExports
        bunch.write_bit(0);  // bHasMustBeMappedGUIDs
        bunch.write_bit(0);  // bPartial
        bunch.write_serialize_int(next_ch0_seq, 1024);  // ChSequence (10 bits)
        bunch.write_bit(1);  // ChName.bIsHardcoded
        bunch.write_sip(255);  // EName = 255 (Control)
        bunch.write_serialize_int(0, ue5::kBunchDataBitsMax);  // BunchDataBits = 0
        (void)send_bunch_packet_locked(cs, client_key, cs.addr, bunch.data(), bunch.bit_pos(), /*read_back=*/false);
    }
}

bool GameServer::dead_departure_respawn_off() {
    static const bool off = aoc::config::dev_settings::flag("AOC_DEAD_DEPARTURE_RESPAWN_OFF");   // read once per process
    return off;
}

void GameServer::respawn_departing_dead(ClientState& cs, const std::string& key) {
    if (dead_departure_respawn_off()) return;
    emberspring_.respawn_on_departure(cs, key);
}

void GameServer::hold_dead_respawn(ClientState& cs, const std::string& key, bool dead) {
    if (dead_departure_respawn_off()) return;
    // Alive with nothing held, the pass almost every keepalive is: no snapshot taken.
    if (!dead && !cs.dead_respawn_hold) return;
    emberspring_.hold_dead_respawn(cs, key);
}

void GameServer::write_departing_position(const aoc::net::Departure& leaving) {
    if (leaving.character_id.empty()) return;
    if (position_writer_.flush_now(leaving.character_id))
        spdlog::debug("[Position] {} left; its position is stored", leaving.character_id);
    else
        spdlog::warn("[Position] {} left; its position could not be stored yet", leaving.character_id);
    // The last beat is up to kPlaytimeBeat old: queue one more off the game thread so the session ends at departure.
    playtime_writer_.submit_one(leaving.character_id);
}

void GameServer::reap_idle_connections() {
    const auto now = std::chrono::steady_clock::now();
    if (now - last_reap_ < kReapInterval) return;
    last_reap_ = now;
    if (now - last_playtime_beat_ >= kPlaytimeBeat) {
        last_playtime_beat_ = now;
        playtime_writer_.submit(character_states_.persistent_ids());
    }
    entry_tickets_.purge();
    // One line a minute, and only when something was turned away since the last (PLAN 1.4): the handshake's
    // counters and the gate's, never a datagram or a token.
    bool minute_due = false;
    if (now - last_gate_report_ >= std::chrono::minutes(1)) {
        last_gate_report_ = now;
        minute_due = true;
        // What each account tripped since the last minute (anticheat/suspect.h) goes to the account system; dropped when that is off, so the table does not fill.
        // The development account has no one to show it to.
        {
            const auto counts = aoc::anticheat::take_account_counts();
            if (session_watch_ && session_watch_->suspects_enabled() && !counts.empty()) {
                std::vector<aoc::accounts::SessionWatch::SuspectCount> out;
                for (const auto& count : counts)
                    if (count.account != aoc::accounts::kDevAccountId) out.push_back({count.account, aoc::anticheat::kind_name(count.kind), count.events});
                if (!out.empty()) session_watch_->note_suspects(std::move(out));
            }
        }
        const auto& hs = handshake_.stats();
        // The tunnel's own counters (net/connection/udp_tunnel.h), only when there is a table: what its receive path
        // dropped, never a datagram or an address.
        std::string tunnel_part;
        uint64_t tunnel_total = 0;
        if (tunnels_) {
            const auto& ts = tunnels_->stats();
            const uint64_t unknown_conn = ts.unknown_conn.load(), bad_tag = ts.bad_tag.load(), replayed = ts.replayed.load(),
                           too_old = ts.too_old.load(), oversize = ts.oversize.load(), rate_limited = ts.rate_limited.load(),
                           plaintext_refused = ts.plaintext_refused.load(), stale_send = ts.stale_send.load(),
                           source_limited = ts.source_limited.load(), malformed = ts.malformed.load();
            tunnel_total = unknown_conn + bad_tag + replayed + too_old + oversize + rate_limited + plaintext_refused +
                           stale_send + source_limited + malformed;
            tunnel_part = fmt::format(" | tunnel: open={} unknown-conn={} bad-tag={} replayed={} too-old={} oversize={} "
                                      "rate={} plaintext-refused={} stale-send={} source-limited={} malformed={}",
                                      tunnels_->open_count(), unknown_conn, bad_tag, replayed, too_old, oversize,
                                      rate_limited, plaintext_refused, stale_send, source_limited, malformed);
        }
        const uint64_t total = hs.turned_away() + gate_stats_.turned_away() + tunnel_total;
        if (total != last_gate_reported_total_) {
            last_gate_reported_total_ = total;
            spdlog::info("[Handshake] challenges={} acks={} resent={} | turned away: rate={} malformed={} "
                         "no-ticket={} (unknown={} expired={} wrong-char={} wrong-acct={} spent={}) ticket-cap={} budget={} "
                         "stale={} no-ext={} cookie={} redeem={} replayed={} | gate: tunnel-range={} "
                         "short={} unknown-source={} custom-field={}{}",
                         hs.challenges_sent.load(), hs.acks_sent.load(), hs.acks_resent.load(),
                         hs.rate_limited.load(), hs.malformed.load(), hs.initial_refused.load(),
                         hs.initial_by_verdict[1].load(), hs.initial_by_verdict[2].load(),   // Unknown, Expired
                         hs.initial_by_verdict[3].load(), hs.initial_by_verdict[4].load(),   // WrongCharacter, WrongAccount
                         hs.initial_by_verdict[5].load(), hs.ticket_throttled.load(),        // Spent
                         hs.challenge_budget.load(), hs.response_stale.load(), hs.response_malformed.load(),
                         hs.response_bad_cookie.load(), hs.response_bad_ticket.load(), hs.response_replayed.load(),
                         gate_stats_.tunnel_range.load(), gate_stats_.short_datagram.load(),
                         gate_stats_.unknown_source.load(), gate_stats_.wrong_custom_field.load(), tunnel_part);
        }
    }
    // Tunnels first, and before client_mu_: expire takes the table's lock, and the order is client_mu_ -> tunnels_mu_
    // only (never the other way). A closed tunnel's virtual address will never be heard from again.
    std::vector<sockaddr_in> expired_tunnels;
    if (tunnels_) tunnels_->expire(now, &expired_tunnels);
    std::vector<aoc::net::Departure> gone;
    {
        std::lock_guard<std::mutex> lk(client_mu_);
        if (telemetry_.on(aoc::telemetry::Family::Positions)) telemetry_positions();
        // The operator's design overrides (features/live_rates, world.design_overrides), when the poller has published a new set: the
        // ability, damage and effect catalogs, and the creature-loot and stat data copies a kill rolls, are patched in place here, under
        // the lock every reader of them holds (the receive and the combat thread). Nothing is ever published in replay mode.
        // `combo_flags_` copied the effects' durations at its first use, `road_effects_` the road buffs' magnitudes: both are rebuilt
        // from the patched records at their next use (a mount already on a road keeps its bonus until it changes road).
        if (const auto wanted = aoc::live_rates::take_design_overrides()) {
            const auto [loot, stats] = loot_override_copies(*wanted);
            if (catalogs_.apply_design_overrides(config_.design_directory, *wanted, loot, stats)) {
                combo_flags_.reset();
                road_effects_.clear();
            }
        }
        // A move_* live rate changed (features/live_rates): every sheet and every mount's speed is sent again with it, now. A mount on
        // its way out or dead is left alone, as update_mount_road leaves it.
        if (aoc::live_rates::take_speed_change()) {
            character_states_.refresh_sheets();
            for (auto& [key, cs] : clients_)
                if (cs.active_mount && !cs.bot && !cs.active_mount->dissolving_until && !cs.active_mount->vitals.dead)
                    set_mount_speed(cs, key, *cs.active_mount, mount_speed(*cs.active_mount));
        }
        const bool replay_active = replay_active_.load();
        for (const auto& virt : expired_tunnels) {
            const std::string key = addr_key(virt);
            auto* cs = clients_.find(key);
            if (!cs) continue;
            if (arm_combat_logout_linger(*cs, key, now)) {
                cs->closed_by_client = true;
                continue;
            }
            auto leaving = forget_connection_locked(key, true);   // the idle reap's own teardown, just below
            spdlog::info("[GameServer] Client {} lost its tunnel: {}, record erased", key,
                         leaving.character_id.empty() ? std::string("no character in the world")
                                                      : leaving.character_id + " taken out of the world");
            gone.push_back(std::move(leaving));
        }
        // Once a minute every connected account is asked about again (SessionWatch::note_probation): its probation facts stay known and fresh while it plays, however
        // long it goes without trading, and are not forgotten after an hour of idling.
        if (minute_due && session_watch_ && session_watch_->probation_enabled())
            for (const auto& [key, client] : clients_)
                if (!client.bot && client.account != aoc::accounts::kDevAccountId) session_watch_->note_probation(client.account);
        // An account the account system has banned or suspended (features/accounts/net/session_watch.h) leaves the world: its
        // connections are dropped, as an idle one is. The client is not told (the layout of the kick text is not known, probe P2); it
        // sees the connection time out.
        if (session_watch_) {
            // Response redemption holds this same client_mu_: consumed revocations cannot admit a new connection afterward.
            for (const auto& notice : session_watch_->take_revocations()) {
                // account.set_status announces an account-wide revoke with a nil session (storage/postgres/schema.h:4841).
                if (notice.session == "00000000-0000-0000-0000-000000000000")
                    entry_tickets_.revoke_account(aoc::accounts::canonical_account_id(notice.account));
                else
                    entry_tickets_.revoke_session(notice.session);
            }
            for (const auto& account : session_watch_->take_inactive()) {
                entry_tickets_.revoke_account(account);
                std::vector<std::string> held;
                for (const auto& [key, client] : clients_)
                    if (client.account == account || aoc::gm_tools::same_chat_account(client.account, account)) held.push_back(key);
                for (const auto& key : held) {
                    if (auto* cs = clients_.find(key)) send_control_close_locked(*cs, key);
                    auto leaving = forget_connection_locked(key, true);
                    spdlog::info("[GameServer] {} kicked: account {} is banned or suspended; {}", key, account,
                                 leaving.character_id.empty() ? std::string("no character in the world")
                                                              : leaving.character_id + " taken out of the world");
                    gone.push_back(std::move(leaving));
                }
            }
        }
        for (auto& [key, cs] : clients_) {
            if (cs.bot || cs.closed_by_client || cs.gm_disconnect_requested || cs.gm_idle_exempt
                || cs.logout_linger.active())
                continue;
            if (now - cs.last_activity > aoc::net::idle_limit(cs, replay_active) && cs.pvp_combat.active(now)
                && arm_combat_logout_linger(cs, key, now)) {
                cs.closed_by_client = true;
            }
        }
        for (const auto& key : aoc::net::expired_connections(clients_, replay_active, now)) {
            auto* cs = clients_.find(key);
            const auto idle = std::chrono::duration_cast<std::chrono::seconds>(now - cs->last_activity);
            const auto limit = aoc::net::idle_limit(*cs, replay_active);
            const bool closed_by_client = cs->closed_by_client;
            const bool kicked_by_gm = cs->gm_disconnect_requested;
            const bool lingered = cs->logout_linger.active();
            if (kicked_by_gm) send_control_close_locked(*cs, key);
            auto leaving = forget_connection_locked(key, true);
            const std::string who = leaving.character_id.empty()
                ? std::string("no character in the world")
                : leaving.character_id + " taken out of the world";
            // A client that closed on ch 0 is not idle -- it told us
            // (`aoc::net::closes_connection`, `ClientState::closed_by_client`)
            // -- so it gets its own line instead of "timed out", which
            // misreported every one of the 20 observed closes before this
            // (docs/open-defects.md, "The client's own close").
            if (kicked_by_gm) {
                spdlog::info("[GameServer] Client {} disconnected by a GM: {}, record erased", key, who);
            } else if (lingered) {
                spdlog::info("[GameServer] Client {} combat-logout linger ended: {}, record erased", key, who);
            } else if (closed_by_client) {
                spdlog::info("[GameServer] Client {} closed the connection: {}, record erased",
                             key, who);
            } else {
                spdlog::info("[GameServer] Client {} timed out ({}s idle, limit={}s): {}, record erased",
                             key, idle.count(), limit.count(), who);
            }
            gone.push_back(std::move(leaving));
        }
    }
    for (const auto& leaving : gone) {
        write_departing_position(leaving);
        if (live_world_) live_world_->on_client_disconnected(leaving.key);
    }
}

void GameServer::run_loop() {
    uint8_t buf[65536];
    sockaddr_in client_addr{};

    spdlog::info("[GameServer] Receive loop started ({})",
                 is_relay_mode() ? "RELAY" : "EMULATION");
    // Packets are handled here under client_mu_, so a wait on Postgres stalls the combat pass too (wait_ledger.h).
    aoc::storage::pg::watch_waits(&aoc::metrics::g_metrics.game_thread_db, "receive");

    while (running_) {
#ifdef _WIN32
        int addr_len = sizeof(client_addr);
        int recv_len = recvfrom(sock_, reinterpret_cast<char*>(buf), sizeof(buf), 0,
                                reinterpret_cast<sockaddr*>(&client_addr), &addr_len);
#else
        socklen_t addr_len = sizeof(client_addr);
        int recv_len = recvfrom(sock_, buf, sizeof(buf), 0,
                                reinterpret_cast<sockaddr*>(&client_addr), &addr_len);
#endif
        if (recv_len <= 0) {
            // On recv timeout, send keepalives to connected clients -- the
            // combat thread's own drain does both when the inbound queue is
            // on (`drain_inbound_until`).
            if (!is_relay_mode() && !inbound_queued_) {
                send_periodic_keepalives();
                reap_idle_connections();
                drivers_.join_finished();
            }
            continue;
        }

        // arise_udp_*_total{direction="in"} (features/metrics): counted before classify_ingress, so a datagram that is
        // then dropped is a packet received all the same.
        aoc::metrics::g_metrics.udp_in_packets.fetch_add(1, std::memory_order_relaxed);
        aoc::metrics::g_metrics.udp_in_bytes.fetch_add(static_cast<uint64_t>(recv_len), std::memory_order_relaxed);

        uint64_t seq = ++pkt_c2s_;

        // What this datagram is (net/connection/tunnel_io.h): a tunnel's is decrypted in place and everything below
        // sees the INNER datagram under its virtual 240.0.x.y address; ciphertext is never dumped or parsed. Relay mode
        // is untouched. Without a table every datagram is plaintext, as in replay mode.
        const bool relay = relay_active_.load() || is_relay_mode();
        uint8_t* data = buf;
        size_t len = static_cast<size_t>(recv_len);
        auto kind = aoc::net::Ingress::Kind::Plaintext;
        if (!relay) {
            const auto in = aoc::net::classify_ingress(tunnels_, require_tunnel_, buf, len, client_addr);
            kind = in.kind;
            if (kind == aoc::net::Ingress::Kind::Tunnel) {
                data = in.data;
                len = in.len;
                client_addr = in.addr;
            } else if (kind == aoc::net::Ingress::Kind::Dropped && tunnels_ && require_tunnel_ &&
                       !(recv_len > 0 && buf[0] == aoc::net::udp_tunnel::kVersion)) {
                // A refused plaintext datagram: the source address only, never a byte of it (it may carry a token).
                const uint64_t n = tunnels_->stats().plaintext_refused.load(std::memory_order_relaxed);
                if (aoc::net::log_this_one(n))
                    spdlog::info("[Tunnel] plaintext from {} refused: this server requires the tunnel ({} such)",
                                 addr_key(client_addr), n);
            }
        }
        const bool delivered = kind != aoc::net::Ingress::Kind::Dropped;

        // The wire trace -- this line, DATA, the bunch header, bits and
        // hex, the ack and keepalive echoes -- is `trace`, not `info`.
        // At info it was five to six formatted lines per packet, 145 a
        // second in play, 87 MB an hour, each flushed to disk on the
        // thread that holds `client_mu_`; the decoders in
        // src/protocol/tools that read these lines run with
        // `--log-level trace` (protocol notes).
        // A handshake datagram carries the entry token (Initial and Response, ext+54): no dump, no proxy log.
        // Nothing is formatted unless a line is going to be written: the key and the hex dump are arguments, and
        // arguments are evaluated whether or not the level is on.
        // Behind the decrypt: a tunnel's datagram is dumped as the inner one under its virtual key, and a dropped
        // one (ciphertext that did not authenticate, a refused plaintext datagram) not at all.
        const bool handshake_datagram = delivered && ue5_hs::is_handshake_datagram(data, len);
        const bool tracing = delivered && spdlog::should_log(spdlog::level::trace);
        const bool proxying = delivered && !handshake_datagram && ProxyLogger::instance().enabled();
        if (tracing || proxying) {
            const std::string remote = addr_key(client_addr);
            if (tracing) {
                spdlog::trace("[GameServer] << C>S #{} from {} {}B", seq, remote, len);
                if (!handshake_datagram)
                    spdlog::trace("[GameServer]    hex: {}", ue5::hex_dump(data, len, 512));
            }
            if (proxying)
                ProxyLogger::instance().log_udp("C>S", remote, data, len, "");
        }

        if (relay) {
            // ── RELAY MODE ──────────────────────────────────────
            // Also log as handshake parse for analysis
            ue5_hs::HandshakePacket hpkt;
            if (ue5_hs::parse(buf, static_cast<size_t>(recv_len), hpkt) && hpkt.is_handshake) {
                spdlog::info("[GameServer] RELAY C>S Handshake type={} ({}) count={} netVer=0x{:08x}",
                             hpkt.packet_type,
                             hpkt.packet_type == 0 ? "Initial" :
                             hpkt.packet_type == 2 ? "Response" :
                             hpkt.packet_type == 3 ? "Ack" : "?",
                             hpkt.sent_count, hpkt.network_version);
                if (hpkt.has_custom_ext)
                    spdlog::info("[GameServer] RELAY   CharID={}", hpkt.char_id);
            } else if (!hpkt.is_handshake) {
                spdlog::info("[GameServer] RELAY C>S Data {}B", recv_len);
            }
            {
                std::lock_guard<std::mutex> lk(client_mu_);
                last_client_addr_ = client_addr;
                client_known_ = true;
            }
            int sent = sendto(upstream_sock_,
                              reinterpret_cast<const char*>(buf),
                              recv_len, 0,
                              reinterpret_cast<sockaddr*>(&upstream_addr_),
                              sizeof(upstream_addr_));
            if (sent <= 0) {
                spdlog::warn("[GameServer] Forward FAILED");
            } else {
                spdlog::info("[GameServer]    -> forwarded {}B upstream", sent);
            }
        } else {
            // ── EMULATION MODE ──────────────────────────────────
            // The plaintext path. A source in 240.0.0.0/4 is the tunnel's virtual range (net/connection/
            // udp_tunnel.h): no real client has one, so a datagram that ARRIVES from it on this socket is forged.
            // (A tunnelled client's decrypted datagrams reach handle_packet with such an address too: they are
            // Kind::Tunnel, and only plaintext is refused.)
            if (!delivered) {
                // Dropped by the tunnel table or refused in require mode: counted there, nothing more to do.
            } else if (kind == aoc::net::Ingress::Kind::Plaintext && aoc::net::from_tunnel_range(client_addr)) {
                const uint64_t n = ++gate_stats_.tunnel_range;
                if (aoc::net::log_this_one(n))
                    spdlog::info("[Gate] plaintext from the tunnel range {} dropped ({} such)", addr_key(client_addr), n);
            } else if (inbound_queued_) {
                // Handled on the combat thread, between its passes (net/connection/inbound_queue.h): this thread
                // only reads, so the socket's buffer never fills behind a wait for client_mu_.
                if (!inbound_.push(data, len, client_addr, handshake_datagram)) {
                    aoc::metrics::g_metrics.udp_in_queue_dropped.fetch_add(1, std::memory_order_relaxed);
                    if (aoc::net::log_this_one(inbound_.dropped()))
                        spdlog::warn("[GameServer] inbound queue full: a datagram from {} dropped ({} such)",
                                     addr_key(client_addr), inbound_.dropped());
                }
            } else {
                // A packet that makes a decoder throw is dropped and counted ([Suspect] malformed), not allowed to end the
                // receive loop, and with it the server for everyone (docs/anticheat.md, "Transport").
                try {
                    handle_packet(data, len, client_addr);
                } catch (const std::exception& error) {
                    aoc::anticheat::report(aoc::anticheat::Kind::malformed, addr_key(client_addr), error.what());
                } catch (...) {
                    aoc::anticheat::report(aoc::anticheat::Kind::malformed, addr_key(client_addr), "exception that is not a std::exception");
                }
            }
            // After the packet, not before: one that arrives just as its
            // connection runs out still counts as a sign of life. Here as
            // well as on the timeout above, because one client playing is
            // enough to keep `recvfrom` from ever timing out -- for the
            // idle reaper below and for send_periodic_keepalives, which
            // the same traffic used to starve for every other
            // connection (see its comment).
            if (!inbound_queued_) {
                send_periodic_keepalives();
                reap_idle_connections();
                drivers_.join_finished();
            }
        }
    }
    spdlog::info("[GameServer] Client loop ended");
}

void GameServer::drain_inbound_until(std::chrono::steady_clock::time_point deadline) {
    // The rest between two combat passes, spent on the socket's datagrams (net/connection/inbound_queue.h): each as
    // soon as the receive thread queues it, and at least one round when the pass already ran past `deadline`. Outside
    // client_mu_: handle_packet and the two upkeeps take it themselves, and std::mutex is not recursive.
    do {
        const auto round_started = std::chrono::steady_clock::now();
        // Half of the combat thread's time with ~200 players (live, 2026-11-21), outside every pass: counted as the
        // `inbound` and `upkeep` parts (features/metrics/data/tick_profile.h).
        auto part_started = round_started;
        uint64_t dropped = 0;
        auto batch = inbound_.take_all(&dropped);
        for (auto& datagram : batch) {
            // As on the receive thread: a packet that makes a decoder throw is dropped and counted ([Suspect]
            // malformed), not allowed to end the loop, and with it the server for everyone (docs/anticheat.md).
            handling_received_at_ = datagram.received;   // the movement gates' wall clock (movement_wall)
            try {
                handle_packet(datagram.bytes.data(), datagram.bytes.size(), datagram.from);
            } catch (const std::exception& error) {
                aoc::anticheat::report(aoc::anticheat::Kind::malformed, addr_key(datagram.from), error.what());
            } catch (...) {
                aoc::anticheat::report(aoc::anticheat::Kind::malformed, addr_key(datagram.from),
                                       "exception that is not a std::exception");
            }
            handling_received_at_ = {};
        }
        // A full queue dropped the newest datagrams: what came after them is a gap of unknown path to every gate -- if OUR loop was late (a stall of
        // 2026-11-17 filled the queue; drops_hide_a_path). A flood with an on-time loop re-anchors nobody. Counted once the datagrams before the loss
        // are handled, so the next ones are the ones that are anchored again (judge_movement, judge_vehicle).
        // Only this take's loss snapshot belongs here: a handler stall can fill and overflow the next queued batch.
        {
            const auto loop_gap = last_drain_start_ == std::chrono::steady_clock::time_point{}
                                      ? std::chrono::steady_clock::duration::zero()
                                      : round_started - last_drain_start_;
            const double loop_gap_s = std::chrono::duration<double>(loop_gap).count();
            if (aoc::anticheat::drops_hide_a_path(dropped != inbound_drops_seen_, loop_gap_s)) ++inbound_drop_epoch_;
            if (loop_gap >= aoc::net::kStallCreditThreshold) {
                std::lock_guard<std::mutex> lock(client_mu_);
                const size_t credited = aoc::net::credit_stall_activity(clients_, loop_gap, round_started);
                if (credited > 0)
                    spdlog::warn("[GameServer] Receive loop stalled for {:.1f}s; credited idle window for {} connection(s)",
                                 loop_gap_s, credited);
            }
            inbound_drops_seen_ = dropped;
            last_drain_start_ = round_started;
        }
        part_started = server_load_.between(aoc::metrics::TickPart::Inbound, part_started);
        send_periodic_keepalives();
        reap_idle_connections();
        // The connect sequencers, ticked here instead of on a thread each (ConnectionDrivers::set_ticked): the
        // map-load keepalives, the bootstrap's paced rows, the 200 ms heartbeat.
        drivers_.tick_all(std::chrono::steady_clock::now());
        drivers_.join_finished();   // a reconnect's old driver, handed over by handle_game_data (`retire`)
        server_load_.between(aoc::metrics::TickPart::Upkeep, part_started);
    } while (running_ && inbound_.wait_until(deadline));
}

#endif  // AOC_GS_IN(4)
// The out-of-line members of the fragments (features/combat/net/game_server_combat.cpp,
// net/game_server/game_server_inbound.cpp, features/inventory/net/game_server_inventory.cpp) are their own
// translation units since 2026-10-17 (SERVER_SOURCES, CMakeLists.txt); each includes game_server.h itself.
