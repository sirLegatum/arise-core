// Out-of-line GameServer members split from game_server_abilities.inl (#35 phase B).
#include "net/game_server/game_server.h"   // first: winsock order on Windows
#include "net/connection/server_branch.h"
#include "abilities/shared_cooldown.h"
#include "abilities/refunded_switches.h"
#include "abilities/ability_montage_tail_policy.h"
#include "protocol/emit/world_clock_codec.h"
#include "net/connection/predicted_use_end.h"
#include "protocol/tools/replay_property_patcher.h"
#include "net/game_server/player_moving.h"
#include "features/combat/data/character_interrupt_probe.h"


// The answer the client waits for: the ability enters
// ReplicatedActiveAbilities, so its predicted instance is bound instead
// of being dropped as unsynced. Still a probe, hence the switch.
// ServerEndAbility: the client is done with what it started, so the
// confirmation comes back out of the array. Leaving it there is what made
// every later ability do nothing at all -- no failure, no log line, the
// client simply never starts a second one (docs/abilities.md).
/// How fast this character plays that ability's montage.
///
/// Measured, not modelled: the client logs the rate it plays at, and the
/// rate it starts from -- `InPlayRate` -- is the speed stat that
/// `AbilityDefinition::speed_source` names. `Mage_Blink` and
/// `Mage_MagmaField` both came out of a 75.1% sheet at 0.750558.
///
/// The client then applies something further per ability: Blink kept
/// 0.750558, Magma Field went to 0.640506, a factor of 0.8534. That
/// factor is not in the montage asset -- searched, byte for byte -- and
/// not a plain float in the ability record either, so it is not read
/// here. `kSlowestMeasuredScale` is what is done about it, below.
/// `ReplicatedProgressInfo.CastDuration`: the cast phase in the montage's
/// own seconds, which the client divides by the rate it is playing at.
///
/// Measured on `Mage_MagmaField`, three values, same character, same
/// montage:
///
///     0.0     the cast bar never moves and the client never branches;
///             the server's own jump is all that ends the cast
///     1.0     the bar fills and the client branches after 1.599, 1.653
///             and 1.663 s -- 1.0 / 0.6405 plus latency -- while the
///             montage needs 3.02, so the animation runs on past it
///     1.9324  the montage's own `AoCProgressEnd`: the client branches at
///             3.007 s, and the server's check reads back a play rate of
///             0.643 against an actual 0.6405
///
/// This diverges from the captures and the divergence is not explained.
/// Retail sends 0.0 for `Mage_Frostbolt`, `General_Sprint` and an NPC's
/// alert, all at `AnimationIndex 0`, and 1.0 for `Mage_MagmaField` at
/// `AnimationIndex 4`. Frostbolt branches on its own either way, so only
/// Magma Field decides it here -- and for Magma Field 0.0 is a cast bar
/// that hangs. Sending what makes the client behave beats sending what a
/// capture of a different animation step carries, until there is a
/// capture of this one.
float GameServer::cast_duration_for(const aoc::abilities::AbilityDefinition* definition,
                        int32_t animation_index) {
    if (!definition) return 0.0f;
    const auto* record = timing_catalog().find(definition->name);
    if (!record) return 0.0f;
    return record->for_step(animation_index).cast_end;
}


/// Evaluates FAoCAbilityRecordBase::DynamicCastDuration (client type layout)
/// for the casting character when set (e.g., Mage_MagmaField: 1.0s with Pyromania, 2.0s base),
/// falling back to the montage's AoCProgressEnd when absent or non-positive.
float GameServer::cast_duration_for(const std::string& client_key,
                        const aoc::abilities::AbilityDefinition* definition,
                        int32_t animation_index) {
    if (definition && !definition->dynamic_cast_duration.empty()) {
        if (const auto state = character_states_.snapshot(client_key)) {
            const double evaluated = character_states_.evaluate_expression(
                state->identity.id, definition->dynamic_cast_duration,
                "dynamic cast duration of " + definition->name);
            if (std::isfinite(evaluated) && evaluated > 0.0) return static_cast<float>(evaluated);
        }
    }
    return cast_duration_for(definition, animation_index);
}


/// The caster's own speed stat, before any montage's scale.
///
/// This is what goes on the wire. Retail's `FReplicatedAbilityInfo`
/// carries 0.8883116841316223 for `Mage_Frostbolt` and the identical
/// number for `Mage_MagmaField` (pcaps/mage_combat_ability_rotation), and
/// the two montages do not play at the same speed -- so the field is the
/// caster's stat and not the rate the montage ends up running at. The
/// client scales it itself: its own `PlayMontage_Local` reports
/// `InPlayRate 0.750558, FinalPlayRate 0.640506` for Magma Field and
/// `0.612794` for Frostbolt, one input and two outputs. Sending the
/// already-scaled number made it scale twice -- our jump came back as
/// `InPlayRate 0.640506, FinalPlayRate 0.513379`, a fifth too slow.
///
/// Which stat is the record's own `SpeedMultiplierSource`, and it is the
/// client's `GetAnimPlayRate` case for case (design generator):
/// AttackSpeed is PhysicalSpeed, CastSpeed is MagicalSpeed, MaxSpeed is
/// the larger of the two, Movespeed is MoveSpeedMult, and NONE is one.
/// All 22 weapon combos are MaxSpeed -- every class's basic attack --
/// and answering one for them ran every swing at the bare montage while
/// the client logged them at 0.758 and 0.761, the larger of the sheet's
/// two speeds at the two loadouts it was played on.
double GameServer::cast_speed_stat(const std::string& client_key,
                       const aoc::abilities::AbilityDefinition* definition) {
    if (!definition) return 1.0;
    const auto& source = definition->speed_source;
    if (source != "attack" && source != "cast" && source != "max" && source != "move")
        return 1.0;
    // The use in progress keeps the rate it started at (`use_speed`).
    if (const auto* client = clients_.find(client_key);
        client && client->use_ability == definition->id && client->use_speed > 0)
        return client->use_speed;
    const auto snapshot = character_states_.snapshot(client_key);
    if (!snapshot) return 1.0;
    const auto sheet = [&](uint64_t stat) {
        const auto it = std::find_if(snapshot->sheet_stats.begin(), snapshot->sheet_stats.end(),
                                     [&](const auto& value) { return value.stat_id == stat; });
        return it == snapshot->sheet_stats.end() || !(it->value > 0) ? 1.0 : double(it->value);
    };
    if (source == "attack") return sheet(kPhysicalSpeedStat);
    if (source == "cast") return sheet(kMagicalSpeedStat);
    if (source == "move") return sheet(kMoveSpeedStat);
    return std::max(sheet(kPhysicalSpeedStat), sheet(kMagicalSpeedStat));
}


/// The speed the montage actually runs at, which is what a schedule needs.
///
/// Derived from the montage, not measured: `AbilityTiming::play_rate`
/// takes the character's speed stat and the montage's own `AoCAnimEnd`
/// and lock windows and answers what the client's `PlayMontage_Local`
/// logs as `FinalPlayRate`, to a hundredth of a percent across every
/// montage the log holds (docs/montage-play-rate-formula.md). A montage
/// the export has no record of runs at the bare stat, and says so once.
///
/// Which animation this is decides the montage: a combo plays a different
/// one per swing and each has its own rate.
double GameServer::montage_speed(const std::string& client_key,
                     const aoc::abilities::AbilityDefinition* definition,
                     int32_t animation) {
    if (!definition) return 1.0;
    const auto speed = cast_speed_stat(client_key, definition);
    const auto* timing = timing_catalog().find(definition->name);
    if (!timing) {
        if (guessed_rates_.insert(definition->name).second)
            spdlog::warn("[Combat] {} has no montage timing; it runs at the bare speed stat "
                         "and its hits land at once", definition->name);
        return speed;
    }
    return timing->for_step(animation).play_rate(speed);
}


/// How long this use holds the character, on the wall clock.
///
/// The gate is `AoCAnimEnd` in montage seconds; on the wall it is that
/// marker through the same clock every notify is read on -- lock windows
/// at one, the rest at the derived rate, and the cast's jump counted in
/// (`AbilityTiming::at_wall`). Zero for a montage the export does not
/// cover, which frees the character at once, as before.
double GameServer::animation_seconds(const std::string& client_key,
                         const aoc::abilities::AbilityDefinition* definition,
                         int32_t animation) {
    if (definition && instant_use_choice(client_key, *definition)) return 0;
    const auto* timing = definition ? timing_catalog().find(definition->name) : nullptr;
    if (!timing) return 0.0;
    const auto step = timing->for_step(animation);
    if (!(step.gate() > 0)) return 0.0;
    const auto rate = montage_speed(client_key, definition, animation);
    const auto resume = cast_sections().resume_at(definition->name, animation);
    return step.at_wall(step.gate(), rate, resume);
}


/// The NetGUID this server gives a montage asset, minted once and kept.
///
/// Static, path-exported objects carry odd object ids -- every one in the
/// captures does, ours and retail's alike (0xcdb36e974a9590c5 for Magma
/// Field's montage, 0xfd15bc0d5f627219 for Frostbolt's) -- while the
/// dynamic blocks this server hands out are even by construction
/// (protocol/net_guid_allocator.h). Two ids per asset: the object and the
/// package it lives in, which an export chain needs both of.
///
/// The band starts far above anything `NetGuidAllocator` will reach: its
/// blocks begin at 0x01000000 and grow 256 at a time, so 0x2000000001 is
/// out of its way for any plausible number of players.
std::pair<uint64_t, uint64_t> GameServer::montage_asset_ids(const std::string& name) {
    static constexpr uint64_t kBase = 0x2000000001ULL;
    const auto it = montage_asset_ids_.find(name);
    if (it != montage_asset_ids_.end()) return it->second;
    const auto slot = montage_asset_ids_.size();
    const std::pair<uint64_t, uint64_t> ids{kBase + 4 * slot, kBase + 4 * slot + 2};
    montage_asset_ids_[name] = ids;
    return ids;
}


/// Makes sure this client can resolve that montage, and says how.
///
/// Returns the reference to put in `FReplicatedAbilityInfo::Montage`, or
/// an empty one when the asset cannot be exported -- 4 of the game's 1876
/// montages have no readable package path, and a reference to an asset
/// the client was never given is worse than none.
///
/// The reference is the bare object id: server id and randomizer stay
/// zero. That is not a simplification, it is what retail sends, and the
/// split is visible inside a single item. Decoded out of
/// `pcaps/mage_combat_ability_rotation.zip` (magma_field, frostbolt):
///
///     Montage     (0xcdb36e974a9590c5, 0, 0)   Magma Field
///     Montage     (0xfd15bc0d5f627219, 0, 0)   Frostbolt
///     Montage     (0x8137c9abce4a0be1, 0, 0)   Sprint
///     Instigator  (804834, 36, 2048669115)     the caster, same item
///     Targets[0]  (774402, 36, 2048669115)     the struck component
///
/// Every montage id is odd and carries zeros; every actor id is even and
/// carries the owner's triple. Odd-and-zero is what a static, path-named
/// object looks like on this wire, the way `FNetworkGUID::IsStatic()` is
/// the low bit in stock UE. This server minted a static id and then
/// dressed it as a dynamic one, which is the reference the client was
/// asked to resolve when its jump was refused.
aoc::protocol::emit::ObjectReference GameServer::montage_reference(
        ClientState& cs, const sockaddr_in& addr, const std::string& client_key,
        const aoc::abilities::CastSectionCatalog::Montage& montage) {
    namespace emit = aoc::protocol::emit;
    if (!montage.exportable()) return {};
    const auto [object_id, package_id] = montage_asset_ids(montage.name);
    const emit::ObjectReference reference{object_id, 0, 0};
    if (cs.montages_exported.count(montage.name)) return reference;
    // Two levels, the shape `pc_emitter.cpp` already sends for an asset
    // in a content package: the object named inside its package, the
    // package named by its full path. `ExportEntry::asset` leaves the
    // server id and the randomizer at zero on its own; the export and the
    // reference have to agree, so neither is filled in here.
    auto entry = emit::ExportEntry::asset(object_id, montage.name);
    entry.has_checksum = true;
    auto outer = emit::ExportEntry::asset(package_id, montage.path);
    outer.has_checksum = true;
    entry.outer = std::make_unique<emit::ExportEntry>(std::move(outer));
    std::vector<emit::ExportEntry> entries;
    entries.push_back(std::move(entry));
    emit::BunchWriter exports;
    emit::PackageMapExporter::write_export_section(exports, entries);
    if (!send_export_bunch(cs, addr, client_key, kPawnChannel, exports)) {
        if (cs.bot)
            spdlog::debug("[Combat] The montage export for {} could not be sent", montage.name);
        else
            spdlog::warn("[Combat] The montage export for {} could not be sent", montage.name);
        return {};
    }
    cs.montages_exported.insert(montage.name);
    spdlog::info("[Combat] {} exported to {} as {:#x} in {}", montage.name, client_key,
                 object_id, montage.path);
    return reference;
}


/// The montage as `watcher`'s connection knows it (`NpcRootMotionFeed`, net/npc/npc_root_motion_feed.h), exported to it first
/// when it has not got it. Under `client_mu_`, as every call of the feed is, so it reads the connections without taking it.
/// Nothing for a watcher that is not connected or a montage that could not be exported.
std::optional<aoc::protocol::emit::FIntrepidNetworkGUID> GameServer::NpcRootMotionRelay::montage_for(
        const std::string& watcher, const aoc::abilities::CastSectionCatalog::Montage& montage) {
    auto* const viewer = server.clients_.find(watcher);
    if (!viewer) return std::nullopt;
    const auto reference = server.montage_reference(*viewer, viewer->addr, watcher, montage);
    if (reference.empty()) return std::nullopt;
    return aoc::protocol::emit::FIntrepidNetworkGUID{reference.object_id, reference.server_id, reference.randomizer};
}


/// The creature a character's use is aimed at, 0 for none: what decides which watchers are sent the item's
/// Targets (`RemotePlayers::cast_started`).
uint64_t GameServer::aimed_actor(const ClientState& cs) {
    return cs.last_confirm_cast_targeted ? cs.last_confirm_target_actor
        : cs.active_target.is_valid() ? cs.active_target.ObjectId : 0;
}


/// The caster branched its montage itself (`ServerRequestBranchVerification`), so `release_cast` sends it no
/// jump -- but the players watching it have only the start, and are told where the montage has got to.
void GameServer::relay_branch_to_watchers(ClientState& cs, const std::string& client_key) {
    if (!cs.cast_released && complete_scattershot_branch(cs, client_key, true)) return;
    const auto item = cs.active_ability_items.find(cs.last_trigger_ability);
    const auto* definition = cs.last_trigger_ability ? ability_catalog().find(cs.last_trigger_ability) : nullptr;
    if (!definition || item == cs.active_ability_items.end()) return;
    const int step = cs.last_trigger_animation;
    const auto resume = cast_sections().resume_at(definition->name, step);
    if (!(resume > 0)) return;
    remote_players_.cast_jumped(clients_, cs.char_id, definition->name, step,
                                cast_jump_item(cs, client_key, definition, step, resume, item->second), aimed_actor(cs));
}


/// The jump item of the use the client last triggered: what `release_cast` sends the caster when it did not
/// branch, and what the players watching the caster are told when it did (`ServerRequestBranchVerification`).
/// `item` is the server's instance id of the running use, `resume` the montage position it jumps to.
aoc::protocol::emit::ActiveAbility GameServer::cast_jump_item(const ClientState& cs, const std::string& client_key,
                                                  const aoc::abilities::AbilityDefinition* definition,
                                                  int step, float resume, uint32_t item) {
    namespace emit = aoc::protocol::emit;
    emit::ActiveAbility ability;
    ability.ability_id = cs.last_trigger_ability;
    ability.montage_group = aoc::abilities::montage_group_of(definition);
    ability.server_instance_id = item;
    ability.instigator = pawn_reference(client_key);
    ability.has_placement = cs.last_trigger_has_location;
    ability.place_x = cs.last_trigger_x;
    ability.place_y = cs.last_trigger_y;
    ability.place_z = cs.last_trigger_z;
    // And what a progress modifier did to the cast, as retail's jump after
    // Divine Infusion still says: 1 hit, -999 s (`ClientState::cast_disruptive_hits`).
    ability.disruptive_hits = cs.cast_disruptive_hits;
    ability.disruption_seconds = cs.cast_disruption_seconds;
    // Retail's jump carries the same CastDuration its first confirmation
    // did -- 1.0 through all three Magma Field updates -- so the field is
    // a property of the use and not of the update. `cast_duration_for`
    // says where the number comes from.
    ability.cast_duration = cast_duration_for(client_key, definition, step);
    ability.play_rate = static_cast<float>(cast_speed_stat(client_key, definition));
    ability.montage_position = resume;
    ability.may_jump = true;
    // This is the one update the client must act on: it did not branch by
    // itself, which is why this function is sending anything at all
    // (protocol/emit/active_ability_codec.h).
    ability.branch_predicted = false;
    // What the confirmation said the use was aimed at, said again. The
    // jump was built with an empty `Targets` and the client adopts an
    // item wholesale: `Ranger_Snipe` left its loop at 2.9571 with its
    // target wiped, 36 ms before the arrow at 2.9934 was due to fly.
    ability.targets = cs.last_confirm_targets;
    return ability;
}


/// Sends the caster the jump of the use it last triggered -- `cast_jump_item` with the step's own montage (unless the
/// confirmation carried none, which is a volley the client aims by itself; a montage here would take that over after
/// all) and the next animation counter -- and tells the players watching it. The jump goes out from here:
/// `release_cast`'s safety net, when the client did not branch; the branchless stand, when a montage enters a loop
/// section before its spawn notify and has no resume section to leave to (e.g. `Ranger_VineField`, #1861); and
/// `branch_meal_out`, when the server does.
/// `montage`, when given, is the asset the jump plays instead of the step's own: a branch the server took onto
/// another montage (`take_branch`), which retail sends the same way -- the use's item again, the branch record's
/// montage, its position, `bMayJumpToPosition`, the counter one up (Tank_Charge, pcaps/captures.zip,
/// aoc_tank_ability_rotation_20260203_165606 f3727; `aoc::net::branch_jump_item`). Such a jump always names its
/// montage, and does not go out when the asset cannot be named.
/// Returns the array key the item went out under, 0 when it did not go out.
uint32_t GameServer::send_cast_jump(ClientState& cs, const sockaddr_in& addr, const std::string& client_key,
                        const aoc::abilities::AbilityDefinition* definition, int step, float resume, uint32_t item,
                        const aoc::abilities::CastSectionCatalog::Montage* montage,
                        const aoc::protocol::emit::ObjectReference* event_instigator,
                        bool branch_predicted) {
    namespace emit = aoc::protocol::emit;
    auto ability = cast_jump_item(cs, client_key, definition, step, resume, item);
    if (definition) ability.ability_id = definition->id;
    if (montage) {
        const auto reference = montage_reference(cs, addr, client_key, *montage);
        if (reference.empty()) {
            spdlog::warn("[Combat] The branch of {} to {} was not sent: the montage cannot be named",
                         definition->name, montage->name);
            return 0;
        }
        ability = aoc::net::branch_jump_item(std::move(ability), reference, resume, cs.animation_counter,
                                            event_instigator, branch_predicted);
    } else {
        if (cs.last_confirm_montage)
            ability.montage = montage_reference(cs, addr, client_key, cast_sections().montage(definition->name, step));
        ability.animation_counter = ++cs.animation_counter;
    }
    const uint32_t key = ++cs.ability_array_key;
    uint32_t sent = 0;
    try {
        const auto block = emit::ActiveAbilityCodec::active_ability(ability_component_guid(client_key), key, item, ability);
        // A player bot has no client of its own: the jump is only for the players watching it.
        if (cs.bot || send_reliable_blocks(cs, addr, client_key, kPawnChannel, block)) sent = key;
        remote_players_.cast_jumped(clients_, cs.char_id, definition->name, step, ability, aimed_actor(cs), montage);
    } catch (const std::exception& ex) {
        spdlog::warn("[Combat] The jump of {} was not built: {}", client_key, ex.what());
    }
    if (sent && definition) {
        end_contact_windows(client_key, definition->id);
        // Retail ends a server-selected Tank branch by nulling this same
        // item, including the branch's event Instigator (tank165606).
        if (definition->class_name == "Tank") cs.server_casts.remember(definition->id, item, ability);
    }
    return sent;
}


/// The variant of this ability's anim branch the server takes for the caster now, when it plays another montage
/// than the step's own (abilities/anim_branch_catalog.h); nothing when the jump is the one `release_cast` always
/// sent, or when there is no such branch at all -- every ability but `Fighter_Whirlwind` among the players'.
///
/// `Fighter_Whirlwind_End` picks by its `AnimExpression`s, which the engine evaluates on the caster as a hit's
/// requirement is: `GetSkillPurchased(GetInstigator(), Fighter, Fighter_Passive_Whirlwind_Climactic)` and
/// `GetStat(GetInstigator(), Momentum)`. With Overdrive bought and more than 10 Momentum neither variant holds:
/// retail keeps the Fighter spinning in `Exit8` (`Fighter_Passive_Whirlwind_Overdrive`'s own branch ends that).
/// Held, `release_cast` keeps it spinning there, the Overdrive drain spending the Momentum, and asks for no branch
/// until 10 or less is left; let go before that, the choice falls to the ability's other record over the same two
/// montages -- key 2, `Fighter_Whirlwind`, on Climactic alone -- and the spin ends where retail's eventually would.
const aoc::abilities::BranchVariant* GameServer::branch_variant(const std::string& client_key,
                                                    const aoc::abilities::AbilityDefinition& definition, int step,
                                                    float resume) {
    const auto& catalog = cast_sections().branches();
    const auto* branch = catalog.server_branch(definition.name);
    if (!branch) return nullptr;
    const auto state = character_states_.snapshot(client_key);
    if (!state) return nullptr;
    const auto actor = character_actor(client_key);
    const auto use = effects().use_of(*state, 1.0f, true);
    const auto now = std::chrono::steady_clock::now();
    // The record whose variants are being asked: key 1's, then each record
    // offering the same choice. What the engine and the log name.
    const aoc::abilities::AnimBranch* from = branch;
    const auto holds = [&](const aoc::abilities::BranchVariant& variant) {
        const auto value = effects().number_of(variant.expression, actor, now, from->record, &use);
        if (!value && guessed_rates_.insert("branch:" + from->record + ":" + variant.montage).second)
            spdlog::warn("[Combat] {}'s variant {} ({}) cannot be evaluated; it is never taken",
                         from->record, variant.montage, variant.section);
        return value && *value != 0.0;
    };
    const auto* chosen = aoc::abilities::choose_variant(*branch, holds);
    const auto* client = clients_.find(client_key);
    const bool is_held = client && aoc::net::hold_live(*client, definition.id, now);
    if (!chosen && !is_held)
        for (const auto* other : catalog.same_choice(definition.name, *branch)) {
            from = other;
            if ((chosen = aoc::abilities::choose_variant(*other, holds))) break;
        }
    if (!chosen) {
        spdlog::info("[Combat] No variant of {} or of a record offering the same choice holds for {}; {} ends as "
                     "before", branch->record, state->identity.name, definition.name);
        return nullptr;
    }
    if (from != branch)
        spdlog::info("[Combat] No variant of {} holds for {}; {} chooses {} at {}",
                     branch->record, state->identity.name, from->record,
                     chosen->montage, chosen->section);
    if (aoc::abilities::is_own_resume(*chosen, cast_sections().montage(definition.name, step).name, resume))
        return nullptr;
    if (!chosen->timed || chosen->path.empty()) {
        if (guessed_rates_.insert("branch-untimed:" + from->record + ":" + chosen->montage).second)
            spdlog::warn("[Combat] {}'s variant {} ({}) has no timing in ability-branches.json; {} ends as before",
                         from->record, chosen->montage, chosen->section, definition.name);
        return nullptr;
    }
    return chosen;
}


/// Takes `variant` of the use's anim branch: the jump to its montage, the hits that montage lands and the end of
/// the use on its clock (abilities/anim_branch_catalog.h, `plan_branch`).
///
/// The Climactic Whirlwind's final swing, live at a speed stat of 0.7918: the spin leaves at its cast end (2.3305
/// of montage, 2.94 s after the use began -- `release_cast` keeps that moment for both variants, rather than the
/// spin's `ConditionalBranch` notify at 2.5297, because every clock the trigger set is measured to it); the jump
/// names `ABLT_WhirlwindClimactic_Notify_Montage` at 0.0; its hit key 2 -- `Fighter_Whirlwind_2`, 1.75 and
/// `Status_Staggered` -- lands 0.4661 / 0.7918 = 0.59 s later in targeting key 2, the box ahead of the Fighter,
/// on whoever is in it then; and the use is over 1.0349 / 0.7918 = 1.31 s after the jump rather than 0.50
/// (`aoc::net::end_use_on_branch`). The spin's own hit at 2.5423 is past the jump and is dropped.
///
/// `left_at` is where the montage was left, in its own seconds; `left_after` the same moment on the wall clock
/// after the use began. False when the jump did not go out: nothing is changed, and the caller jumps as before.
bool GameServer::take_branch(ClientState& cs, const sockaddr_in& addr, const std::string& client_key,
                 const aoc::abilities::AbilityDefinition& definition, int step, float left_at, double left_after,
                 const aoc::abilities::BranchVariant& variant, uint32_t item,
                 const aoc::protocol::emit::ObjectReference* event_instigator,
                 bool branch_predicted) {
    const auto plan = aoc::abilities::plan_branch(variant, cast_speed_stat(client_key, &definition));
    const aoc::abilities::CastSectionCatalog::Montage montage{variant.montage, variant.path};
    const auto key = send_cast_jump(cs, addr, client_key, &definition, step, plan.position, item, &montage,
        event_instigator, branch_predicted);
    if (!key) return false;
    const auto now = std::chrono::steady_clock::now();
    const auto wall = [](double seconds) {
        return std::chrono::milliseconds(static_cast<int>(std::lround(seconds * 1000.0)));
    };
    const auto dropped = aoc::net::drop_hits_past_branch(cs, definition.id, left_at);
    // If Overdrive drain was placed on the caster, remove it now that the branch is taken: the entry the spin
    // put on under the caster's own key (`EffectEngine::release`).
    effects().release(character_actor(client_key), kOverdriveDrainId, client_key, now);
    // Each of the montage's own hits, swept when it comes due from where the caster then stands and faces, in
    // the targeting record its notify's TargetingKey names (`PendingSweep::volume`). The key has its own
    // coefficient -- Fighter_Whirlwind_2's 1.75 -- and borrows none.
    const auto* keys = ability_hits().find(definition.id);
    const double since = std::chrono::duration<double>(now - cs.ability_start).count();
    int queued = 0;
    for (size_t shot = 0; shot < plan.hits.size(); ++shot) {
        const auto& hit = plan.hits[shot];
        if (key_excludes_enemy(definition.id, hit.key)) continue;
        ClientState::PendingSweep tick;
        tick.due = now + wall(hit.at);
        tick.ability_id = definition.id;
        tick.hit_key = hit.key;
        tick.shot = static_cast<int>(shot);
        tick.shots = static_cast<int>(plan.hits.size());
        tick.planned = since + hit.at;
        tick.montage = hit.montage;
        tick.charge = 1.0f;
        tick.animation = step;
        tick.instance = cs.last_trigger_instance;
        if (definition.id == cs.last_trigger_ability)
            tick.pvp_attack_intent = cs.pvp_attack_intent;
        tick.follows_caster = true;
        if (cs.position_current) {
            tick.x = (*cs.position_current)[0];
            tick.y = (*cs.position_current)[1];
        }
        tick.facing = static_cast<float>(cs.facing_deg);
        tick.may_lend = false;
        if (keys && hit.targeting) {
            if (const auto found = keys->targeting.find(hit.targeting); found != keys->targeting.end())
                tick.volume = found->second;
            // And its record id, which picks the one record where two share
            // a name (`TargetingCatalog::volumes_named`).
            if (const auto found = keys->targeting_ids.find(hit.targeting); found != keys->targeting_ids.end())
                tick.volume_id = found->second;
        }
        cs.pending_sweeps.push_back(std::move(tick));
        ++queued;
    }
    if (plan.ends_after > 0) aoc::net::end_use_on_branch(cs, definition.id, now + wall(plan.ends_after));
    spdlog::info("[Combat] {} branches to {} at {:.4f}s ({:.2f}s after the trigger, left at montage {:.4f}s, "
                 "key {}): {} hit(s){}, over {:.2f}s after the branch; {} landing(s) past the branch dropped",
                 definition.name, variant.montage, plan.position, left_after, left_at, key, queued,
                 plan.hits.empty() ? std::string()
                                   : fmt::format(", the first {:.2f}s after the branch", plan.hits.front().at),
                 plan.ends_after, dropped);
    return true;
}


/// `release_cast`'s way out of the cast loop when the server picks the anim
/// branch's variant itself and it plays another montage (`branch_variant`):
/// the cast is released, the variant taken (`take_branch`) and a field
/// waiting for the cast stood. The spin's hits past the jump are dropped
/// there, not moved onto the branch as `rebase_hits_on_branch` would.
///
/// False, with nothing changed, when there is no such variant for the caster
/// now, no item to jump, or the jump did not go out: `release_cast` then
/// leaves the loop the way it always has. Asked once, when the cast is due:
/// either way the cast is released after it.
///
/// Its own function, asked ahead of `release_cast`'s jump rather than inside
/// it, so the jump's own path stays exactly as it was.
bool GameServer::leave_on_server_branch(ClientState& cs, const sockaddr_in& addr, const std::string& client_key,
                            const aoc::abilities::AbilityDefinition& definition, int step, float resume,
                            float left_at, double left_after) {
    const auto item = cs.active_ability_items.find(cs.last_trigger_ability);
    if (!cs.ability_sync || item == cs.active_ability_items.end()) return false;
    const auto* variant = branch_variant(client_key, definition, step, resume);
    if (!variant || !take_branch(cs, addr, client_key, definition, step, left_at, left_after, *variant, item->second))
        return false;
    cs.cast_released = true;
    stand_pending_zone(cs, client_key);
    return true;
}


/// Tell the other clients where this cast's montage has got to.
///
/// Retail sends exactly this: one update carrying `MontagePosition` and
/// `bMayJumpToPosition`, at `CastComplete`'s own start -- 2.932727 for
/// Magma Field, 2.3333981 for Frostbolt, both the asset's number to four
/// decimals -- followed by one with a null `Montage` that ends the use.
///
/// It does move the caster's own animation, and this server spent a long
/// evening believing otherwise. What kept the block out was the first of
/// the two guards in the client's `OnPostReplicatedAbilityChange` (native
/// at protocol-ref in game client, CL 438018) -- not the
/// second:
///
///     test %r13,%r13 ; je      -- no UAbilityInst, nothing to do
///     mov  0x74(%r15),%eax     -- info->AnimationCounter
///     cmp  %eax,0x2d4(%r13)
///     je                       -- unchanged counter: skip the whole block
///     cmpb $0x0,-0x7e(%rbp)
///     jne                      -- and skip it again when this is set
///
/// The counter is the one that mattered. This server sent a constant zero
/// for it, so every montage update was skipped at `je` and the jump below
/// looked inert; making it count up is what let the block through -- and
/// the proof is that it then broke `Mage_Frostbolt`, whose projectile
/// `AoCFireProjectile` was about to launch at montage 2.4984 when the
/// jump threw `CastComplete` back to its start. The client logged
/// `AAoCAbilityProjectile::FadeOutAndDestroy` instead of a flight.
///
/// Which is why the release yields: a client that branched on its own
/// says so with `ServerRequestBranchVerification`, and after that there is
/// nothing left to jump. Frostbolt sends it at 2.153 s;
/// `Mage_MagmaField` never sends it at all.
///
/// The moment is the cast's own end on the wall clock -- `cast_end`
/// through `AbilityTiming::at_wall`, 1.9324 at a rate of 0.6405 is 3.02 s
/// for Magma Field, and the client branched at 3.008..3.016 on that stat.
/// The position sent is in montage seconds, because that is the montage's
/// own clock -- 2.9327, where `CastComplete` begins.
// The cancel branch's authored expression is the purchased Concentrated
// gate. Its full-progress branch plays another montage and fires key 9,
// not the primary montage's homing key 10 (ability-branches.json).
const aoc::abilities::BranchVariant* GameServer::concentrated_scattershot(const std::string& key, uint64_t ability) {
    const auto* definition = ability_catalog().find(ability);
    if (!definition || definition->name != "Ranger_ScatterShot") return nullptr;
    const auto* branches = cast_sections().branches().find(definition->name);
    const auto state = character_states_.snapshot(key);
    if (!branches || !state) return nullptr;
    const auto cancel = std::find_if(branches->anim.begin(), branches->anim.end(), [](const auto& branch) {
        return branch.record == "Ranger_Passive_ScatterShot_Concentrated_Cancel";
    });
    const auto full = std::find_if(branches->anim.begin(), branches->anim.end(), [](const auto& branch) {
        return branch.record == "Ranger_Passive_ScatterShot_Concentrated";
    });
    if (cancel == branches->anim.end() || full == branches->anim.end()) return nullptr;
    const auto use = effects().use_of(*state, 1.0f, true);
    const auto holds = [&](const aoc::abilities::BranchVariant& variant) {
        const auto value = effects().number_of(variant.expression, character_actor(key),
            std::chrono::steady_clock::now(), cancel->record, &use);
        return value && *value != 0;
    };
    if (!aoc::abilities::choose_variant(*cancel, holds)) return nullptr;
    const auto* variant = aoc::abilities::choose_variant(*full, holds);
    if (!variant || !variant->timed || variant->timing.fires.empty()) return nullptr;
    for (const auto projectile : variant->timing.launches()) {
        const auto* path = projectile_paths().record(ability_hits().projectile_of(ability, projectile));
        if (!path || !path->sweeps()) return nullptr;
    }
    return variant;
}


bool GameServer::scattershot_branch_is_early(const ClientState& cs, const std::string& key) {
    if (!concentrated_scattershot(key, cs.last_trigger_ability)
        || !cs.ability_start.time_since_epoch().count()) return false;
    const auto* definition = ability_catalog().find(cs.last_trigger_ability);
    const auto* record = timing_catalog().find(definition->name);
    if (!record) return false;
    const auto step = record->for_step(cs.last_trigger_animation);
    const auto full = step.wall_from(0, step.cast_end,
        montage_speed(key, definition, cs.last_trigger_animation));
    // Bounded RTT/clock-skew slack so an honest client's predicted branch report
    // arriving just before server wall-time cast_end is accepted instead of
    // rejected and replayed 500 ms later by release_cast (#1435).
    static constexpr auto kScatterBranchSlack = std::chrono::milliseconds(150);
    const auto due_ms = std::max<int>(0, static_cast<int>(std::lround(full * 1000.0)));
    const auto earliest = cs.ability_start + std::chrono::milliseconds(due_ms) - kScatterBranchSlack;
    return std::chrono::steady_clock::now() < earliest;
}


bool GameServer::complete_scattershot_branch(ClientState& cs, const std::string& key, bool client_branch) {
    const auto* variant = concentrated_scattershot(key, cs.last_trigger_ability);
    if (!variant || !cs.last_trigger_live || !cs.ability_start.time_since_epoch().count()) return false;
    const auto* definition = ability_catalog().find(cs.last_trigger_ability);
    const auto* record = timing_catalog().find(definition->name);
    if (!record) return false;
    if (const auto dead = character_states_.read(key, [](const aoc::world::Character& c) { return c.dead(); });
        !dead || *dead) return false;
    // A report is not authority to fire a fully charged projectile before
    // the authored progress end. The RPC dispatcher keeps this use waiting.
    if (scattershot_branch_is_early(cs, key)) return true;
    const auto now = std::chrono::steady_clock::now();
    const auto wall = [](double seconds) {
        return std::chrono::milliseconds(static_cast<int>(std::lround(seconds * 1000.0)));
    };
    if (!client_branch) {
        // Same fallback timeout as release_cast: give the predicted branch
        // time to arrive before sending a jump that could rewind its fire.
        const auto step = record->for_step(cs.last_trigger_animation);
        const auto due = cs.ability_start + wall(step.wall_from(0, step.cast_end,
            montage_speed(key, definition, cs.last_trigger_animation))) + std::chrono::milliseconds(500);
        if (now < due) return true;
    }
    const auto state = character_states_.snapshot(key);
    if (!state || state->dead) return false;
    const auto item = cs.active_ability_items.find(definition->id);
    if (item == cs.active_ability_items.end()) return true;
    const aoc::abilities::CastSectionCatalog::Montage montage{variant->montage, variant->path};
    if (!client_branch && !send_cast_jump(cs, cs.addr, key, definition, cs.last_trigger_animation,
            variant->start, item->second, &montage)) return true;
    if (client_branch)
        remote_players_.cast_jumped(clients_, cs.char_id, definition->name, cs.last_trigger_animation,
            cast_jump_item(cs, key, definition, cs.last_trigger_animation, variant->start, item->second),
            aimed_actor(cs), &montage);
    cs.cast_released = true;
    cs.pending_hits.erase(std::remove_if(cs.pending_hits.begin(), cs.pending_hits.end(), [&](const auto& hit) {
        return hit.ability_id == definition->id && hit.instance == cs.last_trigger_instance && hit.awaits_branch;
    }), cs.pending_hits.end());
    std::vector<aoc::abilities::ProjectilePath> paths;
    const auto launches = variant->timing.launches();
    for (size_t i = 0; i < launches.size(); ++i) {
        if (variant->timing.fires[i].at < variant->start) continue;
        auto path = *projectile_paths().record(ability_hits().projectile_of(definition->id, launches[i]));
        path.key = launches[i];
        path.at = variant->timing.fires[i].at;
        paths.push_back(path);
    }
    const auto plan = aoc::abilities::plan_branch(*variant, cast_speed_stat(key, definition));
    sweep_projectile_paths(cs, key, *state, *definition, paths, variant->timing,
        plan.rate, 0, now, variant->start);
    if (plan.ends_after > 0) aoc::net::end_use_on_branch(cs, definition->id, now + wall(plan.ends_after));
    if (auto* receipt = aoc::abilities::receipt_of(cs.use_receipts, definition->id, cs.last_trigger_instance))
        if (plan.cleanup_after > 0) receipt->cleanup_at = now + wall(plan.cleanup_after);
    // Full progress took the montage out of its hold. Keeping that id here
    // makes expire_active_ability wait for another press forever.
    if (cs.holding.ability_id == definition->id) cs.holding = {};
    return true;
}


void GameServer::release_cast(ClientState& cs, const sockaddr_in& addr, const std::string& client_key) {
    if (!cs.cast_released && complete_scattershot_branch(cs, client_key, false)) return;
    if (cs.cast_released || !cs.last_trigger_ability) return;
    if (!cs.ability_start.time_since_epoch().count()) return;
    // A cast its caster died in is over: nothing to jump to, no hit to
    // release and no field to stand (`drain_pending_hits` drops the rest).
    // Asked of the seat each tick until the cast releases, not of a copied snapshot.
    if (const auto dead = character_states_.read(client_key, [](const aoc::world::Character& c) { return c.dead(); });
        dead && *dead) {
        cs.cast_released = true;
        cs.pending_zone = {};
        return;
    }
    const auto* definition = ability_catalog().find(cs.last_trigger_ability);
    const auto* record = definition ? timing_catalog().find(definition->name) : nullptr;
    if (!definition || !record) return;
    // The step the client triggered resumes on its own branch, if any
    // (playtest: a combo's later step has its own montage).
    const int step = cs.last_trigger_animation;
    const auto resume = cast_sections().resume_at(definition->name, step);
    if (!(resume > 0)) {
        // No branch to jump to, so no client report will ever come -- but
        // a field waiting for the cast to be done must still stand: at the
        // played montage's own cast end, on the client's clock.
        // `Bard_Saga`'s Apocalypse (FlameAndFang, cast end 1.6865 s) was
        // dropped here every time, and its burn lives only in that field
        // (`Bard_Saga_Apoc_Zone_Main`: InitialBurn, then a burn tick every
        // second for 10 s; design/lingering-zones.json) -- Bard round 3,
        // "didn't apply burn" (develop). Ranger_VineField has a cast and
        // no branch too; it left the field waiting here for good, so it
        // hurt only the target it happened to have selected (playtest,
        // reported live 2026-09-22: "only damage when npc selected").
        // Every class's branchless field stands here (merge of
        // 2026-10-01: develop limited it to the Bard, playtest had it
        // for everyone and played it).
        if (cs.pending_zone) {
            const auto played = record->for_step(step);
            const auto rate = montage_speed(client_key, definition, step);
            if (played.cast_end > 0 && rate > 0) {
                const auto done = cs.ability_start + std::chrono::milliseconds(static_cast<int>(
                    std::lround(played.at_wall(played.cast_end, rate, 0.0) * 1000.0)));
                if (std::chrono::steady_clock::now() < done) return;
            }
            const bool own_zone = cs.pending_zone.ability == cs.last_trigger_ability;
            stand_pending_zone(cs, client_key);
            // #1861: a branchless montage that enters a loop section before its
            // spawn notify has no resume section to leave to (e.g.
            // ABLT_Salvo_Notify_Montage enters LoopStart at 0.4371s ahead of
            // its 0.6435s notify). Without a cast-end jump, the client stays in
            // the loop until it times out (~2s), delaying the visual after the
            // server zone already stood above. Jump past the loop to that first
            // notify when the cast's own pending zone stands.
            if (own_zone) {
                float spawn = 0.0f;
                for (const auto& hit : played.hits) {
                    if (hit.at > 0.0f) {
                        spawn = hit.at;
                        break;
                    }
                }
                if (spawn > 0.0f && cast_sections().has_loop_section_before(definition->name, step, spawn)) {
                    const auto item = cs.active_ability_items.find(cs.last_trigger_ability);
                    if (cs.ability_sync && item != cs.active_ability_items.end())
                        send_cast_jump(cs, addr, client_key, definition, step, spawn, item->second);
                }
            }
        }
        cs.cast_released = true;
        return;
    }
    // A key still down is a cast still running, however long it runs --
    // except under a capped hold (`aoc::net::releases_while_held`), whose
    // montage the client never leaves by itself. `Fighter_Whirlwind`
    // links `Exit8` to itself, sends nothing after its trigger, and its
    // anim branch (`Fighter_Whirlwind_End`) resumes at `Exit10`; left
    // alone it spun in `Exit8` until the use was ended. Its spin is over
    // when its cast fills, the moment `AbilityTiming::at_wall` already
    // puts the branch at, and it is moved on to its last section there,
    // as retail moves a held `Tank_Reflect` to `ExitDeflect` (item
    // flag 0, `MontagePosition` the exit, `bMayJumpToPosition`;
    // pcaps/captures.zip, aoc_tank_ability_rotation_20260203_165606,
    // t=75.425). Not `Tank_Reflect` here: it has no cast end, and its
    // hold still ends it (`end_capped_hold`).
    const auto fills = cast_duration_for(client_key, definition, step);
    const bool capped = aoc::net::releases_while_held(cs, fills);
    if (aoc::abilities::held_by(cs.holding, cs.last_trigger_ability) && !capped) return;
    const auto rate = montage_speed(client_key, definition, step);
    if (!(fills > 0) || !(rate > 0)) {
        cs.cast_released = true;
        rebase_hits_on_branch(cs, client_key);
        stand_pending_zone(cs, client_key);
        return;
    }
    // This is a safety net, not the mechanism, so it waits until the
    // client has plainly not used its own branch.
    //
    // Every ability this function can act on has one -- `resume` is read
    // off the branch record, so no branch means nowhere to jump -- and a
    // client whose cast bar is right uses it. Firing at the moment the bar
    // fills means firing into that branch: `Mage_LightningStrike` was sent
    // at 2.66 s and the client's own `ServerRequestBranchVerification`
    // arrived at 2.681, so the montage was moved to `CastComplete` and
    // then thrown back to the start of it 15 ms later, and the strike at
    // 3.0616 never played. Frostbolt lost its projectile the same way once.
    //
    // The grace is a timeout rather than a number out of the game: the
    // branch has been 15 to 21 ms late across the casts measured, and half
    // a second is far outside that without being a delay anyone sees on an
    // ability whose client really did not branch.
    //
    // A capped hold has no branch of its own to wait for: the client
    // sent no `ServerRequestBranchVerification` for either live
    // Whirlwind (2026-10-01), and half a second of waiting is two more
    // turns of `Exit8` and a last section cut short by the hold's end.
    //
    // Ground-clicked AoE casts (`Mage_MagmaField`, `Cleric_ChainsOfRestraint`,
    // `Summoner_Void`, `Summoner_MassAffliction`) never send
    // `ServerRequestBranchVerification` either (abilities/cast_section_catalog.h);
    // waiting 500 ms pushes `due` 167-399 ms past `cs.animation_free_at`,
    // allowing a parked auto-attack to unpark via `retry_parked_trigger` and
    // supersede the cast before `release_cast` fires (#2037).
    const auto branch_grace = aoc::abilities::CastSectionCatalog::branch_verification_grace(
        capped, cs.last_trigger_has_location, targeting_catalog().is_ground(definition->id));
    const auto fills_at = record->for_step(step).at_wall(fills, rate, resume);
    const auto due = cs.ability_start + std::chrono::milliseconds(
        static_cast<int>(std::lround(fills_at * 1000.0))) + branch_grace;
    if (std::chrono::steady_clock::now() < due) return;
    // When Overdrive is active and the ability is held, Whirlwind continues spinning past its cast end,
    // draining 10 Momentum every 0.25s via Fighter_Passive_Whirlwind_Overdrive_Drain until Momentum <= 10.0
    // or the channel is released. Held is `hold_live`: `let_go` keeps the hold's id and only moves `until`,
    // so `held_by` alone would go on spinning after a release. The drain is the engine's alone: the press
    // skips it (`abilities::skipped_at_the_press`), as a copy of its own on the sheet would answer `holds`.
    // Ahead of the branch, so a spin that goes on asks for none: asked on every pass, `branch_variant`
    // logged 342 times in 5.8 s that no variant held (Board MR 9 bot pass, 2026-10-24).
    // The checks are the records': Overdrive bought is the drain's own requirement
    // (design/effect-records.json:18368), and the spin goes on above 10 Momentum since Fighter_Whirlwind_End's
    // variants hold only at `Momentum <= 10.0` under Overdrive (design/ability-branches.json:6742, :6836). The 1 s
    // cap is this server's own (no record names one): each pass moves it on while the spin lasts.
    if (definition->name == "Fighter_Whirlwind" &&
        aoc::net::hold_live(cs, definition->id, std::chrono::steady_clock::now())) {
        const auto actor = character_actor(client_key);
        const auto state = character_states_.snapshot(client_key);
        if (state) {
            const auto use = effects().use_of(*state, 1.0f, true);
            const auto now = std::chrono::steady_clock::now();
            const auto* drain_record = effect_records().find_by_id(kOverdriveDrainId);
            const auto* drain_hit = (drain_record && !drain_record->tick.empty())
                ? effect_records().hit(drain_record->tick.front()) : nullptr;
            const auto* drain_mag = (drain_hit && !drain_hit->stat_mods.empty())
                ? effect_records().magnitude(drain_hit->stat_mods.front()) : nullptr;
            const auto* drain_stat = (drain_mag && stat_design_)
                ? stat_design_->definition_named(drain_mag->stat) : nullptr;
            const auto has_overdrive = (drain_record && !drain_record->requirement.empty())
                ? effects().number_of(drain_record->requirement, actor, now, definition->name, &use)
                : std::nullopt;
            const auto momentum = drain_stat
                ? effects().number_of(
                      "GetStat(GetInstigator(), $#" + std::to_string(aoc::stats::kStatTypeDefType) + ":" +
                          std::to_string(drain_stat->id) + "$)",
                      actor, now, definition->name, &use)
                : std::nullopt;
            if (has_overdrive && *has_overdrive != 0.0 && momentum && *momentum > 10.0) {
                if (!effects().holds(actor, kOverdriveDrainId)) {
                    effects().put_on_caster(client_key, actor, definition->id, kOverdriveDrainId, "", now);
                }
                // Exit8 loops into itself (the verified Whirlwind montage); repeat its own key-1 notify,
                // not four guessed 0.2416-second swings. Its section and next boundary come from
                // design/ability-gates.json, ABLT_Whirlwind_Notify_Montage (Exit8/Exit9).
                const bool spinning = std::any_of(cs.pending_sweeps.begin(), cs.pending_sweeps.end(),
                    [&](const ClientState::PendingSweep& pending) { return pending.ability_id == definition->id; });
                if (!spinning) {
                    const double since = std::chrono::duration<double>(now - cs.ability_start).count();
                    if (const auto next = record->for_step(step).next_loop_hit("Exit8", 1, since, rate)) {
                        ClientState::PendingSweep spin;
                        spin.due = cs.ability_start + std::chrono::milliseconds(
                            static_cast<int64_t>(std::llround(next->at * 1000.0)));
                        spin.ability_id = definition->id;
                        spin.hit_key = next->key;
                        spin.shots = 1;
                        spin.planned = next->at;
                        spin.montage = next->montage;
                        spin.charge = 1.0f;
                        spin.animation = step;
                        spin.instance = cs.last_trigger_instance;
                        spin.pvp_attack_intent = cs.pvp_attack_intent;
                        spin.follows_caster = true;
                        if (cs.position_current) {
                            spin.x = (*cs.position_current)[0];
                            spin.y = (*cs.position_current)[1];
                        }
                        spin.facing = static_cast<float>(cs.facing_deg);
                        spin.may_lend = false;
                        cs.pending_sweeps.push_back(std::move(spin));
                    }
                }
                cs.hold_cap = now + std::chrono::seconds(1);
                cs.holding.until = cs.hold_cap;
                return;
            }
        }
    }
    // A branch the server picks itself may play another montage than this
    // one (abilities/anim_branch_catalog.h): with
    // `Fighter_Passive_Whirlwind_Climactic` bought, `Fighter_Whirlwind_End`
    // is the final swing, not `Exit10`. Taken, it lands its own hits and
    // ends the use on its own clock (`leave_on_server_branch`); anything
    // else leaves the loop below, the way it always has.
    if (leave_on_server_branch(cs, addr, client_key, *definition, step, resume, fills, fills_at))
        return;
    // The client did not branch, so nothing else will release a hit that
    // was waiting for it. This jump is what takes the montage there.
    leave_cast_loop(cs, addr, client_key, definition, step, resume, fmt::format("{:.2f}s after the trigger", fills_at));
}


/// The wall seconds from this cast's trigger to the cast's end on the server's clock, the moment `release_cast` waits for before it jumps the
/// montage itself (`at_wall(cast_end, rate, resume)`, the same arithmetic); nothing when no such moment exists -- a cast with no branch to
/// resume at, no cast end, a held key, or one already released. What `ServerRequestBranchVerification` is judged against
/// (`note_branch`, docs/anticheat.md "Abilities").
std::optional<double> GameServer::cast_end_wall_seconds(const ClientState& cs, const std::string& client_key) {
    if (cs.cast_released || !cs.last_trigger_ability || !cs.ability_start.time_since_epoch().count()) return std::nullopt;
    const auto* definition = ability_catalog().find(cs.last_trigger_ability);
    const auto* record = definition ? timing_catalog().find(definition->name) : nullptr;
    if (!record) return std::nullopt;
    const int step = cs.last_trigger_animation;
    const auto resume = cast_sections().resume_at(definition->name, step);
    if (!(resume > 0) || aoc::abilities::held_by(cs.holding, cs.last_trigger_ability)) return std::nullopt;
    const auto fills = cast_duration_for(client_key, definition, step);
    const auto rate = montage_speed(client_key, definition, step);
    if (!(fills > 0) || !(rate > 0)) return std::nullopt;
    return record->for_step(step).at_wall(fills, rate, resume);
}


void GameServer::note_branch(const ClientState& cs, const std::string& client_key) {
    if (!anticheat_tuning_.abilities.enabled || !cs.last_trigger_at.time_since_epoch().count()) return;
    const auto end = cast_end_wall_seconds(cs, client_key);
    if (!end) return;
    aoc::anticheat::on_branch(client_key, cs.last_trigger_ability,
                              std::chrono::duration<double>(std::chrono::steady_clock::now() - cs.last_trigger_at).count(), *end);
}


/// The last use's montage leaves its cast loop now: it is released, the hits
/// waiting past its resume point move onto the branch, a field waiting for
/// the cast stands, and the caster is sent the jump. `release_cast`'s safety
/// net, once the client has plainly not branched by itself, and a progress
/// modifier that completed the cast (`modify_running_cast`), which nothing
/// the client sends would branch. `why` is for the log.
void GameServer::leave_cast_loop(ClientState& cs, const sockaddr_in& addr, const std::string& client_key,
                     const aoc::abilities::AbilityDefinition* definition, int step, float resume,
                     const std::string& why) {
    cs.cast_released = true;
    rebase_hits_on_branch(cs, client_key);
    stand_pending_zone(cs, client_key);
    end_charged_hold(cs, client_key, definition);
    // Whirlwind's spin ends here when no branch is taken (Exit10, Climactic not bought): the Overdrive drain comes
    // off as on the branch. Left on, it went on spending Momentum to 0 until the use's end (Board MR 9 review,
    // 2026-10-24).
    if (definition && definition->name == "Fighter_Whirlwind") {
        effects().release(character_actor(client_key), kOverdriveDrainId, client_key, std::chrono::steady_clock::now());
        if (const auto* timing = timing_catalog().find(definition->name)) {
            const auto played = timing->for_step(step);
            // Exit10 skips the spin's remaining notifies, including a future
            // Exit8 repeat. It has its own tail after an extended Overdrive;
            // the original animation deadline may already be in the past.
            // design/ability-gates.json: Fighter_Whirlwind, Exit10..AoCAnimEnd.
            aoc::net::drop_hits_past_branch(cs, definition->id, played.cast_end);
            const auto rate = montage_speed(client_key, definition, step);
            if (rate > 0 && played.anim_end > resume)
                aoc::net::end_use_on_branch(cs, definition->id, std::chrono::steady_clock::now()
                    + std::chrono::milliseconds(static_cast<int64_t>(std::llround(
                        played.wall_from(resume, played.anim_end, rate) * 1000.0))));
        }
    }
    const auto item = cs.active_ability_items.find(cs.last_trigger_ability);
    if (!cs.ability_sync || item == cs.active_ability_items.end()) return;
    // A player bot has no client to release (`confirm_ability`); send_cast_jump tells the players watching it.
    const auto key = send_cast_jump(cs, addr, client_key, definition, step, resume, item->second);
    if (cs.bot)
        spdlog::debug("[Combat] {} leaves its cast loop for the players watching it ({})", definition->name, why);
    else if (key)
        spdlog::info("[Combat] {} leaves its cast loop at montage {:.4f}s ({}, key {})", definition->name, resume,
                     why, key);
    else
        spdlog::warn("[Combat] The cast of {} could not be released", definition->name);
}


/// The client's own predicted instance, told it is over
/// (protocol/emit/end_ability_codec.h): the codec has been built, tested
/// and its field index measured against a live client since it was
/// written, and nothing called it until this. Until it is sent the
/// client keeps the character in the cast until `ClearStaleQueuedData`
/// sweeps it up much later -- "Ending unsynced ability" in its own log,
/// long after the animation.
///
/// Shared by three callers: `expire_active_ability`, on this clock's own
/// schedule; the trigger handler, when a fresh use supersedes one still
/// running before this clock ever reached it (`game_server.h`); and that
/// same handler's hold-lapsed path, for a held use that was pressed and
/// let go rather than ended by its own `ServerEndAbility`. Deleting the
/// replicated entry (`end_ability`) says the server is no longer running
/// the ability; it says nothing about the use the client predicted,
/// which is bound to the instance id the client itself chose, and that
/// is what this ends.
///
/// Any id is a real one, 0 included: the client counts its uses from 0
/// for every character that enters the world, and this used to refuse 0
/// as "already ended, or never set" -- so a character's first use was
/// never ended, and a first `Fighter_Whirlwind` spun until the player
/// pressed something else (live, 2026-10-01). Whether an end is owed is
/// the caller's to know (`ClientState::last_trigger_live`,
/// `ClientState::refused_trigger_owed`; net/connection/predicted_use_end.h).
/// Returns whether the block actually went out, so a caller with its own
/// context to log -- how long the use ran, what superseded it -- logs it
/// once, only on success.
bool GameServer::send_client_end_ability(ClientState& cs, const sockaddr_in& addr, const std::string& client_key,
                             int32_t instance) {
    // A use the server pressed itself (`!cast`) was never predicted by
    // the client, which answered its end with "EndAbility_Client_
    // Implementation(): Failed to find ability instance" (Bard round 12,
    // AOC.log). There is nothing on its side to end.
    if (aoc::net::CastCommand::made_by_server(instance)) return false;
    const auto component = ability_component_guid(client_key);
    if (!component) return false;
    try {
        const auto block = aoc::protocol::emit::EndAbilityCodec::client_end_ability(component, instance);
        if (!send_reliable_blocks(cs, addr, client_key, kPawnChannel, block)) {
            spdlog::warn("[Combat] The end of use {} could not be sent to {}", instance, client_key);
            return false;
        }
        return true;
    } catch (const std::exception& ex) {
        spdlog::warn("[Combat] End of use for {} not built: {}", client_key, ex.what());
        return false;
    }
}


/// Ends the client's own predicted instance for a trigger this server
/// refuses, once per `ClientInstanceId`
/// (`ClientState::end_refused_trigger`): retail's own answer to any
/// `CanUseAbility` failure but `CastInProgress` is
/// `ClientEndAbility(ClientInstanceId)` (`HandleServerQueuedAbility`,
/// protocol-ref; the RPC stub, protocol-ref), which drops the queued
/// trigger. Captured live: `ServerTriggerAbility WeaponCombo_Melee_1H_Mace`
/// #179 at 23.966s answered with `ClientEndAbility(179)` at 24.076s,
/// reliable ch9, chseq 69, field 16, and #179 is never confirmed
/// (pcaps/captures.zip:captures/combat_ability_rotation/
/// aoc_tank_ability_rotation_20260203_165955.pcap). Every refusal site
/// (`handle_ability_trigger`, `use_ability`, `run_admitted_trigger`, `retry_parked_trigger`) calls this one helper rather than
/// `send_client_end_ability` directly, so the once-per-instance rule
/// lives in one place.
void GameServer::end_refused_trigger(ClientState& cs, const sockaddr_in& addr, const std::string& client_key,
                         int32_t instance) {
    cs.end_refused_trigger(instance, [&] { return send_client_end_ability(cs, addr, client_key, instance); });
}


/// An ability whose animation is over is over.
///
/// Nothing ever said so. An entry in `ReplicatedActiveAbilities` was only
/// taken out by the *next* use of the same ability, which is invisible on
/// something the player spams and glaring on `Mage_MagmaField`: a thirty
/// second cooldown meant the character stood in the cast for thirty
/// seconds, because the next use is what would have ended the last one.
///
/// The client sends `ServerEndAbility` for some uses and did not for this
/// one, so the server ends it on the clock it already keeps --
/// `animation_free_at` where this use's own step has no `length` in the
/// client-memory export, that `length` on the wall clock where it does
/// (`AbilityTiming::ends_at_length`, `abilities/timing_catalog.h`).
/// Calling it again costs nothing: `end_ability` has already taken the
/// entry out and returns.
///
/// A held ability is left alone -- but only for the use the hold itself
/// names (`aoc::abilities::held_by`). `cs.holding.ability_id` is never
/// cleared when a hold lapses or is let go (`animation_gate.h`'s
/// `let_go` only moves `until`); it stays set until the *next* trigger
/// notices the lapse. Returning whenever any hold was ever recorded,
/// whichever ability it names, meant a swing made during a Guard block,
/// or a cast released during a Sprint, never expired on its own clock:
/// its entry sat in `ReplicatedActiveAbilities` and its `ClientEndAbility`
/// was never sent until that same ability was confirmed again.
/// `release_cast` makes the same check. The held ability's own entry
/// still comes out only when the hold does (`cs.holding`, `end_ability`,
/// next trigger), and now so does its own `ClientEndAbility`, sent from
/// where that trigger notices the lapse (`game_server.h`).
///
/// A use this clock has not yet reached can still be superseded before
/// it gets here: the gate frees the character at `animation_free_at`,
/// well before this function's own `over` for a montage with a
/// `length`, and an unqueued trigger landing in that gap ends the use it
/// replaces itself (`game_server.h`, right before it overwrites
/// `last_trigger_*`) rather than leaving it for this clock to find.
// End the independent SongGroup prediction, including instance zero, without
// touching a foreground use's clock. Replacing a song keeps the Self effect
// until play_music applies the selected instrument/Off step.
void GameServer::finish_music_use(ClientState& cs, const sockaddr_in& addr, const std::string& client_key,
                      bool keep_effects) {
    if (!cs.music_use) return;
    const auto music = *cs.music_use;
    end_ability(cs, addr, client_key, music.ability, keep_effects);
    if (cs.last_trigger_live && cs.last_trigger_ability == music.ability
        && cs.last_trigger_instance == music.instance) {
        (void)aoc::net::take_use_end(cs);
        cs.cast_released = true;
    }
    send_client_end_ability(cs, addr, client_key, music.instance);
}


void GameServer::expire_active_ability(ClientState& cs, const sockaddr_in& addr,
                           const std::string& client_key) {
    const auto now = std::chrono::steady_clock::now();
    // Independent EmoteGroup use (e.g. Bard_Misc_Flourish, #2045) expires on
    // its own clock without touching any foreground DefaultGroup use or cache.
    if (cs.emote_use && now >= cs.emote_use->end_at) {
        const auto emote = *cs.emote_use;
        end_ability(cs, addr, client_key, emote.ability);
        if (send_client_end_ability(cs, addr, client_key, emote.instance))
            spdlog::info("[Combat] ClientEndAbility {} sent to {} ({:#x} is over after {:.2f}s)",
                         emote.instance, client_key, emote.ability,
                         std::chrono::duration<double>(emote.end_at - emote.started).count());
        cs.emote_use.reset();
    }
    if (!cs.last_trigger_ability || !cs.animation_free_at.time_since_epoch().count()) return;
    std::optional<std::chrono::steady_clock::time_point> receipt_cleanup;
    if (!cs.use_receipts.empty()) {
        if (const auto* receipt = aoc::abilities::receipt_of(
                cs.use_receipts, cs.last_trigger_ability, cs.last_trigger_instance);
            receipt && receipt->cleanup_at) {
            receipt_cleanup = *receipt->cleanup_at;
        }
    }
    const aoc::net::ActiveAbilityExpiryTracker::Fingerprint expiry_fp{
        .ability_id = cs.last_trigger_ability,
        .instance = cs.last_trigger_instance,
        .animation = cs.last_trigger_animation,
        .ability_start = cs.ability_start,
        .animation_free_at = cs.animation_free_at,
        .live = cs.last_trigger_live,
        .has_active_item = cs.active_ability_items.count(cs.last_trigger_ability) != 0,
        .has_cleanup_override = receipt_cleanup.has_value(),
        .cleanup_at = receipt_cleanup.value_or(std::chrono::steady_clock::time_point{}),
    };
    const auto decision = cs.ability_expiry.evaluate(expiry_fp, now);
    if (decision == aoc::net::ActiveAbilityExpiryTracker::Decision::SkipSettled ||
        decision == aoc::net::ActiveAbilityExpiryTracker::Decision::WaitCachedDeadline) {
        return;
    }
    // The cooked Music montage loops in SongGroup. Its 42/48-second asset
    // length is not a timer that stops an ongoing Melody.
    if (cs.music_use && cs.music_use->ability == cs.last_trigger_ability
        && cs.music_use->instance == cs.last_trigger_instance) return;
    if (intercept_travel_.active(client_key)) return;
    if (aoc::abilities::held_by(cs.holding, cs.last_trigger_ability))
        return;
    // AFK fishing ends its own use (fishing.inl `end_fishing`), never on the montage clock: the montage
    // loops for as long as the session runs.
    if (cs.last_trigger_ability == aoc::world::fishing::kEconomyFishingCast && fishing_owns_use(client_key))
        return;
    // The whole montage, not the gate, where the client-memory export
    // gave this use's own step a `length` -- and the step this use
    // actually played, not always the first.
    //
    // `animation_free_at` is `AoCAnimEnd` -- when the character may act
    // again, 3.27 s for Magma Field -- and the montage runs to 4.33.
    // Ending the use there cut the last second off the cast animation,
    // which is what the player saw: "die castanimation ist nicht
    // vollstaendig". The two are deliberately different: the gate still
    // decides when the next use may start, so nothing is slower; only
    // the end of *this* use waits for the animation it belongs to.
    //
    // At the logged stat this file already cites for it elsewhere
    // (0.757937, `test_ability_timing.cpp`; docs/montage-play-rate-formula.md,
    // "Nachweis 2"), Magma Field's montage measured 5.132 s after the
    // trigger against `at_wall`'s own prediction of 5.131 through
    // `length`. `gate()` alone -- `anim_end`, 3.2661 -- lands about
    // 3.49 s, the same instant as `animation_free_at` itself: ending the
    // use there is exactly the "cast bar hangs" defect this function
    // exists to fix, brought back when `gate()` replaced `length` here
    // for `Tank_Wall`'s sake. `Tank_Wall` never needed it: its own
    // montage has no `length` in the client export (it falls back to
    // `anim_end` inside `gate()` either way), and the "no animation" it
    // was reported for was a second, unrelated montage racing the
    // confirmation (docs/open-defects.md, "Wall and Absorption Field:
    // the wall itself, not the animation").
    //
    // A combo's later step plays its own montage and has no `length` in
    // either export, so `ends_at_length` says no for it and it keeps
    // ending on `animation_free_at` -- the gate `begin_animation`
    // already measured for the step the client actually triggered
    // (`cs.last_trigger_animation`, `ServerTriggerAbility::AnimationIndex`).
    // Reading step 0's gate for every step ended a finisher while the
    // client was still mid-animation -- the same "the client cancels the
    // animation it predicted" effect Magma Field's fix was for.
    // Recomputing a step's gate here from a live stat read, rather than
    // trusting the wall time `animation_free_at` already carries, could
    // also disagree with what admission itself used if the character's
    // speed changed since the trigger; only the `length` case below
    // needs a wall time of its own, because `animation_free_at` never
    // has one to give it.
    const auto* definition = ability_catalog().find(cs.last_trigger_ability);
    const auto* record = definition ? timing_catalog().find(definition->name) : nullptr;
    const auto animation = cs.last_trigger_animation;
    // And not on the dot where only the gate is known. Retail lets the
    // entry stand after the montage's end: Ranger_Snipe's AoCAnimEnd falls
    // 3.37 s in at its rate, and retail nulled the entry at 4.00 and
    // 4.22 s (ranger_skill_snipe, _heartseeking). Ending exactly on the
    // marker leaves no room for a launch sitting on it --
    // Summoner_SoulFlare fires 6 ms of montage before its AoCAnimEnd --
    // so the end waits a quarter of a second. Only on
    // `animation_free_at`, which is that marker: a step with a `length`
    // already ends past it, on the whole montage.
    static constexpr auto kEndGrace = std::chrono::milliseconds(250);
    // A leaping volley ends when its leap does, on its own clock
    // (abilities/volley_footprint.h): Air Strike's AoCAnimEnd of 0.5833 is
    // about 2.9 s on the wall at a rate of 0.81, not the 0.72 s `at_wall`
    // makes of it. Ended there, the use was gone before its arrows were
    // loosed at 1.3-1.5 s, and the client could not attach their trails
    // -- "GetAttachComponent(): Null EAbilitySystemAttachType::AttachedTarget",
    // then "Failed to find attach parent for particle effect:
    // NS_Ranger_AirStrike_shootArrow_trail_01", once per arrow (AOC.log,
    // 2026-09-27).
    const auto* footprint = definition && record
        ? aoc::abilities::volley_footprint(definition->name) : nullptr;
    auto over = footprint
        ? cs.ability_start + std::chrono::milliseconds(static_cast<int>(std::lround(
              footprint->wall_s(record->for_step(animation).gate(),
                                montage_speed(client_key, definition, animation)) * 1000.0)))
              + kEndGrace
        : record && record->ends_at_length(animation)
        ? cs.ability_start + std::chrono::milliseconds(static_cast<int>(std::lround(
              record->at_wall(record->length, montage_speed(client_key, definition, animation),
                              definition ? cast_sections().resume_at(definition->name, animation)
                                         : 0.0) *
              1000.0)))
        : cs.animation_free_at + kEndGrace;
    if (definition && definition->name == "Tank_Charge")
        if (const auto* receipt = aoc::abilities::receipt_of(cs.use_receipts, definition->id,
                cs.last_trigger_instance); receipt && receipt->cleanup_at)
            over = *receipt->cleanup_at;
    // Concentrated Scatter left the primary montage. Its receipt owns the
    // alternate montage's cleanup clock, including a delayed fallback jump.
    if (definition && definition->name == "Ranger_ScatterShot")
        if (const auto* receipt = aoc::abilities::receipt_of(cs.use_receipts, definition->id,
                cs.last_trigger_instance); receipt && receipt->cleanup_at)
            over = *receipt->cleanup_at;
    // Never before the use's own cast end (develop; playtest's end grace
    // and volley footprint above stand beside it). The five Bard Musics mark
    // `AoCAnimEnd` at 0.5 s (the Bard may act again while the music plays)
    // but cast to 1.99 s and fire their effect notify at 2.01 s
    // (design/ability-gates.json); ending at 0.5 sent ClientEndAbility
    // mid-cast and the client cut its music off (Bard round 2, 13:27:06,
    // "is over after 0.50s" -- Keith: "spell occasionally cancelled").
    // Only those 15 steps (and old/test records) have a gate before their
    // cast end (test_ability_timing.cpp); every other use is unchanged.
    if (record) {
        const auto step = record->for_step(animation);
        if (step.cast_end > step.gate()) {
            const auto cast_over = cs.ability_start + std::chrono::milliseconds(static_cast<int>(std::lround(
                record->at_wall(step.cast_end, montage_speed(client_key, definition, animation),
                                definition ? cast_sections().resume_at(definition->name, animation) : 0.0) *
                1000.0)));
            over = std::max(over, cast_over);
        }
        // Keep the active ability alive through follow-through play-rate lock
        // windows that run past `AoCAnimEnd` (e.g. Tank_Aegis: gate 0.60 s,
        // second lock 0.6064..1.1884 s) while leaving `animation_free_at` unchanged.
        if (!footprint) {
            const auto tail = aoc::abilities::AbilityMontageTailPolicy::extra_tail_after_gate(
                *record, animation, montage_speed(client_key, definition, animation));
            if (tail > std::chrono::milliseconds::zero())
                over = std::max(over, cs.animation_free_at + tail);
        }
    }
    // Intercept keeps the full cooked montage's cleanup clock while its
    // arrival rebases the hit and recovery gate. A late arrival must still
    // finish that tail before cleanup can discard it (docs/tank-fixes.md).
    if (definition && (definition->name == "Tank_Intercept" || definition->name == "Tank_Charge"))
        over = std::max(over, cs.animation_free_at);
    // A looping emote plays until the player moves, not to its montage clock (#1676). Dance's
    // AoCAnimEnd is 0.1 s (Lean's 0.157 s, design/ability-gates.json): it frees the character to act again, and
    // ending the use there sent the server-made use's end a third of a second in, which the client obeys by
    // cutting the animation (every emote record has bForceAnimCancel, design/ability-cancels.json). Retail's
    // records end Dance, Lean, Chicken, CrossArms and LuckyDance with their CancelOnMove branch,
    // IsMoving(GetOwner()) (design/ability-branches.json), so a step ends them here, past the grace a cast
    // gives the walk that ended before its press. So does a death: nothing else ends a use whose montage clock
    // has run out. Another use ends it on the trigger path, as any other use.
    if (definition && definition->class_name == aoc::abilities::AbilityLoadout::kEmoteClass
        && ability_hits().cancels_on_move(definition->id)) {
        const bool dead = character_states_.read(client_key, [](const aoc::world::Character& character) {
            return character.dead();
        }).value_or(false);
        const bool stepped = cs.last_moved_at > cs.ability_start + aoc::net::kCastMoveGrace;
        if (!dead && !stepped) return;
        over = stepped ? cs.last_moved_at : now;
    }
    if (now < over) {
        cs.ability_expiry.cache_deadline(expiry_fp, over);
        return;
    }
    const auto ending = cs.last_trigger_ability;
    end_ability(cs, addr, client_key, ending);
    // Once, and for instance 0 as for any other (`aoc::net::take_use_end`).
    if (const auto instance = aoc::net::take_use_end(cs);
        instance && send_client_end_ability(cs, addr, client_key, *instance))
        spdlog::info("[Combat] ClientEndAbility {} sent to {} ({:#x} is over after "
                     "{:.2f}s)", *instance, client_key, ending,
                     std::chrono::duration<double>(over - cs.ability_start).count());
    std::optional<std::chrono::steady_clock::time_point> post_cleanup;
    if (!cs.use_receipts.empty()) {
        if (const auto* receipt = aoc::abilities::receipt_of(
                cs.use_receipts, cs.last_trigger_ability, cs.last_trigger_instance);
            receipt && receipt->cleanup_at) {
            post_cleanup = *receipt->cleanup_at;
        }
    }
    cs.ability_expiry.mark_settled({
        .ability_id = cs.last_trigger_ability,
        .instance = cs.last_trigger_instance,
        .animation = cs.last_trigger_animation,
        .ability_start = cs.ability_start,
        .animation_free_at = cs.animation_free_at,
        .live = cs.last_trigger_live,
        .has_active_item = cs.active_ability_items.count(cs.last_trigger_ability) != 0,
        .has_cleanup_override = post_cleanup.has_value(),
        .cleanup_at = post_cleanup.value_or(std::chrono::steady_clock::time_point{}),
    });
}


void GameServer::end_ability(ClientState& cs, const sockaddr_in& addr, const std::string& client_key,
                 uint64_t ability_id, bool keep_music_effects) {
    channel_death_service_.stop_channel(client_key, ability_id);
    if (cs.music_use && cs.music_use->ability == ability_id) {
        const auto music = *cs.music_use;
        cs.music_use.reset();
        const auto now = std::chrono::steady_clock::now();
        if (auto* held = aoc::abilities::receipt_of(cs.use_receipts, ability_id, music.instance)) {
            auto receipt = *held;
            aoc::net::take_back_zones(lingering_zones_, receipt, now);
            aoc::net::retire_montage_fields(lingering_zones_, receipt, now);
        }
        // Music has no projectiles; take back its pending Self/zone work as
        // well as fields already stood by its montage.
        aoc::net::take_back_use(cs, ability_id, music.instance, now, [](const auto&) { return false; });
        aoc::net::forget_receipt(cs, music.instance);
    }
    if (!keep_music_effects && cs.music_ability == ability_id) {
        for (const auto effect : cs.music_effects) effects().revoke(character_actor(client_key), effect);
        cs.music_effects.clear();
        cs.music_ability = 0;
    }
    if (cs.emote_use && cs.emote_use->ability == ability_id)
        cs.emote_use.reset();
    // Settle notifies already due before closing their montage. A client
    // end arriving after Fortify's consumption cannot discard its payment.
    drain_held_effect_windows(cs, addr, client_key);
    drain_deferred_effect_costs(cs, addr, client_key);
    end_intercept_travel(cs, client_key, ability_id);
    end_contact_windows(client_key, ability_id);
    const auto end_now = std::chrono::steady_clock::now();
    for (auto& receipt : cs.use_receipts) {
        if (receipt.ability != ability_id) continue;
        receipt.cleanup_at.reset();
        const bool hold_stood = aoc::net::hold_live(cs, receipt.ability, end_now);
        if (!receipt.consumed(end_now, hold_stood)) {
            receipt.deferred_cost = false;
            receipt.deferred_consume = false;
        }
    }
    cs.ability_history.end(ability_id, std::chrono::steady_clock::now());
    namespace emit = aoc::protocol::emit;
    // A held use that ends -- the client's `ServerEndAbility`, or its
    // hold found lapsed by the next trigger -- takes what it put on with
    // it, whether or not an entry is left to delete. Not a running
    // drain: Sprint's hold lapses half a second after the press, and the
    // next ability used found it lapsed and took the speed off while the
    // drain went on charging for it. The drain's own end takes it off
    // (`end_drain`). Nor Rest: the character sits until it moves, lets
    // go or uses something else, and the use's own end -- its entry
    // expiring on the clock a moment after the press -- is none of
    // those. Its own end takes it off (`end_rest`).
    if (ability_id && !cs.drains.find(ability_id) && ability_id != cs.resting_ability)
        take_off_held_effects(cs, addr, client_key, ability_id, "its use ended");
    constexpr uint64_t kWhirlwindId = 0x622a21cf5678ULL;  // Fighter_Whirlwind (design/ability-definitions.json:17174)
    if (ability_id == kWhirlwindId)
        effects().release(character_actor(client_key), kOverdriveDrainId, client_key, std::chrono::steady_clock::now());
    const auto entry = cs.active_ability_items.find(ability_id);
    if (!cs.ability_sync || entry == cs.active_ability_items.end()) return;
    const auto item = entry->second;
    cs.active_ability_items.erase(entry);
    remote_players_.cast_ended(clients_, cs.char_id, ability_id, item);   // after the erase; a stale end is dropped there
    if (cs.bot) return;   // its watchers were told; it has no client of its own (`confirm_ability`)
    const uint32_t key = ++cs.ability_array_key;
    // A use the server started ends as retail ends one: the same item
    // again, montage null, next counter -- not a deletion
    // (net/server_cast.h).
    if (auto running = cs.server_casts.take(ability_id); running && running->item_id == item) {
        const auto ended = aoc::net::ServerCasts::ended(running->last, ++cs.animation_counter);
        try {
            const auto block = emit::ActiveAbilityCodec::active_ability(
                ability_component_guid(client_key), key, item, ended);
            aoc::net::WireJournal::instance().record("end", block.data(), block.bit_pos());
            if (!send_reliable_blocks(cs, addr, client_key, kPawnChannel, block)) {
                spdlog::warn("[Combat] End of server-made use {} could not be sent to {}", item, client_key);
                return;
            }
            spdlog::info("[Combat] Server-made use {} of {:#x} ended for {} (key {}, counter {}, montage none)",
                         item, ability_id, client_key, key, ended.animation_counter);
        } catch (const std::exception& ex) {
            spdlog::warn("[Combat] End of server-made use for {} not built: {}", client_key, ex.what());
        }
        return;
    }
    try {
        const auto block = emit::ActiveAbilityCodec::ability_ended(
            ability_component_guid(client_key), key, item);
        aoc::net::WireJournal::instance().record("end", block.data(), block.bit_pos());
        if (!send_reliable_blocks(cs, addr, client_key, kPawnChannel, block)) {
            spdlog::warn("[Combat] End of ability {} could not be sent to {}", item, client_key);
            return;
        }
        spdlog::info("[Combat] Ability instance {} ended for {} (key {})", item, client_key, key);
    } catch (const std::exception& ex) {
        spdlog::warn("[Combat] End of ability for {} not built: {}", client_key, ex.what());
    }
}

void GameServer::probe_cooldown(ClientState& cs, const sockaddr_in& addr, const std::string& client_key) {
    namespace emit = aoc::protocol::emit;
    if (cs.phase < ClientState::CONNECTED || !cs.ability_sync) return;
    if (cs.cooldown_probe_sends >= kCooldownProbeSends) return;
    // `AOC_COOLDOWN_PROBE=<record name>` picks the record; anything that
    // is not one -- `1`, say -- leaves the default. `General_Unstuck` is
    // a real record with a 300 second cooldown of its own that no combat
    // test presses, so the window the probe states is the window the
    // record has. A guid the client cannot resolve to a record would
    // measure nothing: `GetRemainingAbilityCooldown` walks past every
    // entry whose record it fails to find.
    const auto* definition = !cooldown_probe_ability_.empty()
        ? ability_catalog().find_by_name(cooldown_probe_ability_) : nullptr;
    if (!definition) definition = ability_catalog().find_by_name("General_Unstuck");
    if (!definition) {
        if (!cooldown_probe_warned_)
            spdlog::warn("[Probe] no cooldown record to send; is the ability catalog loaded?");
        cooldown_probe_warned_ = true;
        return;
    }
    if (!cooldown_probe_warned_ && cs.cooldown_items.count(definition->id)) {
        spdlog::warn("[Probe] {} is an ability this character uses; its real cooldown and the "
                     "probe's will both sit in the array", definition->name);
        cooldown_probe_warned_ = true;
    }
    emit::AbilityCooldown entry;
    entry.ability_id = definition->id;
    entry.triggered = true;
    entry.seconds = 300.0f;
    entry.started = synchronized_seconds();
    entry.ends = entry.started + entry.seconds;
    // Zero, the way a real use sends it. The pattern this carried before
    // -- 0x11111111, 286 million uses in hand -- is not a value the
    // client can read as an ability on cooldown, and it is the open lead
    // for why it wiped the entry it had just taken.
    entry.charges = 0;
    if (!cs.cooldown_probe_item) cs.cooldown_probe_item = ++cs.cooldown_item_id;
    try {
        const auto block = emit::CooldownCodec::cooldown(
            ability_component_guid(client_key), ++cs.cooldown_array_key, cs.cooldown_probe_item, entry);
        send_reliable_blocks(cs, addr, client_key, kPawnChannel, block);
        spdlog::info("[Probe] {} on cooldown for {:.0f}s until world time {:.3f}, item {} "
                     "({} bits, {} of {})", definition->name, entry.seconds, entry.ends,
                     cs.cooldown_probe_item, block.bit_pos(), cs.cooldown_probe_sends + 1,
                     kCooldownProbeSends);
        if (++cs.cooldown_probe_sends == kCooldownProbeSends)
            spdlog::info("[Probe] {} sends made; the cooldown probe stops here for {}",
                         kCooldownProbeSends, client_key);
    } catch (const std::exception& ex) {
        spdlog::warn("[Probe] cooldown not sent: {}", ex.what());
    }
}


/// Tells the client what time it is here, so an absolute time this server
/// states means something to it. Without this its
/// `ServerWorldTimeSecondsDelta` stays at zero and it measures a cooldown
/// against its own time since level load.
void GameServer::replicate_world_clock(ClientState& cs, const sockaddr_in& addr, const std::string& client_key) {
    if (cs.phase < ClientState::CONNECTED) return;
    try {
        // Unreliably, as retail sends it: the next one is 80 ms away, and
        // a reliable bunch at this rate is what turned every lost packet
        // into a resend storm (docs/wire-format.md section 18).
        const auto block = aoc::protocol::emit::WorldClockCodec::world_time(world_seconds());
        send_unreliable_block(cs, addr, client_key, kGameStateChannel, block);
    } catch (const std::exception& ex) {
        spdlog::warn("[GameState] World clock for {} not sent: {}", client_key, ex.what());
    }
}


/// The clock the cooldown times are on.
///
/// `AGameStateBase::GetServerWorldTimeSeconds()` is what the client
/// measures a cooldown against, and it is this server's world time plus
/// whatever `ReplicatedWorldTimeSeconds` last told it. Both ends have to
/// be the same clock or the numbers mean nothing, so this is the one the
/// game state replicates.
double GameServer::world_seconds() const {
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - world_began_).count();
}


/// The clock every absolute time on the server is read on: aoc::world::GameClock, Unix time. The codecs state
/// it on the client's clock (GameClock::to_client), in retail's range and exact in its float casts. Not `world_seconds()`: the
/// ability component measures a cooldown against the game instance's clock, which only ever moves forward
/// (docs/cooldown-clock.md, "The server's clock (2026-09-30)").
double GameServer::synchronized_seconds() const { return aoc::world::GameClock::seconds(); }


/// Tells the client which clock this server states times on, and the
/// time of day (world_time.inl): ClientSetTime(game time, synchronized
/// time) at login. The synchronized parameter is the server's clock now,
/// always: the RPC writes both of the client's clocks, and the one
/// cooldowns read must not be handed a stale value.
void GameServer::send_client_time(ClientState& cs, const sockaddr_in& addr, const std::string& client_key) {
    namespace tod = aoc::world::time_of_day;
    if (cs.client_time_sent) return;
    const auto now = synchronized_seconds();
    auto& time = cs.world_time;
    // Off the world clock the game clock starts where the client's synchronized one does (world/game_clock.h).
    double game = aoc::world::GameClock::to_client(now);
    if (time.source == aoc::world::TimeSource::Client) {
        // config/world-time.json off: what this server always did. Both
        // clocks get the same value, and the game clock runs on from
        // there at the client's own rates (6x by day, 9x by night); the
        // model only remembers that, so `!time` can say the hour.
        time.model.emplace(game, now, aoc::world::TimeRates{});
    } else {
        // The world clock (or this connection's own).
        game = connection_clock(cs)->game_at(now);
    }
    // Always stated twice: the game instance outlives the session, and the
    // guard is one send deep. A client still holding a later time would hold
    // a single lower send off and stand its clocks still until the new one
    // caught up: its previous session's game clock run on at 6x-9x, a
    // `!time ... me` before the relog, the world clock -- and the
    // synchronized clock itself, whose epoch is chosen as this server starts
    // (world/game_clock.h), so it reads lower after every restart.
    if (!send_game_time(cs, addr, client_key, game, now, true)) return;
    cs.client_time_sent = true;
    time.world_epoch = world_time_epoch_;
    time.next_resend = now + world_time_settings().resend_seconds;
    spdlog::info("[Clock] {} measures absolute times from {:.3f}; game time {:.3f}, {} ({}), the {}", client_key,
                 now, game, tod::clock_text(game), tod::names_text(game), aoc::world::source_name(time.source));
}


// What a use costs in time, and how a charge comes back.
//
// The shape is retail's, read out of captures rather than invented
// (docs/cooldown-clock.md). Three firebolts inside one window come back as
// one item whose `started` and `ends` never move and whose `Charges` count
// 2, 1, 0; `Tank_Vengeance` over forty seconds shows the other half, a
// delta per refill carrying `Charges + 1` and `ends` advanced by one
// cooldown. When the pool is full the entry is removed -- measured to the
// second on five different abilities.
//
// A single-charge ability is the same rule with a maximum of one: spend
// it, and the entry is removed when it comes back. That is exactly what
// retail does with `Tank_Grapple` and the rest.
//
// The cooldown expression is evaluated for this character rather than read
// as a number, because 49 of the 893 records that carry one ask something
// -- `General_Dodge` is 0.4 seconds for a character who bought the skill
// and 0.65 for one who did not. A record with no cooldown sends nothing;
// that is not the same as a cooldown of zero, which is sent.
//
// Returns how many charges the use took, for its receipt
// (abilities/use_receipt.h): a cancel before the use is consumed gives
// them back.
int32_t GameServer::replicate_cooldown(ClientState& cs, const sockaddr_in& addr, const std::string& client_key,
                           const aoc::world::CharacterSnapshot& state, uint64_t ability_id) {
    if (!cs.ability_sync) return 0;
    const auto* definition = ability_catalog().find(ability_id);
    if (!definition || definition->cooldown.empty()) return 0;
    const auto* price = cs.use_cost && cs.use_cost->ability == ability_id ? &*cs.use_cost : nullptr;
    const int32_t charges = price ? aoc::abilities::cooldown_debt(*price) : 1;
    if (!charges) return 0;
    // A sharer of a tag whose entry is running spends from that entry, which
    // keeps the cooldown and charges of the record that opened it (retail's
    // spend protocol-ref finds the entry by `SharesCooldown`,
    // abilities/shared_cooldown.h). Hunt of the Bear pressed with Hunt of the
    // Tiger's entry running is refused before this (`cooldown_ready`); one
    // with a charge left in it spends that charge.
    const auto key = cooldown_key(cs, ability_id);
    // A key other than its own is a catalog sharer (`cooldown_holder`), so it is found.
    const auto* opener = key == ability_id ? definition : ability_catalog().find(key);
    auto& owed = cs.cooldowns[key];
    const auto ceiling = [&] {
        if (key != ability_id) return std::max(1, owed.maximum);
        owed.seconds = static_cast<float>(character_states_.evaluate_expression(
            state.identity.id, definition->cooldown, "cooldown of " + definition->name));
        const auto maximum = definition->cooldown_charges.empty()
            ? 1.0f
            : character_states_.evaluate_expression(state.identity.id,
                                                    definition->cooldown_charges,
                                                    "charges of " + definition->name);
        return std::max(1, static_cast<int32_t>(std::lround(maximum)));
    }();
    if (key != ability_id)
        spdlog::info("[Combat] {} shares {}'s cooldown ({}): it spends from that entry", definition->name,
                     opener->name, definition->shared_cooldown_tag);
    // A pool this character has not spent from yet is full
    // (`ChargedCooldown::spend` sizes it).
    const int32_t had = owed.maximum != ceiling ? ceiling : owed.remaining;
    for (int32_t charge = 0; charge < charges; ++charge) owed.spend(ceiling);
    // Every charge at once, where the house rule says so (playtest): a
    // full Salvo looses six arrows, and one pressed after a single charge
    // came back looses one. The pool then refills a charge per cooldown
    // as ever.
    if (definition->spends_every_charge && charges > 0 && had > 1) {
        cs.volley_shots = had;
        spdlog::info("[Combat] {} spends all {} charges: {} shots", definition->name, had, had);
        owed.spent += owed.remaining;
        owed.remaining = 0;
    }
    if (price && !price->triggers_cooldown) return std::max(0, had - owed.remaining);
    // The cooldown starts when the cast does *not*: retail's delta for
    // `Mage_Frostbolt` arrives 1.946 s after the trigger and its cast end
    // is 1.3251, while `Mage_Firebolt`, which has no cast at all, is
    // answered in 0.282 -- the round trip. On the wall clock, through the
    // same rate every hit is read on: retail's caster had a stat of
    // 0.888, which plays Frostbolt at 0.8065 and fills its bar at 1.643 s,
    // and 1.643 plus the round trip is the 1.946 measured.
    const auto* timing = timing_catalog().find(definition->name);
    // Every cooldown reads the step the client played. A Music's Off montage
    // (`ABLT_Bard_Music_Off`, step 3) has no cast at all (`cast_end` null in design/ability-gates.json),
    // so its charge comes back at once; read off step 0, the Off press held the shared `Bard_Music`
    // charge for the instrument's 1.99 s cast it never played, and a Melody pressed again within that
    // was refused `cooldown` (#1117).
    const int animation = cs.last_trigger_ability == ability_id ? cs.last_trigger_animation : 0;
    const auto played = timing ? timing->for_step(animation) : aoc::abilities::AbilityTiming{};
    const double rate = montage_speed(client_key, definition, animation);
    // Align a cast-time ability's cooldown start with its `AoCAnimNotify_DeferredAbilityConsumption`
    // notify on the branched wall clock (`remember_use` uses the exact same `at_wall`), falling
    // back to `cast_end` when the montage carries no consumption notify (#1705).
    const double cast = aoc::net::cooldown_delay_seconds(
        played, definition->consumes_at(animation), rate,
        cast_sections().resume_at(definition->name, animation));
    const auto steady_now = std::chrono::steady_clock::now();
    const double start_delay = cast > 0.0 && cs.last_trigger_ability == ability_id && cs.ability_start > steady_now
        ? std::chrono::duration<double>(cs.ability_start - steady_now).count()
        : 0.0;
    owed.due_at = synchronized_seconds() + start_delay + cast;
    // Read before start_cooldown: a parked cut it fires can refill and erase `owed`.
    const auto left = owed.remaining;
    if (cast <= 0.0) start_cooldown(cs, addr, client_key, key, opener->name);
    return std::max(0, had - left);
}


/// Whether the player has a live mob selected -- the only enemy there is
/// to select. A confirmation asks it before it fills `Targets`
/// (`confirm_ability`), and a sweep that gathers its own targets asks it
/// before it gathers unaimed. An activation requirement's
/// `IsApplicableTarget(GetTarget(), ...)` does not: that reads the whole
/// selection (`selection_of`).
///
/// A creature the player may not harm is no enemy: a party member or other
/// friendly bot (`player_may_harm`, `TestBots::permissions_of`) selected
/// while Raining Death gathers its own targets left the volley to the
/// selection, which `strike_active_target` refuses (t_a6c4babf).
bool GameServer::selects_enemy(const ClientState& cs) {
    if (!cs.active_target.is_valid()) return false;
    const auto* aimed = npc_combat().find(cs.active_target.ObjectId);
    return aimed && npc_observed(cs, aimed->actor_guid) && player_may_harm(cs, *aimed);
}


/// The caster's cooldowns, for the expressions that ask about them
/// (`EffectUse::remaining_cooldown`): Piercing Shot's cost while
/// Lightning Reload stands asks `GetRemainingAbilityCooldown` (playtest
/// 1254afcc). The rest of the caster's history -- its last projectile and
/// its last and current ability, for `Ranger_Dash` -- is develop's
/// `AbilityHistory` (19d7d54e), told to the requirement in `may_use`.
/// And the cast the caster is in the middle of (`running_cast`), {0, 0}
/// when none: Divine Infusion's requirement and price ask about it
/// (`EffectUse::cast_progress`, abilities/cast_progress.h).
void GameServer::fill_history(aoc::world::EffectUse& use, const ClientState& cs, const std::string& client_key) {
    use.remaining_cooldown = [this, &cs](uint64_t ability) -> float {
        const auto owed = cs.cooldowns.find(cooldown_key(cs, ability));
        if (owed == cs.cooldowns.end() || owed->second.remaining > 0) return 0.0f;
        return static_cast<float>(std::max(0.0, owed->second.refill_at - synchronized_seconds()));
    };
    const auto cast = running_cast(cs, client_key, std::chrono::steady_clock::now());
    use.cast_progress = cast ? cast->progress : aoc::abilities::CastProgress{};
}



/// What `GetProgressDuration("DefaultGroup")` and
/// `GetAbilityProgressRatio("DefaultGroup")` ask about: the last active use's
/// progress group (abilities/cast_progress.h, `running_cast`), counted from
/// where the use really began (`ability_start`). A full bar retains ratio 1
/// until the instance leaves this path, rather than becoming an absent group.
/// A montage that branches has left its cast once its release went out or the
/// client reported its branch (`cast_released`); one that does not branch is
/// read off the clock alone, since `release_cast` marks it released at once.
///
/// The bar is the step's AoCProgressEnd at the use's own play rate -- the
/// speed stat its item carries (`cast_speed_stat`) -- and not at the rate the
/// montage plays at (`montage_speed`, which stretches around the lock
/// windows). Retail priced by the first: its Judgment, at 0.833918, has a
/// 2.9976 / 0.833918 = 3.5946 s bar, and Divine Infusion 1.979 s in cost
/// 32.24 Divine Power (1.612 s left); the montage's own 0.819 would make the
/// bar 3.659 s and the price 33.6. Its server's own release of the same cast,
/// with no Divine Infusion, went out 3.638 s after the confirmation
/// ("Judgement+Divine_infusion_0%._divine_power.pcap") -- after 3.5946,
/// before 3.659. This server's own schedule of the cast -- its hits, its
/// release, its cooldown -- stays on the montage's rate, and `left` is what
/// is left of that.
std::optional<GameServer::RunningCast> GameServer::running_cast(const ClientState& cs, const std::string& client_key,
                                        std::chrono::steady_clock::time_point now) {
    // The native group selector scans ActiveAbilities (CL439850 probe
    // protocol-ref). A named end removes the item before the expiry timer
    // clears last_trigger_live; that stale slot is no longer an active group.
    if (!cs.last_trigger_ability || !cs.active_ability_items.contains(cs.last_trigger_ability)
        || !cs.ability_start.time_since_epoch().count()) return std::nullopt;
    const auto* definition = ability_catalog().find(cs.last_trigger_ability);
    const auto* timing = definition ? timing_catalog().find(definition->name) : nullptr;
    if (!timing) return std::nullopt;
    RunningCast cast;
    cast.definition = definition;
    cast.step = cs.last_trigger_animation;
    const auto played = timing->for_step(cast.step);
    cast.cast_end = played.cast_end;
    cast.rate = montage_speed(client_key, definition, cast.step);
    cast.resume = cast_sections().resume_at(definition->name, cast.step);
    const auto speed = cast_speed_stat(client_key, definition);
    if (!(cast.cast_end > 0) || !(cast.rate > 0) || !(speed > 0)) return std::nullopt;
    const auto elapsed = std::chrono::duration<double>(now - cs.ability_start).count();
    const auto progress = aoc::abilities::running_cast(cs.last_trigger_live, cast.resume > 0 && cs.cast_released,
                                                       cast.cast_end / speed, elapsed);
    if (!progress) return std::nullopt;
    cast.progress = *progress;
    cast.left = std::max(0.0, played.at_wall(cast.cast_end, cast.rate, 0.0) - elapsed);
    return cast;
}


// ---- A use that strikes the caster's own running cast -------------------
//
// `Cleric_DivineInfusion` (bug #6) has no montage of its own and one hit,
// on its caster, whose only work is `Generic_CompleteCast`: the cast the
// Cleric is in the middle of completes now (abilities/progress_modifiers.h,
// abilities/cast_progress.h). Retail, "Divine_infusion+Judgement_50%_
// divine_power.pcap", in one packet 1.979 s into Judgment's 3.5946 s bar:
// Divine Infusion's hit confirmed on the Cleric with no stat mod, Judgment's
// item again with NumDisruptiveHits 1 and TotalDisruptionSeconds -999.0 and
// its counter unchanged, and Divine Power 54.06 -> 21.82; 94 ms later the
// jump to CastComplete, and Judgment's heal 36 ms after that. Divine
// Infusion itself never gets an item of its own, and ends nothing.
//
// Through the general path it would have been a use like any other: queued
// behind the very cast it is meant to complete, that cast ended as
// superseded, and the single `last_trigger_*` slot taken -- the cast
// cancelled, not completed.

/// Whether a use is nothing but a progress modifier on its caster's running
/// cast: no montage of its own, and a Self hit that carries one. Divine
/// Infusion, alone among the game's abilities (test_notify_hits).
bool GameServer::modifies_running_cast(const aoc::abilities::AbilityDefinition& definition) {
    return !timing_catalog().find(definition.name)
        && !aoc::abilities::cast_modifying_hits(definition.id, ability_hits(), effect_records()).empty();
}



GameServer::ModifierCaster GameServer::modifier_caster(const ClientState& cs, const std::string& client_key,
                               const aoc::world::CharacterSnapshot& state) {
    ModifierCaster caster;
    caster.use = effects().use_of(state, 1.0f, true);
    caster.use.caster_in_combat = player_in_combat(client_key);
    fill_history(caster.use, cs, client_key);
    caster.actor = character_actor(client_key);
    return caster;
}


/// The cast a progress modifier has completed, released now
/// (`modify_running_cast`, `apply_cast_modifiers`). A montage that branches
/// leaves its loop now -- the jump, its hits onto the branch, its field -- as
/// `release_cast` would once the bar filled, and without its grace: nothing
/// the client sends will branch it. One that does not branch has nothing to
/// jump to; its landings moved with its clock, and a field waiting for it
/// stands now, as `release_cast`'s branchless path stands it once that clock
/// reaches the cast end -- here and not left to it, since `release_cast`
/// returns at once for a cast already marked released and the field would be
/// lost (`Bard_Saga`'s Apocalypse and `Ranger_VineField` wait like that).
/// `why` is for the log.
void GameServer::release_completed_cast(ClientState& cs, const sockaddr_in& addr, const std::string& client_key,
                            const RunningCast& cast, const std::string& why) {
    if (cast.resume > 0) {
        leave_cast_loop(cs, addr, client_key, cast.definition, cast.step, static_cast<float>(cast.resume), why);
    } else {
        stand_pending_zone(cs, client_key);
        cs.cast_released = true;
    }
}


/// The use, paid for and consumed by `run_admitted_trigger`, does what its
/// hit does: confirmed on the caster, each progress modifier whose trigger
/// holds -- behind its hit's own requirement, as `evaluate_progress_modifiers`
/// asks it -- is summed, and the running cast is told and moved -- completed,
/// for `Generic_CompleteCast`'s -999 s. With no cast running it does nothing
/// more; `may_use` refuses such a press before it is paid for, so that is
/// only a bar that filled in between.
void GameServer::modify_running_cast(ClientState& cs, const sockaddr_in& addr, const std::string& client_key,
                         const aoc::world::CharacterSnapshot& state,
                         const aoc::abilities::AbilityDefinition& definition,
                         const aoc::protocol::emit::AbilityTrigger& trigger) {
    const auto now = std::chrono::steady_clock::now();
    cs.refusals.clear();
    const auto modifying = aoc::abilities::cast_modifying_hits(definition.id, ability_hits(), effect_records());
    const auto cast = running_cast(cs, client_key, now);
    spdlog::info("[Combat] {} uses {} ({:#x}), instance {}, on {}", state.identity.name, definition.name,
                 definition.id, trigger.client_instance_id,
                 cast ? fmt::format("its running {} ({:.3f}s of {:.3f}s left)", cast->definition->name,
                                    cast->progress.remaining(), cast->progress.duration)
                      : std::string("no running cast"));
    cs.current_use.admitted = true;
    cs.current_use.traced = true;
    spdlog::info("{}", aoc::net::use_line({state.identity.name, trigger.client_instance_id,
                                           ability_catalog().label(definition.id), std::nullopt, "",
                                           cs.current_use.cost, std::nullopt}));
    {
        aoc::net::CastFacts facts;
        facts.use = static_cast<long long>(trigger.client_instance_id);
        facts.client_key = client_key;
        facts.actor = state.identity.name;
        facts.weapon = cs.weapon_skill_line;
        facts.ability = ability_catalog().label(definition.id);
        facts.combo_step = trigger.animation_index;
        facts.cost = cs.current_use.cost;
        aoc::net::CombatLog::instance().emit(aoc::net::cast_event(facts));
    }
    // Its hit lands on the caster whatever it finds there, as retail's
    // confirmation does: no stat mod, its own OnHitFX for the client to play.
    for (const auto* hit : modifying) confirm_cast_modifier(cs, addr, client_key, definition.id, hit->id);
    if (!cast) return;
    const auto caster = modifier_caster(cs, client_key, state);
    const auto strike = aoc::abilities::evaluate_progress_modifiers(
        modifying,
        [&](const std::string& expression, const std::string& what) {
            return effects().passes(expression, caster.actor, now, what, &caster.use);
        },
        [&](const std::string& expression, const std::string& what) {
            return effects().number_of(expression, caster.actor, now, what, &caster.use);
        });
    if (!strike.struck) {
        spdlog::info("[Combat] {} leaves {} as it was: no progress modifier of it applies", definition.name,
                     cast->definition->name);
        return;
    }
    // Whether it completes is the bar's question, read at the use's play rate
    // (what the price read); how far this server's own schedule of the cast
    // moves is that schedule's, which runs at the montage's rate: by all that
    // is left of it for a completion (`RunningCast::left`), by the seconds
    // otherwise.
    const bool completes = aoc::abilities::completes_cast(cast->progress.remaining(), strike.seconds);
    cs.cast_disruptive_hits += strike.struck;
    cs.cast_disruption_seconds += static_cast<float>(strike.seconds);
    send_cast_disruption(cs, addr, client_key);
    move_running_cast(cs, *cast, completes ? -cast->left : strike.seconds, now);
    spdlog::info("[Combat] {} {} {} ({} hit(s), {:+.0f}s; {:.3f}s of its bar were left, {:.3f}s of this server's "
                 "schedule)", definition.name, completes ? "completes" : "moves", cast->definition->name,
                 strike.struck, strike.seconds, cast->progress.remaining(), cast->left);
    if (!completes) return;
    release_completed_cast(cs, addr, client_key, *cast, "completed by " + definition.name);
}


/// A montage-bearing cast whose own Self hit carries a progress modifier --
/// `Mage_Blink_Accelerative`, a key of Arcane Volley, Fireball, Frostbolt and
/// Lightning Strike (abilities/progress_modifiers.h) -- completes itself while
/// Accelerative stands. Called by `run_admitted_trigger` once the use is
/// established and its landings are queued, so a branch can rebase them; it
/// touches only the use's own cast (`running_cast` must be this ability's) and
/// leaves Divine Infusion's path (`modify_running_cast`) alone. The hit's
/// requirement and each modifier's trigger are the effect engine's to answer;
/// a buff that is absent (no passive, never cast, expired, spent) answers no
/// and the cast runs its normal length. When one applies the cast completes the
/// way `modify_running_cast` completes it (`release_completed_cast`), and the
/// hit's recursion spends Accelerative through the engine's own landing and
/// removal (`Mage_Blink_Accelerative_Expire`, `removes`, `max_removed` 1),
/// once. The wire carries no hit confirmation or disruption item here: none
/// was captured for Accelerative, so only the schedule and the branch are
/// moved.
void GameServer::apply_cast_modifiers(ClientState& cs, const sockaddr_in& addr, const std::string& client_key,
                          const aoc::world::CharacterSnapshot& state,
                          const aoc::abilities::AbilityDefinition& definition) {
    const auto modifying = aoc::abilities::cast_modifying_hits(definition.id, ability_hits(), effect_records());
    if (modifying.empty()) return;
    const auto now = std::chrono::steady_clock::now();
    const auto cast = running_cast(cs, client_key, now);
    if (!cast || cast->definition->id != definition.id) return;
    const auto caster = modifier_caster(cs, client_key, state);
    const auto plan = aoc::abilities::plan_cast_modifiers(
        modifying, std::optional<aoc::abilities::CastProgress>(cast->progress), effect_records(),
        [&](const std::string& expression, const std::string& what) {
            return effects().passes(expression, caster.actor, now, what, &caster.use);
        },
        [&](const std::string& expression, const std::string& what) {
            return effects().number_of(expression, caster.actor, now, what, &caster.use);
        });
    if (!plan.struck) {
        spdlog::debug("[Combat] {} runs its normal length: no progress modifier of it applies", definition.name);
        return;
    }
    const auto snapshot = std::optional<aoc::world::CharacterSnapshot>(state);
    for (const auto* spent : plan.consume)
        land_effects(cs, addr, client_key, snapshot, caster.actor, definition.id, spent->id, 1.0f, caster.actor);
    move_running_cast(cs, *cast, plan.completes ? -cast->left : plan.seconds, now);
    spdlog::info("[Combat] {} {} itself ({} modifier(s), {:+.0f}s; {:.3f}s of its bar were left, {:.3f}s of this "
                 "server's schedule), {} spent", definition.name, plan.completes ? "completes" : "moves", plan.struck,
                 plan.seconds, cast->progress.remaining(), cast->left, plan.consume.size());
    if (!plan.completes) return;
    release_completed_cast(cs, addr, client_key, *cast, "completed by its own " + definition.name + " modifier");
}


/// The running cast's item again, as its confirmation sent it, with what
/// has been done to its progress (`ClientState::cast_disruptive_hits`): its
/// counter unchanged, so the client moves no montage for it -- retail's
/// packet 337 (protocol/emit/active_ability_codec.h).
void GameServer::send_cast_disruption(ClientState& cs, const sockaddr_in& addr, const std::string& client_key) {
    namespace emit = aoc::protocol::emit;
    if (!cs.ability_sync) return;
    const auto item = cs.active_ability_items.find(cs.last_trigger_ability);
    if (item == cs.active_ability_items.end() || cs.last_confirm_item.ability_id != cs.last_trigger_ability) return;
    auto ability = cs.last_confirm_item;
    ability.disruptive_hits = cs.cast_disruptive_hits;
    ability.disruption_seconds = cs.cast_disruption_seconds;
    const uint32_t key = ++cs.ability_array_key;
    try {
        const auto block = emit::ActiveAbilityCodec::active_ability(ability_component_guid(client_key), key,
                                                                    item->second, ability);
        aoc::net::WireJournal::instance().record("disruption", block.data(), block.bit_pos());
        if (!send_reliable_blocks(cs, addr, client_key, kPawnChannel, block)) {
            spdlog::warn("[Combat] The disruption of instance {} could not be sent to {}", item->second, client_key);
            return;
        }
        spdlog::info("[Combat] Ability instance {} disrupted for {} (key {}): {} hit(s), {:.0f}s", item->second,
                     client_key, key, ability.disruptive_hits, ability.disruption_seconds);
    } catch (const std::exception& ex) {
        spdlog::warn("[Combat] The disruption for {} was not built: {}", client_key, ex.what());
    }
}


/// Moves this server's own schedule of the running cast by `seconds` on the
/// wall clock (negative is sooner): where its clock began, when the caster
/// is free again and when its use ends (`ability_start`,
/// `animation_free_at`, `expire_active_ability`), the use's history, when
/// its cooldown starts -- at the cast's end, `replicate_cooldown` -- and,
/// for a montage whose branch does not rebase its hits, its landings past the
/// cast's end (`aoc::net::shift_cast_hits`). Projectile montages are skipped by
/// `rebase_hits_on_branch`, so their landings move here even with a branch.
/// None of it into the past.
///
/// And the use's receipt (abilities/use_receipt.h, `moved_with_cast`), which
/// a cancel reads (`aoc::net::cancelled_by`, `settle_cancel`, the cancel's
/// `launched`, `cast_cancelled_by_movement`): its montage's start, the moment it lets
/// the character go and, past the cast's end, its consumption move with the
/// rest. Left where `remember_use` put them, a roll after Divine Infusion had
/// completed a cast with no branch (`Cleric_Resurrect`) read that cast as not
/// yet consumed until its old notify and gave its price and its charge back;
/// and any completed cast read as still playing until its old end, so a roll
/// or a stun in that gap still "cancelled" it. `AOC_DIVINE_INFUSION_RECEIPT_OFF=1`
/// leaves the receipt where it was (docs/dev-settings.md).
void GameServer::move_running_cast(ClientState& cs, const RunningCast& cast, double seconds,
                       std::chrono::steady_clock::time_point now) {
    const auto by = std::chrono::duration_cast<std::chrono::steady_clock::duration>(
        std::chrono::duration<double>(seconds));
    cs.ability_start += by;
    if (cs.animation_free_at.time_since_epoch().count()) cs.animation_free_at = std::max(cs.animation_free_at + by, now);
    cs.ability_history.shift(cs.last_trigger_ability, by, now);
    if (const auto owed = cs.cooldowns.find(cooldown_key(cs, cs.last_trigger_ability));
        owed != cs.cooldowns.end() && owed->second.due_at > 0.0)
        owed->second.due_at = std::max(synchronized_seconds(), owed->second.due_at + seconds);
    const auto* timing = timing_catalog().find(cast.definition->name);
    const bool branch_rebases_hits = cast.resume > 0 && timing && timing->for_step(cast.step).fires.empty();
    aoc::net::shift_cast_hits(cs.pending_hits, cs.last_trigger_ability, cs.last_trigger_instance, cast.cast_end,
                              by, now, branch_rebases_hits);
    if (!branch_rebases_hits && cs.pending_vessel
        && cs.pending_vessel->ability == cs.last_trigger_ability
        && aoc::net::hit_is_last_trigger_use(cs.pending_vessel->instance, cs.last_trigger_instance)
        && cs.pending_vessel->montage >= cast.cast_end && cs.pending_vessel->due > now)
        cs.pending_vessel->due = std::max(cs.pending_vessel->due + by, now);
    static const bool receipt_stays = aoc::config::dev_settings::flag("AOC_DIVINE_INFUSION_RECEIPT_OFF");
    if (receipt_stays) return;
    if (auto* receipt = aoc::abilities::receipt_of(cs.use_receipts, cs.last_trigger_ability, cs.last_trigger_instance))
        receipt->moved_with_cast(by, cast.cast_end, now);
}


/// A cast modifier's own hit, confirmed on its caster as retail confirms
/// Divine Infusion's: hit and source the ability's, instigator, source and
/// target the caster, no stat mod (packet 337).
void GameServer::confirm_cast_modifier(ClientState& cs, const sockaddr_in& addr, const std::string& client_key, uint64_t ability,
                           uint64_t hit) {
    std::array<double, 3> here{};
    if (cs.position_current) {
        const auto& at = *cs.position_current;
        here = {static_cast<double>(at[0]), static_cast<double>(at[1]), static_cast<double>(at[2])};
    }
    send_hit_confirmation(cs, addr, client_key,
                          {aoc::protocol::emit::AbilityComponentCodec::kAbilityTypeId, ability, hit, 0, true},
                          player_guid(allocate_player_block(client_key).pawn), here, 0.0f, 0.0f, "themself", 0);
}


/// What a use costs, priced for this character and taken from its
/// pools (abilities/ability_cost.h). The record's expressions are
/// evaluated the way an effect's are, against the character as it
/// stands -- `Mage_Frostbolt` asks how many of a certain effect stand on
/// its caster -- so `GetOwner()`, `GetEffectCount` and `EvalFormula` all
/// answer. A stat that is not one of the three pools (a class resource
/// such as Divine Power or Momentum) is priced but not yet kept, and is
/// left unpaid with a note in the log. Refuses when a cost cannot be
/// priced or a pool cannot cover it; a refused use pays nothing.
/// Whether the record lets this character begin the use at all.
///
/// Two rules, both the record's own and neither invented here:
///
/// `ActivationRequirements` is an expression -- 205 of the 2130 carry
/// one, `GetEffectCountByTag(GetInstigator(), "pet.summon") > 0` among
/// them -- and is evaluated in the caster's own context, the same way a
/// cost and an effect's trigger are. One that cannot be evaluated
/// refuses the use rather than waving it through, which is what a cost
/// that cannot be priced does. Its `GetTarget()` is what the ability is
/// aimed at, the player's selection (`selection_of`): `Rogue_Kick` wants
/// an enemy selected, or `Rogue_Advantage` on the rogue. It is also told
/// the caster's own history (`ClientState::ability_history`: what it last
/// used and when it last loosed a projectile), whether it is moving and
/// whether it is in a fight (`IsMoving`, `IsInCombat` -- `General_Rest` is
/// `!IsInCombat(GetInstigator())`, and with no answer it was refused).
///
/// `WeaponRequirement` names what has to be equipped, not what is
/// drawn: retail's `CanUseAbility` (`UAoCAbilityComponent::CanUseAbility`,
/// protocol-ref) switches on it at protocol-ref and asks
/// `EquipmentContainer` (+0x1C10, client type layout)
/// rather than `bIsUsingRangedWeapon`: `RequiresMelee` (58 records) wants
/// an item in slot 15 / `EquipSlot::Primary` (protocol-ref),
/// `RequiresRanged` (15 records) wants one in slot 17 /
/// `EquipSlot::Ranged` (protocol-ref) -- both through
/// `UItemStorageComponent` vtbl+0x608 (protocol-ref, 0 for an occupied
/// slot, 5 for an empty one) -- and anything else fails with
/// `InvalidWeapon` (41). A Ranger with a bow on their back and a spear
/// drawn still fires `Ranger_Salvo` (docs/open-defects.md, "Ranger_Salvo
/// kept firing while a melee weapon was drawn").
///
/// The drawn set (`bIsUsingRangedWeapon`,
/// `CharacterCombatInformationComponent`+0x200,
/// client type layout) matters only for a record that
/// *is* a worn weapon's own basic attack
/// (`AbilityLoadout::is_weapon_attack`), the one case `CanUseAbility`
/// reads it for instead of the slot (protocol-ref-protocol-ref): that
/// ability is whichever weapon is in hand, not a fixed one.
///
/// `RequiresFishing` and `RequiresFishingRodAndLure` (values 3 and 4,
/// `EAbilityWeaponRequirement`, client type layout --
/// carried by `Economy_FishingCast`, `Economy_SportFishingCast` and
/// `FISHING_PLAYER_*`; `design generator:119` labels them
/// `fishing`/`fishing_rod_and_lure`, docs/open-defects.md) are the remaining
/// eight and are not checked: nothing here reads a fishing rod or a
/// lure, and refusing on a guess would take away abilities that work.
///
/// A stun or a knockdown on the caster is not asked about here. It
/// refuses every trigger, catalogued ability or not, and so is asked
/// before this is called (`world::lock_refusing_use`, in
/// `handle_ability_trigger`).
///
/// A silence and a disarm do not refuse anything here, though their
/// records say they constrain ability activation
/// (`CrowdControlConstraint.AbilityActivation`): which abilities they
/// constrain is a filter expression on an ability-disable record the
/// crowd-control record names, and neither table is exported. There is
/// no `CasterSilenced` or `CasterDisarmed`; there is `Disabled` (22 of
/// 53), which is likely what a silence or a disarm reports -- but which
/// abilities it covers is still the unexported
/// `FAbilityDisableRecordBase::Filter`, so nothing is refused
/// (docs/open-defects.md).
///
/// A refusal here ends the client's own predicted instance
/// (`end_refused_trigger`, from `run_admitted_trigger`), the way retail's
/// `HandleServerQueuedAbility` (protocol-ref) answers any `CanUseAbility`
/// failure but `CastInProgress`. No RPC carries an `EAbilityFailureType`
/// either way -- in the SDK it is only the result of the client's own
/// `CanUseAbility` and the argument of its local `OnAbilityFailure`
/// delegate -- so saying why is the client's part, from what it sees
/// standing on its own character.
aoc::abilities::EffectBreakPlan GameServer::effect_break_plan(
    const std::string& client_key, const aoc::world::CharacterSnapshot& state,
    const aoc::abilities::AbilityDefinition* definition, std::chrono::steady_clock::time_point now) {
    if (!definition) return {};
    const auto actor = character_actor(client_key);
    auto use = effects().use_of(state, 1.0f, true);
    return aoc::abilities::plan_effect_breaks(*definition, state.status_effects, now,
        [&](const std::string& expression) {
            return effects().number_of(expression, actor, now, "CanBreakEffects of " + definition->name, &use);
        });
}


/// Takes a toggle off its caster: the ability's own effects the character holds (`own`, with the engine's copy of
/// each) and the ones only the engine holds (`engine_held`, a Fighter Form's), as a switch-off press does
/// (`apply_ability_effects`, the `toggles` branch). Taken off, a Form's entry fires its record's `remove` list.
/// Whether anything came off.
bool GameServer::take_off_toggle(ClientState& cs, const sockaddr_in& addr, const std::string& client_key,
                     const aoc::world::CharacterSnapshot& state, const std::vector<uint64_t>& own,
                     const std::vector<uint64_t>& engine_held, const char* why) {
    const auto actor = character_actor(client_key);
    const auto now = std::chrono::steady_clock::now();
    bool any = false;
    for (const auto id : own) {
        if (!character_states_.has_effect(state.identity.id, id)) continue;
        if (const auto standing = effects().standing_effect(actor, id)) effects().take_off(actor, *standing, now);
        character_states_.remove_effect(state.identity.id, id);
        hide_effect(cs, addr, client_key, id);
        const auto* record = effect_records().find_by_id(id);
        spdlog::info("[Combat] {} {} for {}", record ? record->name : std::to_string(id), why, state.identity.name);
        any = true;
    }
    for (const auto id : engine_held) {
        const auto standing = effects().standing_effect(actor, id);
        if (!standing) continue;
        effects().take_off(actor, *standing, now);
        spdlog::info("[Combat] {} {} for {}", standing->name, why, state.identity.name);
        any = true;
    }
    return any;
}


/// (#984) The toggles a skill-window build took away: every toggle ability a rank of `before` granted that no rank of
/// `after` grants any more comes off its caster, as the switch-off press takes it off. Ranger Hunts are infinite
/// (`bInfiniteDuration`) and only a second press ever ended them, so a refunded Hunt kept its stat bonus until the
/// next login. The build compared is the final one, after cascading refunds: a refund and a re-buy in the same request
/// keeps the toggle on, as the Melody check beside it does.
void GameServer::end_refunded_toggles(ClientState& cs, const sockaddr_in& addr, const std::string& client_key,
                          const std::vector<aoc::world::SkillPurchase>& before,
                          const aoc::world::CharacterSnapshot& after) {
    std::set<uint64_t> granted_after;
    for (const auto& purchase : after.skills)
        if (skill_tree_catalog().tree_has_rank(purchase.tree, purchase.rank))
            if (const auto ability = skill_tree_catalog().ability_of_rank(purchase.rank)) granted_after.insert(ability);
    std::set<uint64_t> lost;
    for (const auto& purchase : before)
        if (skill_tree_catalog().tree_has_rank(purchase.tree, purchase.rank))
            if (const auto ability = skill_tree_catalog().ability_of_rank(purchase.rank);
                ability && !granted_after.count(ability))
                lost.insert(ability);
    for (const auto ability : lost) {
        const auto* definition = ability_catalog().find(ability);
        if (!definition) continue;
        if (!definition->toggle()) {
            // (#1608) A switch the record does not tag: Summoner's Bond puts the endless `Summoner_Bond` on the
            // Summoner and only its own later press (`Summoner_Bond_Untoggle`) takes it off
            // (abilities/refunded_switches.h). The engine holds it; the pet's `Summoner_Bond_Pet`, kept on by it,
            // comes off at the pet's next step (`step_pet`).
            const auto switched = aoc::abilities::switched_self_effect_ids(definition->id, ability_hits(),
                                                                           effect_records());
            if (!switched.empty()
                && take_off_toggle(cs, addr, client_key, after, {}, switched, "comes off with its refunded skill"))
                spdlog::info("[Skills] {} refunded {}: its switch is off", after.identity.name, definition->name);
            continue;
        }
        const auto* ability_effects = ability_effect_catalog().find(definition->id);
        if (!ability_effects) continue;
        const auto* timing = timing_catalog().find(definition->name);
        const auto zones = lingering_catalog().left_by(definition->name);
        const auto* field = zones.empty() ? nullptr : zones.front();
        auto own = aoc::abilities::toggle_own_effect_ids(*ability_effects, definition, timing, effect_records(),
                                                         temporary_health_stat_id(), field);
        auto engine_held = aoc::abilities::engine_held_toggle_ids(
            *ability_effects, definition, self_landing_effects(client_key, *definition, 0));
        // The toggle's infinite effect can be its Self hit's, held by the engine alone: Hunt of the Tiger's own
        // `Ranger_HuntOfTheTiger` (design/ability-effects.json) is not one of the press's own effects, and no second
        // press will come now to take it off. Every effect the ability names, then: off the sheet where it is held
        // there, and off the engine where it is written to stand for good.
        for (const auto& effect : ability_effects->effects) {
            if (std::find(own.begin(), own.end(), effect.id) == own.end()) own.push_back(effect.id);
            const auto* record = effect_records().find_by_id(effect.id);
            if (record && record->infinite_duration
                && std::find(engine_held.begin(), engine_held.end(), effect.id) == engine_held.end())
                engine_held.push_back(effect.id);
        }
        if (take_off_toggle(cs, addr, client_key, after, own, engine_held, "comes off with its refunded skill"))
            spdlog::info("[Skills] {} refunded {}: its toggle is off", after.identity.name, definition->name);
    }
}


bool GameServer::may_use(ClientState& cs, const std::string& client_key, const aoc::world::CharacterSnapshot& state,
             const aoc::abilities::AbilityDefinition& definition, uint64_t primary_weapon, uint64_t ranged_weapon,
             int32_t animation_index) {
    // CanUseAbility146B9679E evaluates each live CC's authored disable
    // filter against this ability. AnimationRequest=None does not exempt
    // Ground Pound's short launch lock. Use the same reviewed break plan
    // as admission; nothing is removed until all gates and payment succeed.
    const auto disable_now = std::chrono::steady_clock::now();
    const auto breaks = effect_break_plan(client_key, state, &definition, disable_now);
    const auto disabled = aoc::combat::ability_disabling_effect(definition, state.status_effects,
        effect_records(), crowd_control_records(), disable_now, &breaks);
    if (disabled.effect) {
        note_refusal(client_key, state.identity.name, definition.name,
                     disabled.unresolved ? aoc::abilities::Refusal::Unpriced : aoc::abilities::Refusal::Requirement,
                     disabled.unresolved ? "crowd-control disable filter is unavailable" : disabled.effect->name);
        return false;
    }
    if (definition.name == "Cleric_Resurrect" && !selected_dead_player(cs, client_key, definition.id)) {
        note_refusal(client_key, state.identity.name, definition.name, aoc::abilities::Refusal::Requirement,
                     "select a dead friendly player in range");
        return false;
    }
    if (!ability_use_visible(cs, client_key, definition, animation_index)) {
        note_refusal(client_key, state.identity.name, definition.name, aoc::abilities::Refusal::Requirement,
                     "actual target is out of line of sight");
        return false;
    }
    // Economy_SportFishingChum's requirement -- IsWithinFishingGround, !IsWithinActiveFishingGround,
    // !HasHookedFish -- which the evaluator has no functions for: the grounds answer it
    // (sport_fishing.inl).
    if (const auto chum = sport_fishing_requirement(client_key, state, definition)) {
        if (!*chum)
            note_refusal(client_key, state.identity.name, definition.name, aoc::abilities::Refusal::Requirement,
                         "not in a fishing ground that can be chummed");
        return *chum;
    }
    // General_DropCrate asks for a crate on the back, which the evaluator
    // has no function for; the inventory answers it (crate_drop.inl,
    // playtest).
    if (const auto carrying = crate_drop_requirement(client_key, state, definition)) {
        if (!*carrying)
            note_refusal(client_key, state.identity.name, definition.name, aoc::abilities::Refusal::Requirement,
                         "no crate on the back to drop");
        return *carrying;
    }
    // Economy_FishingCast asks `HasValidEquipment(GetInstigator(), EEquipSlot::FishingRod)`, which the
    // evaluator has no function for either; the inventory answers it, and a broken rod refuses
    // (fishing.inl, docs/fishing.md).
    if (const auto rod = fishing_requirement(client_key, state, definition)) {
        if (!*rod)
            note_refusal(client_key, state.identity.name, definition.name, aoc::abilities::Refusal::Requirement,
                         "no usable fishing rod in slot 35");
        return *rod;
    }
    // A toggle already on is a switch-off press, not a fresh activation
    // of it: a requirement of the kind the three Fighter Forms carry,
    // `GetEffectCount(GetInstigator(), <the Form's own effect>) == 0`
    // (design/ability-definitions.json, Fighter_FormOfCelerity,
    // _FormOfFerocity and _FormOfFluidity), is true only while the
    // toggle is off, and evaluating it on the press meant to take it off
    // would refuse that press. A Form's own effect carries no stat
    // modifier (design/ability-effects.json), so the press holds nothing
    // of it and `toggle_own_effect_ids` is empty for it
    // (test_effect_lifetime): the engine holds it, put on by the Form's
    // own Self hit, and `abilities::engine_held_toggle_ids` names it for
    // the montage this press plays. `apply_ability_effects` (the
    // `toggles` branch) answers "is this press a switch-off" from the
    // same two lists -- the ability's own effect ids
    // (`abilities::toggle_own_effect_ids`, which walks the same filters
    // that build its `going_on`) against `character_states_.has_effect`,
    // and the Form's against the engine (`EffectEngine::standing_effect`)
    // -- asked here first, rather than a second opinion that could
    // disagree with it about the same press. The weapon requirement below
    // still applies either way: nothing here says a Form comes off
    // without the weapon it went on with.
    //
    // Whether retail's own client refuses a re-press of a Form before it
    // ever reaches the server -- so this exact path is never exercised
    // there -- is not answered by any of the four sources; this server
    // takes the press either way and lets the switch-off stand.
    bool switching_off = false;
    if (definition.toggle()) {
        if (const auto* ability_effects = ability_effect_catalog().find(definition.id)) {
            const auto* timing = timing_catalog().find(definition.name);
            const auto zones = lingering_catalog().left_by(definition.name);
            const auto* field = zones.empty() ? nullptr : zones.front();
            const auto ids = aoc::abilities::toggle_own_effect_ids(
                *ability_effects, &definition, timing, effect_records(), temporary_health_stat_id(), field);
            const auto engine_held = aoc::abilities::engine_held_toggle_ids(
                *ability_effects, &definition, self_landing_effects(client_key, definition, animation_index));
            const auto actor = character_actor(client_key);
            switching_off = aoc::abilities::toggle_switches_off(
                                ids, [&](uint64_t id) { return character_states_.has_effect(state.identity.id, id); })
                || aoc::abilities::toggle_switches_off(
                       engine_held, [&](uint64_t id) { return effects().standing_effect(actor, id).has_value(); });
        }
    }
    if (!switching_off && !definition.activation_requirement.empty()) {
        // `IsInCombat`/`IsMoving`, answered the same way `drain_held_costs`
        // already answers them for a held ability's own cost: without
        // this, `General_Rest`'s `!IsInCombat(GetInstigator())` and the
        // three Summoner spirit guardians' `!IsMoving(GetInstigator())`
        // threw "no combatant answer" and refused every press, in or out
        // of combat (`EffectContext::call`, `EffectUse::caster_moving`/
        // `caster_in_combat`).
        const auto now = std::chrono::steady_clock::now();
        cs.ability_history.advance(now);
        const auto value = effects().activation_of(definition.activation_requirement,
                                                   character_actor(client_key), state,
                                                   definition.name == "Cleric_Barrier"
                                                       ? friendly_selection(cs, client_key, definition.id) : selection_of(cs),
                                                   cs.position_current, now,
                                                   "activation of " + definition.name,
                                                   aoc::abilities::moving(cs.last_moved_at, now),
                                                   player_in_combat(client_key),
                                                   cs.ability_history.seconds_since_projectile_fire(now),
                                                   cs.ability_history.last_ability(),
                                                   cs.ability_history.using_ability(now),
                                                   [&](aoc::world::EffectUse& use) { fill_history(use, cs, client_key); });
        if (!value || *value == 0) {
            spdlog::info("[Combat] {} cannot use {}: its activation requirement {}",
                         state.identity.name, definition.name,
                         value ? "does not hold" : "could not be evaluated");
            note_refusal(client_key, state.identity.name, definition.name, aoc::abilities::Refusal::Requirement,
                         value ? "activation requirement does not hold" : "activation requirement could not be evaluated");
            return false;
        }
    }
    std::string wanted = definition.weapon_requirement;
    // Some weapon basic attacks (e.g. WeaponCombo_Ranged_Wand) omit RequiredWeaponType in CacheDB while
    // current_item_gameplay_tags (item_hit_tags.cpp:17) reads slot 15/17 from `using_ranged_weapon`. Derive the
    // required set from the equipped weapon's attack catalog so a stale swap cannot read the wrong hand's item (#1271).
    if (wanted.empty()) {
        if (const auto own_set = aoc::abilities::WeaponSetPolicy::set_of_attack(
                &weapon_attack_catalog(), definition.id, primary_weapon, ranged_weapon))
            wanted = *own_set ? "ranged" : "melee";
    }
    // A bot (`!bot login`, net/test_player.h) has no stored inventory, so nothing is ever equipped: its weapon cannot be asked
    // about (docs/self-testing.md), or a bot of a melee or ranged class could cast none of its class's abilities.
    if (!cs.bot && (wanted == "melee" || wanted == "ranged")) {
        using aoc::abilities::AbilityLoadout;
        const bool own_attack = AbilityLoadout::is_weapon_attack(&weapon_attack_catalog(), definition.id,
                                                                 primary_weapon, ranged_weapon);
        if (!AbilityLoadout::weapon_requirement_met(wanted, own_attack, state.using_ranged_weapon,
                                                    primary_weapon, ranged_weapon)) {
            const auto drawn = own_attack ? fmt::format("a {} one is drawn", state.using_ranged_weapon ? "ranged" : "melee")
                                          : std::string("none is equipped");
            spdlog::info("[Combat] {} cannot use {}: it wants a {} weapon and {}", state.identity.name,
                         definition.name, wanted, drawn);
            note_refusal(client_key, state.identity.name, definition.name, aoc::abilities::Refusal::Weapon,
                         fmt::format("wants a {} weapon, {}", wanted, drawn));
            return false;
        }
    }
    return true;
}


/// What the player has selected, as an activation requirement asks about
/// it: the same creature permissions `strike_active_target` asks, where
/// it stands now and its effect expression view (`world::view_of`).
///
/// Activation formulas read the actual selection. Remote player aliases
/// resolve to the seated character's canonical effect actor, as unit casts
/// do; the alias itself is not an effect-world actor. Shadowstep's
/// CharacterType requirement must therefore see the selected player too.
std::optional<aoc::world::Selection> GameServer::selection_of(const ClientState& cs) {
    const auto& target = cs.harm_target();
    if (!target.is_valid()) return std::nullopt;
    if (const auto* aimed = npc_combat().find(target.ObjectId)) {
        // A wagon is what this player's pair with it makes it (`player_may_harm`); not seated is no permission, never the "undefined" a creature with no class gets (selected_creature(nullopt) is an enemy).
        const std::optional<uint8_t> permissions = caravans_.is_wagon(aimed->actor_guid) || is_ship_hull(aimed->actor_guid)
            ? std::optional<uint8_t>(pair_permissions(cs.char_id, aimed->actor_guid, false, {}, true).value_or(0))
            : player_permissions_toward(*aimed);
        return aoc::world::Selection{aoc::world::selected_creature(permissions),
                                 {aimed->x, aimed->y, aimed->z}, aoc::world::view_of(*aimed)};
    }
    const auto character = remote_players_.character_at(target.ObjectId);
    if (!character) {
        // A pet or a mount, the selecting player's own or another's, as this connection was shown it
        // (`combat_actor_reference`): what a hit on it would be asked about (`hit_recipient_of`). A mount's
        // CharacterType is 1.1 (`mount_stats`, retail's summon open), under Shadowstep's 1.5, which retail let step
        // to one; without this its requirement could not be evaluated and the press was refused (#1623).
        if (!pet_owner_of(target.ObjectId) && !mount_owner_of(target.ObjectId)) return std::nullopt;
        const auto source = caster_of(cs.char_id);
        if (!source || !combat_actor_reference(*source, target.ObjectId)) return std::nullopt;
        const auto companion = hit_recipient_of(cs, *source, target.ObjectId);
        if (!companion) return std::nullopt;
        return aoc::world::Selection{companion->candidate, companion->at, companion->view};
    }
    const auto owner = caster_of(*character);
    const auto* client = owner ? clients_.find(*owner) : nullptr;
    const auto shown = cs.remote_player_views.find(target.ObjectId);
    if (!client || client->phase < ClientState::CONNECTED || client->char_id != *character
        || !client->position_current || shown == cs.remote_player_views.end() || !shown->second.opened)
        return std::nullopt;
    const auto source = caster_of(cs.char_id);
    if (!source) return std::nullopt;
    const auto recipient = hit_recipient_of(cs, *source, character_actor(*owner));
    if (!recipient) return std::nullopt;
    return aoc::world::Selection{recipient->candidate, recipient->at, recipient->view};
}


/// `cs`, where the caller has the connection, tells the price the
/// caster's history and whether it is moving (`fill_history`,
/// `IsMoving`), as the activation requirement is told them in `may_use`.
/// Whether it is in a fight is the character's own and is always told:
/// Sprint's cost is 1.25, and 2.5 when `IsInCombat(GetSource())`.
bool GameServer::pay_for_use(const std::string& client_key, const aoc::world::CharacterSnapshot& state,
                 const aoc::abilities::AbilityDefinition& definition,
                 const ClientState* cs, bool commit) {
    if (auto* paying = clients_.find(client_key)) paying->use_cost.reset();
    const auto actor = character_actor(client_key);
    const auto now = std::chrono::steady_clock::now();
    auto use = effects().use_of(state, 1.0f, true);
    use.caster_in_combat = player_in_combat(client_key);
    if (cs) {
        fill_history(use, *cs, client_key);
        use.caster_moving = aoc::abilities::moving(cs->last_moved_at, now);
    }
    const auto evaluate = [&](const std::string& expression, const std::string& what) {
        return effects().number_of(expression, actor, now, what, &use);
    };
    const auto current = [&](aoc::world::Vital vital) {
        switch (vital) {
            case aoc::world::Vital::Mana: return state.mana.current;
            case aoc::world::Vital::Health: return state.health.current;
            default: return state.stamina.current;
        }
    };
    // A class resource is a stat the engine keeps rather than a pool:
    // `Cleric_Mend` charges 10 Divine Power and `Tank_Grit` 40 Courage,
    // and both are running values on the character that a passive's
    // reactions generate (docs/abilities.md, "Reactions"). They are
    // spent the same way they are generated, by moving the stat.
    //
    // Asked of the stat itself rather than of a list of resources. The
    // first reading of this asked whether the stat decays, and
    // `Tank_Courage` does not -- its rate is the literal "0" -- so Grit
    // was free of its 40 Courage while the client deducted them and
    // then reported the use failed. Whether a stat decays and whether
    // an ability may be paid out of it are two questions.
    ensure_stat_design();
    const auto payable = [&](uint64_t stat) -> const aoc::stats::StatDefinition* {
        if (!stat_design_ || !has_stat(state, stat)) return nullptr;
        const auto* definition = stat_design_->definition(stat);
        return definition && definition->type == "float" ? definition : nullptr;
    };
    aoc::abilities::CostAvailability available;
    available.stat = [&](const aoc::abilities::Price& price) -> std::optional<double> {
        if (const auto pool = aoc::world::pool_of(price.stat_id)) return current(*pool);
        const auto* resource = payable(price.stat_id);
        return resource ? std::optional<double>(resource_value(state, resource->name)) : std::nullopt;
    };
    available.effect = [&](uint64_t record) -> std::optional<int> {
        int stacks = 0;
        if (const auto view = effect_world_.view(actor))
            for (const auto& effect : view->effects)
                if (effect.record == record
                    && (!effect.expires.time_since_epoch().count() || effect.expires > now))
                    stacks += std::max(1, effect.stacks);
        return stacks;
    };
    if (cs && !definition.cooldown.empty()) {
        const auto maximum = definition.cooldown_charges.empty() ? 1.0f
            : character_states_.evaluate_expression(state.identity.id, definition.cooldown_charges,
                                                    "charges of " + definition.name);
        const auto ceiling = std::max(1, static_cast<int32_t>(std::lround(maximum)));
        // A sharer of a running tag reads that entry's charges, whatever its
        // own record would size a pool at (`cooldown_key`).
        const auto holder = cooldown_key(*cs, definition.id);
        const auto owed = cs->cooldowns.find(holder);
        available.charges = owed == cs->cooldowns.end()
                || (holder == definition.id && owed->second.maximum != ceiling)
            ? ceiling : owed->second.remaining;
        // IsAbilityOnCooldown reads FCooldownInst.bCooldownTriggered, not
        // its charge count (native protocol-ref). window_start is this
        // ledger's corresponding flag, even while some charges remain.
        available.cooldown_active = owed != cs->cooldowns.end() && owed->second.window_start != 0.0;
    }
    // Select once before payment can change an entry's Enabled or affordability.
    // Native GetAffordableCostIndex chooses this same entry for every price.
    const auto selected = aoc::abilities::select_cost(definition, evaluate, available);
    if (!selected.quote) {
        const auto reason = selected.failure == aoc::abilities::CostFailure::Unpriced
            ? aoc::abilities::Refusal::Unpriced
            : selected.failure == aoc::abilities::CostFailure::Charges
                || selected.failure == aoc::abilities::CostFailure::Cooldown
                ? aoc::abilities::Refusal::Cooldown : aoc::abilities::Refusal::Cost;
        const std::string detail = selected.failure == aoc::abilities::CostFailure::Stat
            ? aoc::abilities::cost_short_text(selected.short_stat.amount, selected.short_stat.stat_name,
                                              static_cast<float>(selected.available))
            : selected.failure == aoc::abilities::CostFailure::Effect ? "not enough effect stacks" : "";
        spdlog::info("[Combat] {} cannot afford {}: {}", state.identity.name, definition.name,
                     detail.empty() ? "no affordable cost entry" : detail);
        note_refusal(client_key, state.identity.name, definition.name, reason, detail);
        return false;
    }
    const auto& quote = *selected.quote;
    if (auto* paying = clients_.find(client_key)) paying->use_cost = quote;
    if (!commit) return true;
    for (const auto& price : quote.stats) {
        if (const auto pool = aoc::world::pool_of(price.stat_id)) {
            // A Health price (`Cleric_Barrier`'s quarter of MaxHealth) is
            // held at one point by an unkillable effect, as a blow is
            // (`health_floor`, bug #15).
            const float floor = *pool == aoc::world::Vital::Health ? health_floor(client_key) : 0.0f;
            if (character_states_.spend(state.identity.id, *pool, price.amount, floor)) {
                spdlog::info("[Combat] {} pays {:.0f} {} for {} ({:.0f} left)", state.identity.name,
                             price.amount, price.stat_name, definition.name, current(*pool) - price.amount);
                if (auto* paying = clients_.find(client_key)) {
                    paying->current_use.paid(price.amount, price.stat_name);
                    // Kept for the use's receipt: a cancel before the use is
                    // consumed gives it back (`cancel_running_uses`).
                    paying->use_paid.push_back({price.stat_id, price.stat_name, price.amount, true});
                }
            }
            continue;
        }
        const auto* resource = payable(price.stat_id);
        if (!resource) {
            spdlog::debug("[Combat] {} would also cost {:.0f} {}, which is not a pool this server keeps",
                          definition.name, price.amount, price.stat_name);
            continue;
        }
        const auto actor = character_actor(client_key);
        const auto [low, high] = effects().stat_bounds(resource->name, actor,
                                                       std::chrono::steady_clock::now(), &use);
        const auto had = resource_value(state, resource->name);
        const auto left = character_states_.move_effect_stat(state.identity.id, resource->name,
                                                             -price.amount, low, high);
        spdlog::info("[Combat] {} pays {:.0f} {} for {} ({:.0f} left)", state.identity.name,
                     price.amount, price.stat_name, definition.name, left);
        // What actually moved, which a bound can make less than the price.
        if (auto* paying = clients_.find(client_key); paying && had > left)
            paying->use_paid.push_back({price.stat_id, resource->name, had - left, false});
    }
    // The effect costs: what stands is taken, as `Consumed`, so the
    // effect's own `consume` list fires (`Rogue_Advantage` ->
    // `Rogue_Trounce_Add`). Availability was checked with the stat prices.
    // Not on the use's receipt: a cancel gives back pools, not stacks.
    for (const auto& price : quote.effects) {
        const auto* record = effect_records().find_by_id(price.effect_id);
        const std::string label = record ? record->name : std::to_string(price.effect_id);
        const int taken = effects().consume(actor, price.effect_id, price.stacks, now);
        if (taken > 0)
            spdlog::info("[Combat] {} pays {} {} for {} (effect cost of {})", state.identity.name, taken, label,
                         definition.name, price.stacks);
        else
            spdlog::info("[Combat] {} has no {} to pay for {}: nothing taken (effect cost of {})",
                         state.identity.name, label, definition.name, price.stacks);
    }
    return true;
}


// ---- A held ability's cost, charged while it is held -----------------
//
// Sprint costs nothing at the press and 1.25 Stamina every 0.25 s while
// it is held and the character moves -- 2.5 in a fight -- which is what
// its record says and what retail's captures show step for step
// (abilities/ability_cost.h, `drains`; abilities/held_drain.h). Before
// this, `price_of` let every held ability through free and nothing ever
// charged it afterwards: the log read "is holding General_Sprint", then
// the use confirmed, then a 0 s cooldown, and the Stamina bar never
// moved, because nothing ran while the key was down.
//
// The drain starts with the confirmed use (`handle_ability_trigger`),
// ticks from the combat loop, and ends on what ends it:
//
//   * the release, `ServerNotifyHeldAbilityCancelled`, naming the use by
//     its instance (`report_hold_release`), which lets the use's hold go
//     with it (`abilities::release_held`) so that a press straight after
//     is a press and not a repeat;
//   * a fresh press of the same ability, which starts a new drain;
//   * the character going away (a relog clears the connection's drains
//     in `init_sequences`) or dying.
//
// Not the hold lapsing. The lapse is noticed only at the next trigger,
// and whether this client repeats Sprint's trigger at all is not known;
// retail sends one per hold.
//
// Standing still does not end it either. It skips the charge -- Sprint's
// `Enabled` is `IsMoving(GetOwner())` -- and the clock runs on, which is
// what retail did: flat Stamina with the key down and the character
// still, then the drain again as it moved off (pkt#258 to #333,
// `blink_instant_cast_lightningstrike.pcap`).

/// The drain of a held ability that was just confirmed. A drain of the
/// same ability already running is over: this is a new press.
void GameServer::start_drain(ClientState& cs, const std::string& client_key, const aoc::world::CharacterSnapshot& state,
                 const aoc::abilities::AbilityDefinition& definition, int32_t instance) {
    const auto now = std::chrono::steady_clock::now();
    if (const auto replaced = cs.drains.start(definition.id, instance, now))
        end_drain(cs, client_key, *replaced, "was pressed again");
    spdlog::info("[Combat] {} holds {} (instance {}): its cost is charged every {} ms while it is held",
                 state.identity.name, definition.name, instance,
                 std::chrono::duration_cast<std::chrono::milliseconds>(aoc::abilities::kDrainTick).count());
}


/// A drain that has been taken out of the connection's list, said and
/// finished: Stamina waits the second `General_Stamina_Sprint_EndHit`
/// and `General_Stamina_Guard_EndHit` put on before it regenerates
/// (design/effect-records.json:53844, :53853), and what the use put on
/// its holder comes off (`take_off_held_effects`).
///
/// Both drains' effects are infinite (`General_Guard` and
/// `General_Sprint`, design/effect-records.json), so the end of the
/// drain is the only end they have: without it, after one Guard its
/// x0.95 on `BlockMitigation` stood for good, and after one Sprint its
/// speed. Retail's end with the hold: in "aoc character active BLOCK
/// action mode damage taken" Guard's item arrives at frame 446 with
/// PhysicalBlockMitigation 0.672487 and DisableReduction 0.3, and at
/// frame 1022, the update after the release, the three block
/// mitigations are back at 0.75 / 0.707881 / 0.75.
///
/// Taken off through the one path every end of a hold uses
/// (`take_off_held_effects`, from fix/deploy-effects-and-alignments),
/// and not a second one: feat/guard-block had its own, by the use's
/// recorded effects, and the two together would have taken the same
/// effects off twice; it is gone. A drain is also what keeps its hold's
/// effects on while the key is down -- a confirmed Sprint or Guard sends
/// one trigger, not a stream, so its `holding` lapses long before the
/// release (`lapse_held_effects` asks the drains first).
void GameServer::end_drain(ClientState& cs, const std::string& client_key, const aoc::abilities::HeldDrain& drain,
               const char* why) {
    const auto now = std::chrono::steady_clock::now();
    cs.stamina_regen.ended(now);
    const auto* definition = ability_catalog().find(drain.ability_id);
    const auto state = character_states_.snapshot(client_key);
    spdlog::info("[Combat] {}'s {} {} after {:.2f}s: {:.2f} taken in {} tick(s)",
                 state ? state->identity.name : client_key,
                 definition ? definition->name : fmt::format("{:#x}", drain.ability_id), why,
                 std::chrono::duration<double>(now - drain.started).count(), drain.spent, drain.charged);
    take_off_held_effects(cs, cs.addr, client_key, drain.ability_id, why);
}


/// The player's own newest move lets go (`MoveStream::wants_move`: the client
/// sends Acceleration and input as zero in the very move where the player
/// lets go), and it is where the character stands. The second half keeps a
/// ride out of it: a mount's, a boat's or a wagon's moves put the character
/// where the vehicle goes and never reach `cs.moves`, so there the newest own
/// move is an old one somewhere else and says nothing about now.
bool aoc::net::player_moving(const ClientState& cs, std::chrono::steady_clock::time_point now) {
    const bool let_go = cs.moves.seq != 0 && !cs.moves.wants_move() && cs.position_current
        && *cs.position_current == cs.moves.location;
    return aoc::abilities::moving(cs.last_moved_at, now) && !let_go;
}


/// Every held ability's cost whose tick has come round, charged.
///
/// Each due tick prices the cost again for the character as it stands,
/// with `IsMoving` and `IsInCombat` answered for the caster
/// (`world::EffectUse`), and spends it through the same door every other
/// cost uses (`WorldState::spend`). What it spends is replicated at
/// once, so the client gets one Stamina delta per tick -- stat item 8,
/// record 0x5429e4778c77030c -- as retail sends one, rather than four
/// folded into the next heartbeat.
///
/// A tick the pool cannot pay is not taken in part and not taken below
/// zero: it ends the hold, on the client as well (`end_ability`), and
/// the drain with it (`end_drain`). That is playtest's rule (9d8b426b,
/// "an empty pool -- which ends it on the client", as retail does at
/// empty), verified in game; develop skipped the tick and let the sprint
/// go on free, saying no capture reaches zero. Kept playtest's at the
/// merge of develop, 2026-09-27: a sprint that goes on at no cost is the
/// one outcome that is certainly wrong.
void GameServer::drain_held_costs(ClientState& cs, const sockaddr_in& addr, const std::string& client_key) {
    const auto now = std::chrono::steady_clock::now();
    const auto due = cs.drains.due(now);
    if (due.empty()) return;
    const auto state = character_states_.snapshot(client_key);
    // Nobody left to charge: the character has logged out under this
    // connection, or is lying dead. A corpse holds nothing.
    if (!state || state->dead) {
        for (const auto ability_id : due)
            if (const auto ended = cs.drains.stop(ability_id))
                end_drain(cs, client_key, *ended, state ? "ends with its holder dead" : "ends with its holder gone");
        return;
    }
    // Moving as the effect world answers `IsMoving` for a player, which is
    // what the cost's own `IsMoving(GetOwner())` reads: a sprint that stops
    // is not charged from the move where the player lets go, rather than
    // for the rest of the moving window -- up to four ticks, 10 Stamina in
    // a fight (#1620).
    const bool moving = aoc::net::player_moving(cs, now);
    const bool in_combat = player_in_combat(client_key);
    auto use = effects().use_of(*state, 1.0f, true);
    use.caster_moving = moving;
    use.caster_in_combat = in_combat;
    const auto actor = character_actor(client_key);
    // What each pool holds as this pass spends it, for the log.
    float left[3] = {state->health.current, state->mana.current, state->stamina.current};
    bool spent = false;
    for (const auto ability_id : due) {
        auto* drain = cs.drains.find(ability_id);
        if (!drain) continue;
        const auto* definition = ability_catalog().find(ability_id);
        if (!definition) {
            if (const auto ended = cs.drains.stop(ability_id))
                end_drain(cs, client_key, *ended, "ends: it is not a record this server knows");
            continue;
        }
        const auto tick = aoc::abilities::drain_tick_of(*definition, [&](const std::string& expression,
                                                                        const std::string& what) {
            return effects().number_of(expression, actor, now, what, &use);
        });
        if (!tick) {
            // Not charged, and not free either: said once, and the
            // clock runs on in case the next tick can be priced.
            if (!drain->unpriced_said)
                spdlog::warn("[Combat] {}'s {} could not be priced this tick; it is not charged",
                             state->identity.name, definition->name);
            drain->unpriced_said = true;
            continue;
        }
        // Guard's entry always applies, Sprint's only while moving; the
        // design stops Stamina regenerating on exactly those
        // (`abilities::DrainTick`). A second from every tick that
        // engages also covers the second after the last one
        // (`abilities::StaminaRegenBlock`).
        cs.stamina_regen.tick(tick->engaged, now);
        bool paid = false, ran_out = false;
        for (const auto& price : tick->prices) {
            const auto pool = aoc::world::pool_of(price.stat_id);
            if (!pool) {
                spdlog::debug("[Combat] {} would also drain {:.2f} {}, which is not a pool this server keeps",
                              definition->name, price.amount, price.stat_name);
                continue;
            }
            auto& remaining = left[static_cast<int>(*pool)];
            if (!character_states_.spend(state->identity.id, *pool, price.amount,
                                         *pool == aoc::world::Vital::Health ? health_floor(client_key) : 0.0f)) {
                spdlog::info("[Combat] {} cannot pay {:.2f} {} for holding {} ({:.2f} left); "
                             "{} cannot keep it up",
                             state->identity.name, price.amount, price.stat_name, definition->name,
                             remaining, state->identity.name);
                drain->short_said = true;
                ran_out = true;
                break;
            }
            remaining -= price.amount;
            drain->spent += price.amount;
            paid = true;
            spdlog::debug("[Combat] {} pays {:.2f} {} for holding {} ({:.2f} left; {}moving, {}in combat)",
                          state->identity.name, price.amount, price.stat_name, definition->name,
                          remaining, moving ? "" : "not ", in_combat ? "" : "not ");
        }
        if (paid) ++drain->charged;
        spent |= paid;
        if (ability_id == aoc::abilities::kGeneralGuard &&
            left[static_cast<int>(aoc::world::Vital::Stamina)] < 1.0f) {
            ran_out = true;
        }
        if (ran_out) {
            // Ended on the client first, while the drain still stands,
            // so `end_ability` leaves the hold's effects to the drain's
            // own end, which takes them off (`end_drain`).
            end_ability(cs, addr, client_key, ability_id);
            if (const auto ended = cs.drains.stop(ability_id)) {
                end_drain(cs, client_key, *ended, "ran out");
                send_client_end_ability(cs, addr, client_key, ended->instance);
            }
            cs.holding = aoc::abilities::let_go(cs.holding, ability_id, now);
        }
    }
    if (spent) replicate_character_state(cs, addr, client_key);
}


/// Every drain the character is running, ended on the server and on the
/// client the way a drain that ran out is ended (`drain_held_costs`):
/// the use first, while the drain still stands, so the drain's own end
/// takes its effects off; then the drain, its ClientEndAbility and the
/// hold.
///
/// For a player who gets on a mount (`ride_mount`, issue #163). From the
/// ClientRestart on the controller drives the mount, and the rider's own
/// pawn sends neither a Sprint nor its release: Hofi's log of 2026-10-21
/// has no General_Sprint trigger and no release between any "gets on"
/// and the Dismount after it, and a Sprint held while summoning
/// (19:40:31.203, mounted 19:40:32.873) ran on through the whole ride and
/// past the Dismount (19:40:48.870) until it ran out at 19:40:53.462,
/// "100.00 taken in 80 tick(s)". It was charged because the mount's moves
/// are the rider's (`abilities::follow_move`), so `IsMoving` held. Riding
/// fast is the mount's own Dash, `MountAbility_Sprint`: one charge, a 30 s
/// cooldown and no stat cost at all (design/ability-definitions.json:22488,
/// docs/mounts.md "The Dash"); and retail's mount open replicates no
/// Stamina row (docs/mounts.md:1727). No capture shows a retail rider
/// getting on with Sprint held, so ending it here is inferred from that,
/// not seen.
void GameServer::end_drains(ClientState& cs, const std::string& client_key, const char* why) {
    const auto now = std::chrono::steady_clock::now();
    for (const auto ability_id : cs.drains.running()) {
        end_ability(cs, cs.addr, client_key, ability_id);
        if (const auto ended = cs.drains.stop(ability_id)) {
            end_drain(cs, client_key, *ended, why);
            send_client_end_ability(cs, cs.addr, client_key, ended->instance);
        }
        cs.holding = aoc::abilities::let_go(cs.holding, ability_id, now);
    }
}


// ---- Rest: sitting until the character does something else ---------

/// Sitting, as the record describes it: held, free, and allowed only out
/// of combat -- General_Rest is the one player ability that is all three.
/// Its effect names no duration, like Sprint's, but nothing ever lets it
/// go: the client stands the character up by itself when it moves or
/// does anything else, and the buff stayed on the bar for good.
///
/// Not a drain -- it costs nothing, so nothing ticks -- and not an
/// ordinary hold either: the client sends one trigger for it, so its
/// hold lapses and its use's entry expires long before the character
/// stands up. What it put on is still recorded as a hold's
/// (`cs.held_effects`) and comes off through the one path every hold's
/// end takes (`take_off_held_effects`), but only from here: the use
/// ending leaves it alone (`end_ability`).
bool GameServer::is_rest(const aoc::abilities::AbilityDefinition& definition) {
    return definition.held && definition.costs.empty() &&
           definition.activation_requirement.find("!IsInCombat") != std::string::npos;
}

void GameServer::end_rest(ClientState& cs, const sockaddr_in& addr, const std::string& client_key, const char* why) {
    if (!cs.resting_ability) return;
    const auto ability = cs.resting_ability;
    cs.resting_ability = 0;
    spdlog::info("[Combat] {} stands up: {}", client_key, why);
    take_off_held_effects(cs, addr, client_key, ability, why);
    // Also clear any standing EffectEngine copies of the rest ability's effects
    // (e.g. a stale General_Rest in Character::status_.effects) so standing up
    // never leaves an orphaned infinite rest buff behind.
    if (const auto actor = character_actor(client_key)) {
        if (const auto* listed = ability_effect_catalog().find(ability)) {
            const auto now = aoc::world::EffectClock::now();
            for (const auto& entry : listed->effects) {
                if (!entry.id) continue;
                while (const auto standing = effects().standing_effect(actor, entry.id, now))
                    if (!effects().take_off(actor, *standing, now)) break;
            }
        }
    }
    // Tear down its hold and ReplicatedActiveAbilities item on every stand-up path (#402: hold-release,
    // /stand, /sit toggle, combat, movement, caravan): leaving cs.holding or the active item standing
    // refused subsequent item/salve presses as CastInProgress (EAbilityFailureType 19).
    if (cs.holding.ability_id == ability)
        end_lapsed_hold(cs, addr, client_key);
    else if (cs.active_ability_items.count(ability))
        end_ability(cs, addr, client_key, ability);
}

void GameServer::end_rest_if_broken(ClientState& cs, const sockaddr_in& addr, const std::string& client_key) {
    if (!cs.resting_ability) return;
    // Combat stands the character up: the record allows the sit only out of combat (`!IsInCombat`), and the client
    // stops showing a sit it can no longer start. Checked before the move, so a character who stays on the spot
    // while it is hit gets up too (#874).
    const bool fighting = player_in_combat(client_key);
    bool walked = false;
    if (cs.position_current) {
        const auto& at = *cs.position_current;
        walked = std::hypot(at[0] - cs.resting_at[0], at[1] - cs.resting_at[1]) >= kRestBreakCm;
    }
    if (fighting || walked) {
        end_rest(cs, addr, client_key, fighting ? "entered combat" : "moved");
    }
}


/// The key of the entry in `cs.cooldowns` that `ability_id`'s use counts
/// against: its own, or the running entry of a record with the same
/// `shared_cooldown_tag` (abilities/shared_cooldown.h; retail's cooldown
/// lookup protocol-ref by `SharesCooldown`). Hunt of the Bear pressed while
/// Hunt of the Tiger's entry runs spends from Tiger's entry.
uint64_t GameServer::cooldown_key(const ClientState& cs, uint64_t ability_id) {
    return aoc::abilities::cooldown_holder(cs.cooldowns, ability_catalog(), ability_id);
}


/// The name a cooldown entry is logged under: its own record's (the opener
/// `replicate_cooldown` sent it for), not a sharer's that resolved to it.
std::string GameServer::cooldown_entry_name(uint64_t key, const std::string& asked) {
    const auto* holder = ability_catalog().find(key);
    return holder ? holder->name : asked;
}


/// Whether this character has a charge to spend. An ability with no
/// cooldown at all is never refused. A sharer of a cooling tag counts
/// against that tag's entry (`cooldown_key`).
bool GameServer::cooldown_ready(ClientState& cs, uint64_t ability_id) {
    const auto* definition = ability_catalog().find(ability_id);
    const auto owed = cs.cooldowns.find(cooldown_key(cs, ability_id));
    if (definition && definition->disable_during_cooldown && owed != cs.cooldowns.end()
        && owed->second.window_start != 0.0) return false;
    return owed == cs.cooldowns.end() || owed->second.remaining > 0;
}


/// The window opens: the anchor is set once and never moved, and `ends`
/// is the next charge rather than the full pool.
void GameServer::start_cooldown(ClientState& cs, const sockaddr_in& addr, const std::string& client_key,
                    uint64_t ability_id, const std::string& name) {
    auto& owed = cs.cooldowns[ability_id];
    owed.due_at = 0.0;
    const auto now = synchronized_seconds();
    const bool opens = owed.window_start == 0.0;
    if (opens) {
        owed.window_start = now;
        owed.refill_at = now + owed.seconds;
    }
    send_cooldown(cs, addr, client_key, ability_id, name);
    // Once per window: a use inside a window already running, and every
    // refill, sends a delta too, but the window started only here.
    if (opens)
        spdlog::info("[Timing] {} cooldown starts: {:.1f}s, ready at {:.3f}", name,
                     owed.refill_at - owed.window_start, owed.refill_at);
    if (const auto cut = cs.due_cooldown_cuts.find(ability_id); cut != cs.due_cooldown_cuts.end()) {
        auto cuts = std::move(cut->second);
        cs.due_cooldown_cuts.erase(cut);
        const auto actor = character_actor(client_key);
        for (const auto& [record, delta] : cuts)
            modify_cooldown(actor, ability_id, delta, record);
    }
}


/// One charge back, the window advanced by one cooldown, and the entry
/// removed once the pool is full.
void GameServer::refill_cooldown(ClientState& cs, const sockaddr_in& addr, const std::string& client_key,
                     uint64_t ability_id, const std::string& name) {
    auto& owed = cs.cooldowns[ability_id];
    owed.remaining = std::min(owed.maximum, owed.remaining + 1);
    if (owed.remaining >= owed.maximum) {
        end_cooldown(cs, addr, client_key, ability_id, name);
        cs.cooldowns.erase(ability_id);
        return;
    }
    owed.refill_at += owed.seconds;
    send_cooldown(cs, addr, client_key, ability_id, name);
}


/// Every charge back at once, each told to the client as a refill is:
/// what `!cast --prep=reset` and `!reset` ask. For a sharer, the tag's
/// entry (`cooldown_key`).
void GameServer::reset_cooldown(ClientState& cs, const std::string& client_key, uint64_t ability_id,
                    const std::string& asked) {
    ability_id = cooldown_key(cs, ability_id);
    const auto name = cooldown_entry_name(ability_id, asked);
    while (cs.cooldowns.count(ability_id)) refill_cooldown(cs, cs.addr, client_key, ability_id, name);
}


/// The client whose character the effect engine knows as `actor`
/// (`character_actor`, bound in `character_effects_`); nothing for a
/// creature or anyone no longer here.
std::optional<std::string> GameServer::client_of_actor(uint64_t actor) {
    const auto character = character_effects_.character_of(actor);
    return character ? caster_of(*character) : std::nullopt;
}


/// `GetInitialAbilityCooldown(ability)` of the character behind `actor`
/// (`IEffectSink::initial_cooldown`): the running entry's own
/// `InitialCooldown` -- `seconds`, sent as the item's `secs` -- when the
/// ability is on cooldown, since that is the window a reset takes back
/// (Hex Accelerated bought mid-cooldown leaves the 25 s window 25 s, not
/// 20); otherwise the ability's cooldown expression evaluated for them, the
/// same number `replicate_cooldown` opens a use's window with -- Hex's
/// 25 - 5 x Accelerated. Nothing for an ability with no cooldown, or an
/// actor that is no character here.
std::optional<double> GameServer::initial_cooldown_of(uint64_t actor, uint64_t ability_id) {
    const auto key = client_of_actor(actor);
    if (!key) return std::nullopt;
    if (const auto* client = clients_.find(*key)) {
        const auto owed = client->cooldowns.find(cooldown_key(*client, ability_id));
        if (owed != client->cooldowns.end()) return static_cast<double>(owed->second.seconds);
    }
    const auto* definition = ability_catalog().find(ability_id);
    if (!definition || definition->cooldown.empty()) return std::nullopt;
    const auto state = character_states_.snapshot(*key);
    if (!state) return std::nullopt;
    return character_states_.evaluate_expression(state->identity.id, definition->cooldown,
                                                 "cooldown of " + definition->name);
}


/// `GetRemainingAbilityCharges(ability)` of the character behind `actor`
/// (`IEffectSink::remaining_charges`): what the pool's entry has left to
/// spend, or the pool's whole size while it has none or was sized for a
/// different ceiling -- the same reading `cooldown_ready` makes. Nothing for
/// an ability with no cooldown, or an actor that is no character here.
std::optional<int32_t> GameServer::remaining_charges_of(uint64_t actor, uint64_t ability_id) {
    const auto key = client_of_actor(actor);
    const auto* client = key ? clients_.find(*key) : nullptr;
    const auto* definition = ability_catalog().find(ability_id);
    if (!client || !definition || definition->cooldown.empty()) return std::nullopt;
    const auto state = character_states_.snapshot(*key);
    if (!state) return std::nullopt;
    const auto maximum = definition->cooldown_charges.empty() ? 1.0f
        : character_states_.evaluate_expression(state->identity.id, definition->cooldown_charges,
                                                "charges of " + definition->name);
    const auto ceiling = std::max(1, static_cast<int32_t>(std::lround(maximum)));
    const auto holder = cooldown_key(*client, ability_id);
    const auto owed = client->cooldowns.find(holder);
    if (owed == client->cooldowns.end() || (holder == ability_id && owed->second.maximum != ceiling))
        return ceiling;
    return owed->second.remaining;
}


/// A landed hit's `DeltaCharges` (`IEffectSink::charges_modified`): `delta`
/// charges back to `ability_id` of the character behind `actor`, added to the
/// pool with the recharge clock left alone; the client is told, and the
/// entry goes once the pool is full. A pool with no entry is full already.
void GameServer::modify_charges(uint64_t actor, uint64_t ability_id, int32_t delta, const std::string& record) {
    const auto key = client_of_actor(actor);
    auto* client = key ? clients_.find(*key) : nullptr;
    if (!client || delta == 0) return;
    auto& cs = *client;
    ability_id = cooldown_key(cs, ability_id);
    const auto* definition = ability_catalog().find(ability_id);
    const auto name = definition ? definition->name : std::to_string(ability_id);
    if (delta < 0) {
        const int32_t spend = -delta;
        const float max_charges = definition && !definition->cooldown_charges.empty()
            ? character_states_.evaluate_expression(cs.char_id, definition->cooldown_charges, "charges of " + name)
            : 1.0f;
        const int32_t ceiling = std::max<int32_t>(1, static_cast<int32_t>(std::lround(max_charges)));
        const float seconds = definition && !definition->cooldown.empty()
            ? character_states_.evaluate_expression(cs.char_id, definition->cooldown, "cooldown of " + name)
            : 0.0f;
        if (!(seconds > 0.0f) && !cs.cooldowns.count(ability_id)) return;
        auto& owed = cs.cooldowns[ability_id];
        if (owed.maximum <= 0) {
            owed.maximum = ceiling;
            owed.remaining = ceiling;
            owed.seconds = seconds;
        }
        owed.remaining = std::max<int32_t>(0, owed.remaining - spend);
        if (owed.window_start == 0.0) {
            const auto now = synchronized_seconds();
            owed.window_start = now;
            owed.refill_at = now + owed.seconds;
            owed.due_at = 0.0;
        }
        spdlog::info("[Combat] {} removes {} charge(s) from {} ({} of {} left)", record, spend, name,
                     owed.remaining, owed.maximum);
        send_cooldown(cs, cs.addr, *key, ability_id, name);
        return;
    }
    if (!cs.cooldowns.count(ability_id)) {
        spdlog::debug("[Combat] {} gives {} {} charge(s): its pool is full", record, name, delta);
        return;
    }
    spdlog::info("[Combat] {} gives {} {} charge(s)", record, name, delta);
    // An extra charge: the recharge clock (window_start, refill_at) stays, so the
    // natural refill still lands on time -- unlike `refill_cooldown`, which
    // completes the running recharge and moves refill_at by one cooldown.
    auto& owed = cs.cooldowns[ability_id];
    owed.remaining = std::min(owed.maximum, owed.remaining + delta);
    if (owed.remaining >= owed.maximum) {
        end_cooldown(cs, cs.addr, *key, ability_id, name);
        cs.cooldowns.erase(ability_id);
        return;
    }
    send_cooldown(cs, cs.addr, *key, ability_id, name);
}


/// A landed hit's `ModifyCooldownsIds` (`IEffectSink::cooldown_modified`):
/// `delta` seconds -- negative, sooner -- on the running cooldown of
/// `ability_id` of the character behind `actor`. The window's clock moves
/// and its anchor stays (`ChargedCooldown::shift`); every charge that is
/// back by now on the moved clock is refilled as any refill is
/// (`refill_cooldown`), which takes the entry out once the pool is full --
/// retail removed Hex's `FCooldownInst` item in the packet of each
/// `Summoner_Hex_Detonate` (aoc_summoner_ability_rotation_20260218_140035.pcap,
/// 33.462, 58.901, 76.500, 94.558 s). A window that moved and still runs is
/// sent again with its new end. Nothing running, nothing moves (R3-5) --
/// said at debug only: the Summoner's, Fighter's and Ranger's finisher
/// passives name a cooldown on every finisher, and it is seldom running.
void GameServer::modify_cooldown(uint64_t actor, uint64_t ability_id, double delta, const std::string& record) {
    const auto key = client_of_actor(actor);
    auto* client = key ? clients_.find(*key) : nullptr;
    if (!client) return;
    auto& cs = *client;
    // A cut for the very ability this press is consuming, asked before its
    // cooldown starts (`ability_consumed` runs ahead of `replicate_cooldown`):
    // held, and applied the moment it starts (`apply_held_cooldown_cuts`).
    // Perfect Timing's -5 s on `GetConsumedAbility()` (#126). Asked of the
    // ability itself, before a sharer's key stands in: its use has not
    // counted against its tag's entry yet, running or not.
    if (delta < 0 && ability_id == cs.consuming_ability) {
        const auto own = cs.cooldowns.find(ability_id);
        if (own == cs.cooldowns.end() || !own->second.running()) {
            cs.held_cooldown_cuts.emplace_back(record, delta);
            const auto* consumed = ability_catalog().find(ability_id);
            spdlog::info("[Combat] {} takes {:.1f}s off {} once its cooldown starts", record, -delta,
                         consumed ? consumed->name : std::to_string(ability_id));
            return;
        }
    }
    // Positive cooldown additions fired during a toggle-off consumption (e.g., Ranger_Camouflage
    // recast -> Ranger_Camouflage_End -> Ranger_Camouflage_CooldownTrigger +60s) also run ahead
    // of replicate_cooldown; hold them so replicate_cooldown's 1s window does not overwrite them.
    if (delta > 0 && ability_id == cs.consuming_ability) {
        const auto own = cs.cooldowns.find(ability_id);
        if (own == cs.cooldowns.end() || !own->second.running()) {
            cs.held_cooldown_cuts.emplace_back(record, delta);
            const auto* consumed = ability_catalog().find(ability_id);
            spdlog::info("[Combat] {} adds {:.1f}s to {} once its cooldown starts", record, delta,
                         consumed ? consumed->name : std::to_string(ability_id));
            return;
        }
    }
    // A sharer's modify moves its tag's running entry (`cooldown_key`).
    ability_id = cooldown_key(cs, ability_id);
    const auto* definition = ability_catalog().find(ability_id);
    const auto name = definition ? definition->name : std::to_string(ability_id);
    const auto owed = cs.cooldowns.find(ability_id);
    if (owed == cs.cooldowns.end()) {
        if (delta > 0) {
            auto& fresh = cs.cooldowns[ability_id];
            fresh.maximum = 1;
            fresh.remaining = 0;
            fresh.seconds = static_cast<float>(delta);
            fresh.window_start = synchronized_seconds();
            fresh.refill_at = fresh.window_start + delta;
            fresh.due_at = 0.0;
            send_cooldown(cs, cs.addr, *key, ability_id, name);
            spdlog::info("[Combat] {} puts {:.1f}s cooldown on {}: ready at {:.3f}", record, delta, name, fresh.refill_at);
            return;
        }
        spdlog::debug("[Combat] {} takes {:.1f}s off {}: it is not on cooldown", record, -delta, name);
        return;
    }
    if (!owed->second.running()) {
        if (delta > 0) {
            owed->second.maximum = 1;
            owed->second.remaining = 0;
            owed->second.seconds = static_cast<float>(delta);
            owed->second.window_start = synchronized_seconds();
            owed->second.refill_at = owed->second.window_start + delta;
            owed->second.due_at = 0.0;
            send_cooldown(cs, cs.addr, *key, ability_id, name);
            spdlog::info("[Combat] {} puts {:.1f}s cooldown on {}: ready at {:.3f}", record, delta, name, owed->second.refill_at);
            return;
        }
        if (owed->second.due_at > 0.0) {
            cs.due_cooldown_cuts[ability_id].emplace_back(record, delta);
            spdlog::info("[Combat] {} takes {:.1f}s off {} once its cast finishes", record, -delta, name);
            return;
        }
        spdlog::debug("[Combat] {} takes {:.1f}s off {}: no window of it is running yet", record, -delta, name);
        return;
    }
    const auto now = synchronized_seconds();
    const auto was = owed->second.refill_at;
    const auto back = owed->second.shift(delta, now);
    if (delta > 0) {
        // Keep wire InitialCooldown aligned with an extended window (e.g. Ranger_Camouflage
        // recast shifting a 1 s window by +60 s, #1478) so the client bar matches refill_at.
        const auto span = static_cast<float>(owed->second.refill_at - owed->second.window_start);
        if (span > owed->second.seconds) owed->second.seconds = span;
        spdlog::info("[Combat] {} adds {:.1f}s to {}: next charge at {:.3f} (was {:.3f})", record,
                     delta, name, owed->second.refill_at, was);
        send_cooldown(cs, cs.addr, *key, ability_id, name);
        return;
    }
    spdlog::info("[Combat] {} takes {:.1f}s off {}: next charge at {:.3f} (was {:.3f}), {} back now", record,
                 -delta, name, owed->second.refill_at, was, back);
    if (back == 0) {
        send_cooldown(cs, cs.addr, *key, ability_id, name);
        return;
    }
    for (int32_t i = 0; i < back && cs.cooldowns.count(ability_id); ++i)
        refill_cooldown(cs, cs.addr, *key, ability_id, name);
}


/// A landed hit's `ModifyCooldownsIds` with `bUseAbilityCost`
/// (`UAoCAbilityComponent::ApplyModifyCooldownRecord`, protocol-ref;
/// `FAbilityCost::ChargeCost` at +0x70, Assertions.inl:48331): starts or restarts
/// `ability_id`'s cooldown window and deducts its first enabled positive ChargeCost
/// (clamped at 0), without spending Mana/stat or effect costs.
void GameServer::apply_cooldown_ability_cost(uint64_t actor, uint64_t ability_id, const std::string& record) {
    const auto key = client_of_actor(actor);
    auto* client = key ? clients_.find(*key) : nullptr;
    if (!client || !client->ability_sync) return;
    const auto state = character_states_.snapshot(*key);
    const auto* definition = ability_catalog().find(ability_id);
    if (!state || !definition || definition->cooldown.empty()) return;
    auto& cs = *client;
    const auto holder = cooldown_key(cs, ability_id);
    const auto name = cooldown_entry_name(holder, definition->name);
    const auto duration = character_states_.evaluate_expression(
        state->identity.id, definition->cooldown, "cooldown of " + definition->name);
    if (!std::isfinite(duration) || duration < 0.0) return;
    const auto max_expr = definition->cooldown_charges.empty()
        ? 1.0
        : character_states_.evaluate_expression(
              state->identity.id, definition->cooldown_charges, "charges of " + definition->name);
    const int32_t ceiling = std::max(1, static_cast<int32_t>(std::lround(max_expr)));
    const bool had = cs.cooldowns.count(holder) > 0;
    auto& owed = cs.cooldowns[holder];
    if (!had || (holder == ability_id && owed.maximum != ceiling)) {
        owed.maximum = ceiling;
        owed.remaining = ceiling;
    }
    const auto now = synchronized_seconds();
    owed.seconds = static_cast<float>(duration);
    owed.window_start = now;
    owed.refill_at = now + duration;
    owed.due_at = 0.0;
    int32_t spent = 0;
    for (const auto& cost : definition->costs) {
        if (!cost.enabled.empty()) {
            const auto on = character_states_.evaluate_expression(
                state->identity.id, cost.enabled, "whether " + definition->name + " costs anything");
            if (!std::isfinite(on) || on == 0.0) continue;
        }
        int32_t charge_cost = 1;
        if (cost.charge == "0") charge_cost = 0;
        else if (!cost.charge.empty() && cost.charge != "1") {
            const auto evaluated = character_states_.evaluate_expression(
                state->identity.id, cost.charge, "the charge cost of " + definition->name);
            charge_cost = std::isfinite(evaluated) ? static_cast<int32_t>(std::max<long>(0, std::lround(evaluated))) : 0;
        }
        if (charge_cost > 0) {
            owed.remaining = std::max<int32_t>(0, owed.remaining - charge_cost);
            owed.spent += charge_cost;
            spent = charge_cost;
            break;
        }
    }
    send_cooldown(cs, cs.addr, *key, holder, name);
    spdlog::info("[Combat] {} triggers {}'s cooldown ({:.1f}s, {} charge(s) spent, {} of {} left)",
                 record, name, duration, spent, owed.remaining, owed.maximum);
}


/// What `modify_cooldown` held for the ability this press consumed, applied
/// now that `replicate_cooldown` has started its cooldown; the hold is
/// dropped whatever happens, so nothing carries into a later use.
void GameServer::apply_held_cooldown_cuts(ClientState& cs, const std::string& client_key, uint64_t ability_id) {
    auto held = std::move(cs.held_cooldown_cuts);
    cs.held_cooldown_cuts.clear();
    cs.consuming_ability = 0;
    const auto actor = character_actor(client_key);
    for (const auto& [record, delta] : held) modify_cooldown(actor, ability_id, delta, record);
}


void GameServer::send_cooldown(ClientState& cs, const sockaddr_in& addr, const std::string& client_key,
                   uint64_t ability_id, const std::string& name) {
    namespace emit = aoc::protocol::emit;
    const auto& owed = cs.cooldowns.at(ability_id);
    emit::AbilityCooldown entry;
    entry.ability_id = ability_id;
    entry.seconds = owed.seconds;
    entry.triggered = true;
    entry.started = owed.window_start;
    entry.ends = owed.refill_at;
    entry.charges = owed.remaining;
    auto& item = cs.cooldown_items[ability_id];
    if (!item) item = ++cs.cooldown_item_id;
    try {
        const auto block = emit::CooldownCodec::cooldown(
            ability_component_guid(client_key), ++cs.cooldown_array_key, item, entry);
        aoc::net::WireJournal::instance().record("cooldown", block.data(), block.bit_pos());
        if (!send_reliable_blocks(cs, addr, client_key, kPawnChannel, block)) {
            if (cs.bot)
                spdlog::debug("[Combat] Cooldown for {} could not be sent", client_key);
            else
                spdlog::warn("[Combat] Cooldown for {} could not be sent", client_key);
            return;
        }
        // The three numbers the client is given, all of them, because
        // "the bar showed two minutes" could not be checked against
        // "until client time 1789828548.678" by anybody.
        spdlog::info("[Combat] {} on cooldown for {:.1f}s, until client time {:.3f} "
                     "(window {:.3f}, {} of {} charges left)",
                     name, entry.ends - entry.started, entry.ends, entry.started,
                     entry.charges, owed.maximum);
    } catch (const std::exception& ex) {
        spdlog::warn("[Combat] Cooldown for {} not built: {}", client_key, ex.what());
    }
}


/// The pool is full again: retail takes the entry out of the array rather
/// than leaving a spent one in it.
void GameServer::end_cooldown(ClientState& cs, const sockaddr_in& addr, const std::string& client_key,
                  uint64_t ability_id, const std::string& name) {
    namespace emit = aoc::protocol::emit;
    const auto item = cs.cooldown_items.find(ability_id);
    if (item == cs.cooldown_items.end()) return;
    // Before `refill_cooldown` erases the entry: the window's own anchor
    // is what "ready after Ns measured" is measured from.
    if (const auto owed = cs.cooldowns.find(ability_id); owed != cs.cooldowns.end()) {
        spdlog::info("[Timing] {} {}", name,
                     aoc::abilities::ready_text(synchronized_seconds() - owed->second.window_start,
                                                owed->second.spent, owed->second.seconds));
    }
    try {
        const auto block = emit::CooldownCodec::cooldown_ended(
            ability_component_guid(client_key), ++cs.cooldown_array_key, item->second);
        aoc::net::WireJournal::instance().record("cooldown_ended", block.data(), block.bit_pos());
        if (send_reliable_blocks(cs, addr, client_key, kPawnChannel, block))
            spdlog::info("[Combat] {} is off cooldown, its entry removed", name);
    } catch (const std::exception& ex) {
        spdlog::warn("[Combat] Cooldown removal for {} not built: {}", client_key, ex.what());
    }
    cs.cooldown_items.erase(ability_id);
}


/// Casts that have finished and charges that have come back. Called once
/// per combat tick, which is what gives both their resolution.
void GameServer::advance_cooldowns(ClientState& cs, const sockaddr_in& addr, const std::string& client_key) {
    if (!cs.ability_sync || cs.cooldowns.empty()) return;
    const auto now = synchronized_seconds();
    const auto steady_now = std::chrono::steady_clock::now();
    std::vector<std::pair<uint64_t, bool>> due;   // ability, is a refill
    for (const auto& [ability_id, owed] : cs.cooldowns) {
        if (owed.due_at > 0.0 && now >= owed.due_at) {
            if (!aoc::net::cooldown_waits_on_hold(
                    cs, ability_id, steady_now,
                    [&](uint64_t id) { return cooldown_key(cs, id); }))
                due.emplace_back(ability_id, false);
        } else if (owed.due_at == 0.0 && owed.refill_at > 0.0 && now >= owed.refill_at)
            due.emplace_back(ability_id, true);
    }
    for (const auto& [ability_id, is_refill] : due) {
        const auto* definition = ability_catalog().find(ability_id);
        const auto name = definition ? definition->name : std::to_string(ability_id);
        if (is_refill) refill_cooldown(cs, addr, client_key, ability_id, name);
        else start_cooldown(cs, addr, client_key, ability_id, name);
    }
}


// ---- Cancelling a use in progress (docs/abilities.md, "Cancelling a cast")
//
// A dodge rolled during `Cleric_Judgment`'s cast ends the cast in retail:
// `General_Dodge` has `bForceAnimCancel`, so `CanUseAbility` cancels the
// running instance instead of answering `CastInProgress`, and the roll plays
// at once. The cast never reaches its hit notify (3.0368) nor its
// `AoCAnimNotify_DeferredAbilityConsumption` (3.0354), which is where it
// would have paid its Mana or Divine Power, spent its charge and started its
// cooldown. Bug #5: here the roll queued behind the cast, the cast was ended
// on the wire only, and its hit, its price and its cooldown all stood.
//
// Every use admitted leaves a receipt (abilities/use_receipt.h,
// `remember_use`); a press that cancels reads them (`aoc::net::cancelled_by`)
// and `cancel_running_uses` undoes what each cancelled use had not yet done.

/// Uses the server keeps out of any cancel, whatever the record says: a
/// held drain (Sprint, Guard: ended by their own release), a rest (ended by
/// getting up, `end_rest`) and an AFK fishing session (fishing.inl).
bool GameServer::spared_from_cancel(const ClientState& cs, const std::string& client_key, uint64_t ability) const {
    return cs.drains.find(ability) != nullptr || (ability && ability == cs.resting_ability)
        || (ability == aoc::world::fishing::kEconomyFishingCast && fishing_owns_use(client_key));
}


/// The receipt of a use just confirmed: what it paid (`pay_for_use`, kept in
/// `use_paid`), the charges it took (`replicate_cooldown`), where its
/// montage plays and lets the character go (`begin_animation`), and where
/// that montage consumes it -- the step's
/// `AoCAnimNotify_DeferredAbilityConsumption` on the wall clock, through the
/// same clock every notify is read on (`AbilityTiming::at_wall`). A step
/// with no such notify is consumed at its trigger.
void GameServer::remember_use(ClientState& cs, const std::string& client_key,
                  const aoc::abilities::AbilityDefinition& definition,
                  const aoc::protocol::emit::AbilityTrigger& trigger, int32_t charges) {
    const auto now = std::chrono::steady_clock::now();
    aoc::abilities::UseReceipt receipt;
    receipt.ability = definition.id;
    receipt.instance = trigger.client_instance_id;
    receipt.admitted_choice = aoc::abilities::take_use_choice(cs.pending_use_choice, receipt.ability, receipt.instance);
    receipt.animation = trigger.animation_index;
    receipt.started = cs.ability_start;
    receipt.free_at = cs.animation_free_at;
    receipt.speed = cast_speed_stat(client_key, &definition);
    receipt.held = definition.held;
    receipt.paid = std::move(cs.use_paid);
    cs.use_paid.clear();
    receipt.charges = charges;
    receipt.deferred_cost = defers_effect_consumption(&definition);
    receipt.deferred_consume = !receipt.deferred_cost && defers_ability_consumed(&definition, trigger.animation_index);
    if (const auto at = definition.consumes_at(trigger.animation_index)) {
        if (const auto* record = timing_catalog().find(definition.name)) {
            const auto step = record->for_step(trigger.animation_index);
            const auto rate = montage_speed(client_key, &definition, trigger.animation_index);
            const auto resume = cast_sections().resume_at(definition.name, trigger.animation_index);
            receipt.consumes_at = cs.ability_start + std::chrono::milliseconds(static_cast<int>(
                std::lround(step.at_wall(*at, rate, resume) * 1000.0)));
            receipt.consume_montage = *at;
            receipt.consumed_after_release = definition.held && resume > 0 && *at >= resume;
        }
    }
    if (const auto window = definition.anim_cancel_at(trigger.animation_index)) {
        if (const auto* record = timing_catalog().find(definition.name)) {
            const auto step = record->for_step(trigger.animation_index);
            const auto rate = montage_speed(client_key, &definition, trigger.animation_index);
            const auto resume = cast_sections().resume_at(definition.name, trigger.animation_index);
            const auto on_wall = [&](float montage) {
                return cs.ability_start + std::chrono::milliseconds(static_cast<int>(
                    std::lround(step.at_wall(montage, rate, resume) * 1000.0)));
            };
            receipt.anim_cancel_from = on_wall(window->from);
            receipt.anim_cancel_until = on_wall(window->until);
            receipt.anim_cancel_ends = window->ends;
        }
    }
    aoc::abilities::keep_receipt(cs.use_receipts, std::move(receipt), now,
                                 [&](uint64_t ability) { return aoc::net::hold_live(cs, ability, now); });
}


/// Where the consumption of use `instance` of `ability` falls once its
/// montage has been moved on: `released`, the hold's own release
/// (`report_hold_release`) -- the montage leaves its loop for the section
/// the notify is in, as `release_held_hits` moves the strike -- or the
/// cast's branch, reported by the client or jumped to by `release_cast`
/// (`rebase_hits_on_branch`) -- the montage is at its resume now. Either way
/// the notify is that far ahead of `now`, at the use's own rate, and no
/// longer waits for a key the client has let go of.
///
/// Only a notify at or past the resume is moved: one before it was reached
/// on the nominal clock the receipt already has. Only once per use
/// (`UseReceipt::moved`), and a branch report does not move a held use
/// whose key is still down -- its strike landing does
/// (`aoc::abilities::note_landing`).
void GameServer::move_receipt_on(ClientState& cs, const std::string& client_key, uint64_t ability, int32_t instance,
                     bool released) {
    auto* receipt = aoc::abilities::receipt_of(cs.use_receipts, ability, instance);
    if (!receipt || !receipt->consumes_at || receipt->moved) return;
    const auto now = std::chrono::steady_clock::now();
    if (!released && receipt->held && aoc::net::hold_live(cs, ability, now)) return;
    const auto* definition = ability_catalog().find(ability);
    const auto* record = definition ? timing_catalog().find(definition->name) : nullptr;
    if (!record) return;
    const auto at = definition->consumes_at(receipt->animation);
    const auto resume = cast_sections().resume_at(definition->name, receipt->animation);
    if (!at || !(resume > 0) || *at < resume) return;
    const auto step = record->for_step(receipt->animation);
    const auto rate = montage_speed(client_key, definition, receipt->animation);
    const double from = released ? *at - step.into_section(*at) : resume;
    const auto ahead = step.wall_from(from, *at, rate);
    receipt->moved_on(now + std::chrono::milliseconds(static_cast<int>(std::lround(ahead * 1000.0))));
    if (const auto owed = cs.cooldowns.find(cooldown_key(cs, ability));
        owed != cs.cooldowns.end() && owed->second.due_at > 0.0)
        owed->second.due_at = synchronized_seconds() + ahead;
    spdlog::debug("[Combat] {} (instance {}) is consumed {:.3f}s after its {}", definition->name,
                  receipt->instance, ahead, released ? "release" : "branch");
}


GameServer::CasterMark GameServer::caster_mark(const std::string& client_key) {
    CasterMark mark;
    // Read off the seated character, not a whole snapshot's copy: asked around every use.
    const bool seated = character_states_.read(client_key, [&](const aoc::world::Character& character) {
        for (const auto& on : character.status().effects)
            mark.status.emplace_back(on.record, on.applied.time_since_epoch().count(),
                                     on.expires.time_since_epoch().count());
        for (const auto& effect : character.effects()) mark.pressed.push_back(effect.effect_id);
        mark.stats = character.effect_stats();
        return true;
    }).has_value();
    if (!seated) return mark;
    std::sort(mark.status.begin(), mark.status.end());
    std::sort(mark.pressed.begin(), mark.pressed.end());
    return mark;
}


/// The uses in `cancelled` ended where they stand, by `why` ("General_Dodge",
/// "Esc", "Status_Stunned"):
///
///   * what each had still to do is taken back (`aoc::net::take_back_use`):
///     its hits not yet due, its area ticks, the field its cast was to
///     leave, and the zones its press stood up whose notify its montage
///     never reached (`aoc::net::take_back_zones`). A projectile already
///     loosed flies on, and so does the field it carries.
///   * its hold ends, and its entry comes out of the active array, the
///     watchers told (`end_ability`). `ClientEndAbility` only when
///     `tell_client`: after a roll the client cancelled its own instance
///     when it let the roll through (the same `CanCancel` runs there), and
///     retail sends that call only for a refused trigger. Esc stops nothing
///     on the client (it only sends `ServerEndAbility`, protocol-ref), and a
///     stun is the server's own doing: without the call the client's
///     predicted instance and cast bar would run on to their end while the
///     server has dropped its hits (#1260).
///   * what is owed is settled (`aoc::abilities::settle_cancel`): a use not
///     yet consumed has what its press put on taken off, and gets back what
///     it paid and the charges it took (`aoc::net::give_charge_back`) --
///     unless its press renewed an effect, moved a passive or stood up a
///     zone past its notify, which a cancel cannot take back, and then the
///     press stands as a whole, as a consumed one does. Whatever keeps
///     its price starts at once a cooldown it still owed for its cast's
///     end: the cast is over.
///   * the character is free at once, so whatever cancelled it starts now
///     instead of "N ms late".
void GameServer::cancel_running_uses(ClientState& cs, const sockaddr_in& addr, const std::string& client_key,
                         const aoc::world::CharacterSnapshot& state,
                         const std::vector<aoc::abilities::UseReceipt>& cancelled, const std::string& why,
                         bool tell_client,
                         std::optional<std::chrono::steady_clock::time_point> cancelled_at) {
    if (cancelled.empty()) return;
    const auto now = cancelled_at.value_or(std::chrono::steady_clock::now());
    bool cancelled_foreground = false;
    for (auto receipt : cancelled) {
        // An Unstuck cancelled before its hit lands never kills (handle_unstuck_use).
        if (receipt.ability == aoc::abilities::kGeneralUnstuckAbility && cs.unstuck_due) {
            cs.unstuck_due.reset();
            spdlog::info("[Combat] General_Unstuck of {} is cancelled by {}: its hit does not land", client_key, why);
        }
        // A General_DropCrate cancelled before its 0.65 s put-down notify leaves the crate on the back
        // (design/ability-timing.json:13196-13209, docs/trading-captures.md:598-623).
        if (receipt.ability == aoc::world::kDropCrateAbility && cs.crate_drop.drop_due && now < *cs.crate_drop.drop_due) {
            cs.crate_drop.drop_due.reset();
            spdlog::info("[Trade] General_DropCrate of {} is cancelled by {}: the crate stays on the back", client_key, why);
        }
        const auto* definition = ability_catalog().find(receipt.ability);
        const auto name = ability_catalog().label(receipt.ability);
        const bool hold_stood = aoc::net::hold_live(cs, receipt.ability, now);
        // Its zones whose notify its montage never reached go before it is
        // settled: only one past its notify keeps the press standing
        // (`placed_zone`).
        const auto zones_back = aoc::net::take_back_zones(lingering_zones_, receipt, now);
        // A montage window's field already in the world ends with the
        // montage it belongs to (`retire_montage_fields`), not when its window
        // would have: a cancelled Bard dance stops pulsing at once.
        if (const auto fields = aoc::net::retire_montage_fields(lingering_zones_, receipt, now))
            spdlog::info("[Combat] {}'s {} ends {} montage field(s) with its cancel", client_key, name, fields);
        const auto settlement = aoc::abilities::settle_cancel(receipt, now, hold_stood);
        const auto* record = definition ? timing_catalog().find(definition->name) : nullptr;
        // When a projectile's launch notify passes, on this use's own clock,
        // the speed its press was given (`UseReceipt::speed`), as its
        // consumption and its zones' notifies were: past it, the projectile
        // is in the world and is not the cast's to take back. Asked only of a
        // hit that carries one.
        const auto launched = [&](const ClientState::PendingHit& hit) {
            if (!record || !definition) return true;
            const auto step = record->for_step(hit.animation);
            const auto rate = step.play_rate(receipt.speed);
            const auto resume = cast_sections().resume_at(definition->name, hit.animation);
            return now >= receipt.started + std::chrono::milliseconds(static_cast<int>(
                              std::lround(step.at_wall(hit.montage, rate, resume) * 1000.0)));
        };
        const auto taken = aoc::net::take_back_use(cs, receipt.ability, receipt.instance, now, launched);
        // An interrupted montage never reaches its pending Effect notify.
        // Point effects already applied keep their record's own clock.
        end_held_effect_windows(cs, client_key, receipt.ability);
        end_contact_windows(client_key, receipt.ability, receipt.instance);
        end_intercept_travel(cs, client_key, receipt.ability, receipt.instance);
        if (aoc::abilities::held_by(cs.holding, receipt.ability)) {
            cs.holding = {};
            cs.hold_cap = {};
        }
        if (!settlement.consumed) {
            if (auto* live = aoc::abilities::receipt_of(cs.use_receipts, receipt.ability, receipt.instance)) {
                live->deferred_cost = false;
                live->deferred_consume = false;
            }
        }
        const bool cancelling_emote = cs.emote_use && cs.emote_use->ability == receipt.ability
            && cs.emote_use->instance == receipt.instance;
        if (!cancelling_emote) cancelled_foreground = true;
        end_ability(cs, addr, client_key, receipt.ability);
        if (cancelling_emote) {
            if (tell_client && send_client_end_ability(cs, addr, client_key, receipt.instance))
                spdlog::info("[Combat] ClientEndAbility {} sent to {} ({} is cancelled by {})",
                             receipt.instance, client_key, name, why);
        }
        if (cs.last_trigger_live && cs.last_trigger_ability == receipt.ability
            && cs.last_trigger_instance == receipt.instance) {
            if (const auto instance = aoc::net::take_use_end(cs);
                instance && tell_client && send_client_end_ability(cs, addr, client_key, *instance))
                spdlog::info("[Combat] ClientEndAbility {} sent to {} ({} is cancelled by {})", *instance,
                             client_key, name, why);
            cs.cast_released = true;
        }
        // What its press put on, off again: its montage never reached the
        // notify that puts it on (Cleric_CommunalRestoration's TempHP buff
        // went on 2.4 s ahead of its cast's end, live 2026-09-26 23:24:42).
        size_t off = 0;
        if (settlement.take_off)
            for (const auto effect : receipt.put_on) {
                if (character_states_.remove_effect(state.identity.id, effect)) ++off;
                hide_effect(cs, addr, client_key, effect);
            }
        std::string settled;
        // The charges came out of the tag's entry when a sharer's was
        // running (`replicate_cooldown`), so they go back to it.
        const auto holder = cooldown_key(cs, receipt.ability);
        const auto entry_name = cooldown_entry_name(holder, name);
        auto owed = cs.cooldowns.find(holder);
        if (settlement.refund) {
            cs.due_cooldown_cuts.erase(holder);
            if (owed != cs.cooldowns.end()) {
                switch (aoc::net::give_charge_back(owed->second, receipt.charges)) {
                case aoc::net::ChargeBack::QuietErase:
                    cs.cooldowns.erase(owed);
                    break;
                case aoc::net::ChargeBack::Removed:
                    end_cooldown(cs, addr, client_key, holder, entry_name);
                    cs.cooldowns.erase(holder);
                    break;
                case aoc::net::ChargeBack::Resend:
                    send_cooldown(cs, addr, client_key, holder, entry_name);
                    break;
                case aoc::net::ChargeBack::Quiet:
                case aoc::net::ChargeBack::None:
                    break;
                }
            }
            const auto actor = character_actor(client_key);
            for (const auto& price : receipt.paid) {
                if (price.pool) {
                    if (const auto pool = aoc::world::pool_of(price.stat_id))
                        character_states_.restore(state.identity.id, *pool, price.amount);
                } else {
                    const auto [low, high] = effects().stat_bounds(price.stat, actor, now);
                    character_states_.move_effect_stat(state.identity.id, price.stat, price.amount, low, high);
                }
                settled += fmt::format("{}{:.0f} {}", settled.empty() ? "" : " + ", price.amount, price.stat);
            }
            settled = fmt::format("not yet consumed: {}{} given back", settled.empty() ? "nothing paid" : settled,
                                  receipt.charges ? fmt::format(" and {} charge(s)", receipt.charges) : "");
        } else {
            if (settlement.start_cooldown && owed != cs.cooldowns.end()
                && owed->second.due_at > synchronized_seconds())
                start_cooldown(cs, addr, client_key, holder, entry_name);
            settled = settlement.consumed
                ? (receipt.consumes_at ? "already consumed: its price and cooldown stand"
                                       : "consumed at its trigger: its price and cooldown stand")
                : fmt::format("not yet consumed, but {}, which a cancel cannot take back: its price, its "
                              "cooldown and what it put on stand",
                              receipt.renewed ? "its press renewed an effect already standing"
                              : receipt.reacted ? "a passive answered its press"
                              : "a zone its press stood up is past its notify (in the world, or on its way "
                                "there in a loosed projectile)");
        }
        if (off) settled += fmt::format("; {} effect(s) its press put on taken off", off);
        aoc::net::forget_receipt(cs, receipt.instance);
        spdlog::info("[Combat] {}'s {} (instance {}) is cancelled by {} {:.2f}s in: {} hit(s), {} area tick(s){} "
                     "taken back, {} projectile(s) left in flight; {}",
                     state.identity.name, name, receipt.instance, why,
                     std::chrono::duration<double>(now - receipt.started).count(), taken.hits, taken.sweeps,
                     (taken.zone || zones_back) ? " and its field" : "", taken.in_flight, settled);
    }
    // Nothing is left playing on the foreground slot: what cancelled it begins now.
    if (cancelled_foreground) {
        cs.ability_start = now;
        cs.animation_free_at = now;
    }
}


/// When a channeled ability's target dies or becomes invalid (ChannelDeathService::IChannelDeathSink).
/// Jumps the montage to its Exit section on the wire, drops pending hits, settles costs/cooldowns
/// through use_receipt.h settlement rules, and ends the ability for caster and observers.
void GameServer::end_channel_on_target_death(const std::string& caster_key,
                                 uint64_t ability_id,
                                 int32_t instance,
                                 uint64_t target_actor,
                                 int animation) {
    auto* client = clients_.find(caster_key);
    if (!client) return;
    auto& cs = *client;
    const auto state = character_states_.snapshot(caster_key);
    if (!state) return;
    const auto* definition = ability_catalog().find(ability_id);
    const auto name = ability_catalog().label(ability_id);

    spdlog::info("[Combat] {}'s channel {} (instance {}) ended: target {:#x} died",
                 caster_key, name, instance, target_actor);

    // 1. Same-montage jump to Exit section on wire for caster and observers
    const auto item_it = cs.active_ability_items.find(ability_id);
    if (definition && cs.ability_sync && item_it != cs.active_ability_items.end()) {
        const auto exit_pos = cast_sections().exit_at(definition->name, animation);
        send_cast_jump(cs, cs.addr, caster_key, definition, animation, exit_pos, item_it->second);
    }

    // 2. Take receipts or synthesize fallback receipt for settlement
    std::vector<aoc::abilities::UseReceipt> receipts;
    for (const auto& r : cs.use_receipts) {
        if (r.ability == ability_id && (instance == 0 || r.instance == instance)) {
            receipts.push_back(r);
        }
    }
    if (receipts.empty()) {
        aoc::abilities::UseReceipt fallback;
        fallback.ability = ability_id;
        fallback.instance = instance;
        fallback.started = cs.ability_start.time_since_epoch().count()
                         ? cs.ability_start
                         : std::chrono::steady_clock::now();
        receipts.push_back(fallback);
    }

    // 3. Settle receipt, stop ticks, end ability on wire, and notify client
    cancel_running_uses(cs, cs.addr, caster_key, *state, receipts, "target died", true);
}


/// Esc during a cast (`bMayEscCancel`): the client's `ServerEndAbility` for
/// the use on record while that use still plays and has not been consumed
/// is a cancel, the same one a roll makes. Only when the call names that
/// use's own server instance (`named`, the id its confirmation gave it,
/// `active_ability_items`). A named end is routed to that active item before
/// this call; another item's end cannot cancel this use. An omitted argument
/// retains the existing plain end. Not for a held use,
/// whose own release says how it ends (`report_hold_release`), nor for one
/// already consumed, which `ServerEndAbility` merely ends as it always has,
/// nor for a pet's (`aoc::net::pets_own`). True when it cancelled.
/// The client's Esc stops no montage of its own (docs/abilities.md,
/// "Cancelling a cast"), so the cancel ends the client's instance with
/// `ClientEndAbility`, as a stun's does; without it the Mage's own client
/// played the cancelled Fireball to its end (#1260).
bool GameServer::escape_cancels_use(ClientState& cs, const sockaddr_in& addr, const std::string& client_key,
                        std::optional<int32_t> named) {
    if (!cs.last_trigger_live || !named) return false;
    const auto now = std::chrono::steady_clock::now();
    const auto receipt = std::find_if(cs.use_receipts.begin(), cs.use_receipts.end(),
                                      [&](const aoc::abilities::UseReceipt& kept) {
                                          return kept.ability == cs.last_trigger_ability
                                              && kept.instance == cs.last_trigger_instance;
                                      });
    if (receipt == cs.use_receipts.end()) return false;
    const auto item = cs.active_ability_items.find(receipt->ability);
    if (item == cs.active_ability_items.end() || static_cast<int32_t>(item->second) != *named) return false;
    const auto* definition = ability_catalog().find(receipt->ability);
    const bool unreleased_held = receipt->held && !cs.cast_released;
    if (!aoc::net::cancellable_use(*receipt, definition, now, unreleased_held, true,
                                   [&] { return spared_from_cancel(cs, client_key, receipt->ability); },
                                   unreleased_held)
        || !definition->may_esc_cancel)
        return false;
    const auto state = character_states_.snapshot(client_key);
    if (!state) return false;
    cancel_running_uses(cs, addr, client_key, *state, {*receipt}, "Esc", true);
    return true;
}


/// A lock that stands on a caster whose use still plays ends that use
/// (`world::lock_refusing_use`: stunned, knocked down). Inferred, not seen:
/// a stun or a knockdown plays its own crowd-control montage on the
/// character (`FCrowdControlRecordBase::AnimationRequest`, `MontagePaths`),
/// which would interrupt the cast's montage before its hit and consumption
/// notifies, but no capture of a caster stunned mid-cast has been read, and
/// the caller of the cancel (protocol-ref) on that path was not traced
/// (docs/open-defects.md, "A cast cancelled by a roll"). The server ends
/// the use on its own, so the client is told (`ClientEndAbility`). Asked
/// from the combat tick, ahead of the hits it would otherwise land. Not a
/// pet's use (`aoc::net::pets_own`): the lock is on the caster.
void GameServer::interrupt_locked_uses(ClientState& cs, const std::string& client_key) {
    // Music may no longer occupy last_trigger after a weave. Evaluate the
    // standing CC's own ability-disable filter for this independent group;
    // ordinary Health damage and hit reactions are not disable effects.
    if (cs.music_use) {
        // Evaluate in-place under WorldState::read without copying StatusEffect vectors on every tick.
        const auto* definition = ability_catalog().find(cs.music_use->ability);
        const auto& effects = effect_records();
        const auto& crowd_control = crowd_control_records();
        const auto now = std::chrono::steady_clock::now();
        const bool end_music = character_states_.read(
            client_key, [now, definition, &effects, &crowd_control](const aoc::world::Character& character) {
                return aoc::combat::CharacterInterruptProbe::should_end_music(
                    character, definition, effects, crowd_control, now);
            }).value_or(false);
        if (end_music)
            finish_music_use(cs, cs.addr, client_key);
    }
    if (cs.use_receipts.empty()) return;
    const auto now = std::chrono::steady_clock::now();
    std::vector<aoc::abilities::UseReceipt> ended;
    for (const auto& receipt : cs.use_receipts) {
        // Unlike Esc and the reins, a lock ends a held use and a consumed one that still plays.
        if (!aoc::net::cancellable_use(receipt, ability_catalog().find(receipt.ability), now,
                                       aoc::net::hold_live(cs, receipt.ability, now), false,
                                       [&] { return spared_from_cancel(cs, client_key, receipt.ability); }))
            continue;
        ended.push_back(receipt);
    }
    // Nothing still playing: nothing is left for a receipt to answer for,
    // and the character's state is not read every tick for it.
    if (ended.empty()) {
        cs.use_receipts.erase(std::remove_if(cs.use_receipts.begin(), cs.use_receipts.end(),
                                             [&](const aoc::abilities::UseReceipt& kept) {
                                                 return !kept.retained(now, aoc::net::hold_live(cs, kept.ability, now));
                                             }),
                              cs.use_receipts.end());
        return;
    }
    const auto& effects = effect_records();
    const auto& crowd_control = crowd_control_records();
    const bool locked = character_states_.read(
        client_key, [now, &effects, &crowd_control](const aoc::world::Character& character) {
            return aoc::combat::CharacterInterruptProbe::has_potential_interrupt(
                character, effects, crowd_control, now);
        }).value_or(false);
    if (!locked) return;
    const auto state = character_states_.snapshot(client_key);
    if (!state || state->dead) return;
    if (const auto* lock = aoc::world::lock_refusing_use(*state, false, now)) {
        cancel_running_uses(cs, cs.addr, client_key, *state, ended, lock->name, true);
        return;
    }
    // Filtered CC (silences, disarm, Crocodile_Clench_Root) also interrupts
    // running casts whose ability matches the standing disable filter, matching
    // `cs.music_use` above.
    std::vector<aoc::abilities::UseReceipt> disabled_ended;
    std::string reason;
    for (const auto& receipt : ended) {
        const auto* definition = ability_catalog().find(receipt.ability);
        if (!definition) continue;
        const auto disabled = aoc::combat::ability_disabling_effect(
            *definition, state->status_effects, effect_records(), crowd_control_records(), now);
        if (disabled.effect && !disabled.unresolved) {
            if (reason.empty()) reason = disabled.effect->name;
            disabled_ended.push_back(receipt);
        }
    }
    if (!disabled_ended.empty())
        cancel_running_uses(cs, cs.addr, client_key, *state, disabled_ended, reason, true);
}


void GameServer::confirm_ability(ClientState& cs, const sockaddr_in& addr, const std::string& client_key,
                     uint64_t ability_id, int32_t animation_index) {
    namespace emit = aoc::protocol::emit;
    if (!cs.ability_sync) return;
    // Retail keeps exactly one entry in the array: the capture of a
    // block shows the previous item deleted and the new one added, in
    // that order. Ours only ever added, so the array grew an item per
    // use -- nine of them in half a minute of holding a block -- and the
    // client had a list of abilities it believed were all still running.
    // Only this ability's own entry is replaced. Everything else the
    // character is running stays where it is.
    const auto* ending_definition = ability_catalog().find(ability_id);
    end_ability(cs, addr, client_key, ability_id,
        ending_definition && ending_definition->shared_cooldown_tag == "Bard_Music");
    emit::ActiveAbility ability;
    ability.ability_id = ability_id;
    cs.last_confirm_target_actor = 0;
    cs.last_confirm_cast_targeted = false;
    ability.server_instance_id = ++cs.ability_item_id;
    ability.instigator = pawn_reference(client_key);
    // The point the client clicked, handed straight back. Retail's
    // Magma Field confirmation carries it in `TargetTransforms` and its
    // Frostbolt one does not -- the difference is the ability record's
    // `bIsAOEClickedAbility`, and a trigger that sent a point is exactly
    // the set of uses that need one back
    // (protocol/emit/active_ability_codec.h).
    ability.has_placement = cs.last_trigger_has_location;
    ability.place_x = cs.last_trigger_x;
    ability.place_y = cs.last_trigger_y;
    ability.place_z = cs.last_trigger_z;
    // Not the animation index: retail runs this counter up one per update
    // of the item, and a number that never changes is an update the
    // client has no reason to read as new.
    ability.animation_counter = ++cs.animation_counter;

    // Neither of the next two is a length in seconds, and both were got
    // wrong here before by reasoning about what they ought to mean rather
    // than reading what retail puts in them (`cast_duration_for` and
    // `cast_speed_stat`).
    if (const auto* definition = ability_catalog().find(ability_id)) {
        const bool instant = instant_use_choice(client_key, *definition, cs.last_trigger_instance) != nullptr;
        ability.cast_duration = instant ? 0.0f : cast_duration_for(client_key, definition, animation_index);
        ability.montage_group = aoc::abilities::montage_group_of(definition);
        const auto rate = cast_speed_stat(client_key, definition);
        if (rate > 0) ability.play_rate = static_cast<float>(rate);
        // A montage on a confirmation, but only where the item's empty
        // target array is the truth.
        //
        // The montage is what lets `ApplyReplicatedAbilityAnimationState`
        // past its first gate: with `info->Montage` null it returns at
        // protocol-ref and nothing else in the item is read. With one it
        // binds the instance and calls protocol-ref, which copies the
        // item's `Targets`, `TargetTransforms` and `ReplicatedProgressInfo`
        // straight onto the `UAbilityInst`. So one gate carries both the
        // aim point and the cast length, and skipping it drops the cast
        // length with everything else -- `Mage_MagmaField`'s bar stops
        // moving the moment the montage is left out.
        //
        // Sending it for every ability is worse: this server writes
        // `Targets` empty, and for a targeted ability that overwrites the
        // one the client predicted. `Mage_Frostbolt` fired its projectile
        // into nothing and `AAoCAbilityProjectile::FadeOutAndDestroy()`
        // followed in the same millisecond; `Mage_LightningStrike` lost
        // its strike.
        //
        // A ground-placed ability has no target to lose, and retail's own
        // items agree: its Magma Field carries `Targets []` with a
        // montage, its Frostbolt carries `Targets [1]` with one. Empty is
        // right for the first and wrong for the second, so the montage
        // goes with the first only. The rest get it when this server can
        // export the struck actor's `CollisionCylinder` and fill the
        // array properly; the jump carries a montage either way, and by
        // then the client is no longer using what it predicted.
        // Ground-placed is one case where the empty array is the truth.
        // A SELF-CAST is the other, and it was missing. `Tank_Aegis`
        // puts a dome on the Tank: it sends no aim point and selects
        // nobody, so its `Targets` is legitimately empty -- and with the
        // montage withheld the client returned at that first gate and
        // drew nothing at all for the dome's whole fifteen seconds,
        // while `Tank_AbsorptionField` one slot along sent an aim point,
        // got its montage and drew its ring. Nothing is at risk here for
        // the reason the paragraph above gives: the danger is an empty
        // array overwriting a target the client predicted, and a use
        // that has selected nobody has no such prediction to lose.
        //
        // And the third case, which closes the paragraph above: the
        // array can be filled now. Retail's Frostbolt carries
        // `Targets [1]` and the one entry is the struck actor's
        // `CollisionCylinder` -- and that is not new information here.
        // `confirm_hit` has named the same capsule, with the same
        // server id and randomizer, on every landing since it was
        // written; `NpcCombatant::capsule_guid` is where it comes from.
        // So a use aimed at a mob sends the mob, and then the montage is
        // no longer a lie about what the ability is pointed at. Without
        // it every targeted ability played no animation at all: the
        // client returns at `ApplyReplicatedAbilityAnimationState`'s
        // first gate and reads nothing else in the item.
        //
        // Not for a volley: a use whose projectiles come down in a splash
        // and which was not aimed at the ground. It gets neither Targets
        // nor the montage, whether or not anything is selected -- the
        // client aims such a volley itself, and an item that carries a
        // montage is adopted wholesale, empty target list and all, which
        // leaves the arrows nowhere to go. Play settled it: with the spear
        // drawn the server refuses Air Strike, sends nothing, and the
        // client draws the whole volley; with the bow drawn the server
        // confirmed it -- `montage 0x2000000029, 0 target(s)`, the right
        // asset, through the self-cast rule below because nothing was
        // selected -- and the client drew nothing. The self-cast rule is
        // right for what it was written for: Aegis launches nothing.
        // Everything that strikes the actor it names -- Lightning Strike,
        // Frostbolt, Acrobatic Strike -- is unaffected.
        const bool volley = !ability.has_placement
                         && lands_as_projectile_splash(*definition, animation_index);
        // The self-cast above is a self ability that applies to no enemy, as
        // Aegis does. "Self" in design/ability-aim.json says only that the
        // ability needs no target: Rogue_Kick is self and wants an enemy
        // selected, so it is confirmed with the one selected, as it was
        // before the self-cast rule (TargetingCatalog::ignores_selected_enemy).
        const bool self_cast = targeting_catalog().ignores_selected_enemy(definition->id);
        const bool is_ground = targeting_catalog().is_ground(definition->id) || ability.has_placement;
        const auto* admitted_choice = aoc::abilities::admitted_use_choice(cs.pending_use_choice, cs.use_receipts,
            definition->id, cs.last_trigger_instance);
        const bool frozen_unit_target = targeting_catalog().aim_mode(definition->id) == "unit"
            && targeting_catalog().target_requirement(definition->id) == "Always"
            && admitted_choice && admitted_choice->recipient.has_value();
        const auto frozen_recipient = frozen_unit_target
            ? admitted_hit_recipient(cs, client_key, definition->id, cs.last_trigger_instance) : std::nullopt;
        if (!self_cast && !is_ground && !volley) {
            if (frozen_unit_target) {
                if (frozen_recipient)
                    if (const auto primitive = hit_target_primitive(client_key, frozen_recipient->actor))
                        ability.targets.push_back({primitive->ObjectId, primitive->ServerId, primitive->Randomizer});
            } else if (const auto& harm = cs.harm_target(); harm.is_valid()) {
                if (const auto* aimed = npc_combat().find(harm.ObjectId);
                    aimed && aimed->capsule_guid && npc_observed(cs, aimed->actor_guid)) {
                    ability.targets.push_back({aimed->capsule_guid, aimed->server_id, aimed->randomizer});
                } else if (definition->name == "Fighter_Blitz" || definition->name == "Rogue_Shadowstep") {
                    // Blitz's velocity and Shadowstep's teleport notify read
                    // UAbilityInst.Targets (protocol-ref / protocol-ref).
                    // A player alias needs its visible CollisionCylinder too.
                    const auto character = remote_players_.character_at(harm.ObjectId);
                    const auto owner = character ? caster_of(*character) : std::nullopt;
                    const auto* player = owner ? clients_.find(*owner) : nullptr;
                    if (player && player->phase >= ClientState::CONNECTED && player->char_id == *character) {
                        const auto actor = character_actor(*owner);
                        const auto recipient = hit_recipient_of(cs, client_key, actor);
                        const auto mask = targeting_catalog().applicable_targets(definition->id);
                        if (recipient && recipient->candidate.player
                            && (definition->name == "Rogue_Shadowstep"
                                ? mask && aoc::world::hit_is_for(static_cast<uint8_t>(*mask), 0,
                                    aoc::world::applicable_life_state::kAlive, recipient->candidate)
                                : aoc::world::selection_is_hostile(recipient->candidate.permissions,
                                                                   recipient->candidate.party)))
                            if (const auto primitive = hit_target_primitive(client_key, actor))
                                ability.targets.push_back({primitive->ObjectId, primitive->ServerId, primitive->Randomizer});
                    }
                } else if (const auto mask = targeting_catalog().applicable_targets(definition->id);
                           mask && (*mask & aoc::world::affected_target::kEnemy)) {
                    // Projectile targeting consumes the selected primitive too
                    // (docs/fix-patterns.md, P284/P301). Reuse the actual live
                    // hostile-player/range check and the viewer's opened capsule.
                    const auto player = hostile_selected_player(cs, client_key, ability_id);
                    const auto pet = player ? std::nullopt : hostile_companion(cs, client_key, harm.ObjectId);
                    if (const auto actor = player ? player->actor : pet ? pet->actor_guid : 0)
                        if (const auto primitive = hit_target_primitive(client_key, actor);
                            primitive && primitive->is_valid())
                            ability.targets.push_back({primitive->ObjectId, primitive->ServerId, primitive->Randomizer});
                }
            }
        }
        // Unit casts name the admitted recipient's primitive, including self fallback.
        // Keep a captured unit recipient even when the active selection changes.
        cs.last_confirm_cast_targeted = aoc::combat::unit_cast_target_rule(*definition, targeting_catalog()).handled;
        if (cs.last_confirm_cast_targeted) {
            cs.last_confirm_target_actor = frozen_unit_target ? (frozen_recipient ? frozen_recipient->actor : 0)
                : cast_target_actor(cs, client_key, ability_id, animation_index);
            cast_target_references(cs, client_key, definition->name, cs.last_confirm_target_actor, ability.targets);
        }
        const bool cast_visual_ready = !cs.last_confirm_cast_targeted
            || (!ability.targets.empty() && aoc::combat::body_montage_allowed(
                definition->name, cs.last_confirm_target_actor == character_actor(client_key)));
        cs.last_confirm_targets = ability.targets;
        cs.last_confirm_montage = false;
        // A pet's kit ability pressed from the Summoner's bar is the PET's
        // to play (`handle_pet_ability_use`, on the pet's own component):
        // a montage here put the Guardian's guard pose on the Summoner too
        // (Keith, Summoner pass round 24). The pet's montage is not the
        // Summoner's to play, so its item carries none.
        const bool pets_own = definition->name.rfind("Summoner_Pet_", 0) == 0;
        if (!instant && !pets_own && !volley && (!frozen_unit_target || !ability.targets.empty())
            && (self_cast || is_ground || !selects_enemy(cs) || !ability.targets.empty())) {
            // The step's own montage, which the trigger named. Every
            // combo swing and every second pose went out as step 0's:
            // the longbow's second and third shots are
            // `WeaponCombo_Longbow_02_Montage` and `_03+_Montage`, and
            // Bear Trap set down is `CM_M_ABLT_TripTrap_Montage`, not its
            // throw. A step with no montage of its own falls back to the
            // first (`CastSectionCatalog::montage`).
            if (cast_visual_ready) ability.montage = montage_reference(cs, addr, client_key,
                                                cast_sections().montage(definition->name,
                                                                        animation_index));
            cs.last_confirm_montage = !ability.montage.empty();
            // Two shapes were tried here and neither moved anything, so
            // neither is left in. `bBranchPredictedOnAutonomous` at 0
            // alone, and then the full jump `release_cast` sends -- a
            // montage, position 0, `may_jump` and the flag -- for the 45
            // ability records that are `bIsAOEClickedAbility` with no
            // anim branch. The premise was wrong either way: cast
            // sections come from the montage assets and list only the
            // montages that loop, so Tank_Wall's simply plays once and
            // has nothing to jump to (docs/open-defects.md).
        }
        // A use the server pressed (`!cast`) was never predicted, so
        // the item carries the whole animation, as retail's fishing
        // does: the step's montage and the flag 0 (net/server_cast.h).
        if (!instant && !pets_own && cast_visual_ready && aoc::net::CastCommand::made_by_server(cs.last_trigger_instance) &&
            cs.last_trigger_ability == ability_id)
            ability = aoc::net::ServerCasts::started(
                ability, montage_reference(cs, addr, client_key,
                                           cast_sections().montage(definition->name, animation_index)));
    }
    // A player bot has no client to confirm to (nothing streams to a bot,
    // `TestPlayerRelay::login`), so its own send always failed and returned
    // before the players watching it were told: they saw it stand still
    // while its blows landed (Player help round 2, "did not fight visual").
    // Its use goes to them alone, each with the montage exported to it
    // (`RemotePlayers::send_cast`), and is ended for them the same way
    // (`end_ability`).
    if (cs.bot) {
        cs.active_ability_items[ability_id] = cs.ability_item_id;
        if (const auto* cast = ability_catalog().find(ability_id))
            remote_players_.cast_started(clients_, cs.char_id, cast->name, animation_index, ability, aimed_actor(cs));
        return;
    }
    const uint32_t key = ++cs.ability_array_key;
    try {
        const auto block = emit::ActiveAbilityCodec::active_ability(
            ability_component_guid(client_key), key, cs.ability_item_id, ability);
        aoc::net::WireJournal::instance().record("confirm", block.data(), block.bit_pos());
        // The ability component hangs off the Pawn, so its blocks go on
        // the Pawn channel; the controller's channel would be refused.
        if (!send_reliable_blocks(cs, addr, client_key, kPawnChannel, block)) {
            spdlog::warn("[Combat] Confirmation for {} could not be sent", client_key);
            return;
        }
        cs.active_ability_items[ability_id] = cs.ability_item_id;
        cs.last_confirm_item = ability;   // a progress modifier sends it again (`modify_running_cast`)
        // Intercept194651 f175/f314 ends its predicted initial item with a
        // null montage, retaining its target, position0 and next counter.
        // The autonomous arrival has no owner jump (docs/tank-fixes.md).
        const auto* confirmed = ability_catalog().find(ability_id);
        if (!ability.branch_predicted || (confirmed && confirmed->name == "Tank_Intercept"
                && !ability.montage.empty()))
            cs.server_casts.remember(ability_id, cs.ability_item_id, ability);
        if (const auto* cast = ability_catalog().find(ability_id))
            remote_players_.cast_started(clients_, cs.char_id, cast->name, animation_index, ability, aimed_actor(cs));
        // With the montage, because it is the gate: null and the client
        // returns at the top of `ApplyReplicatedAbilityAnimationState`
        // and reads nothing else in the item. Three separate rounds of
        // this defect were spent not knowing whether one went out.
        spdlog::info("[Combat] Ability {:#x} confirmed to {} as instance {} (key {}), "
                     "cast bar {:.4f}s at rate {:.4f}, montage {}", ability_id, client_key,
                     cs.ability_item_id, key, ability.cast_duration, ability.play_rate,
                     ability.montage.object_id
                         ? fmt::format("{:#x}, {} target(s)", ability.montage.object_id,
                                       ability.targets.size())
                         : std::string("none"));
    } catch (const std::exception& ex) {
        spdlog::warn("[Combat] Confirmation for {} not built: {}", client_key, ex.what());
    }
}

