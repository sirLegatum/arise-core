#pragma once
// The buffs the client shows under the vitals (docs/abilities.md).
//
// `UAoCStatsComponent::CurrentEffects` is an `FEffectInstArray`, the fast
// array the HUD reads its effect icons from. It is field 11 of the stats
// component's class net cache -- the same counting that makes
// `StatRepInt32Owner` field 3, which this server already replicates live
// (protocol/emit/character_replication_codec.h).
//
// An item is an `FEffectInst`, and it stops at `SourceNode`. Everything after
// it is `CPF_RepSkip` and must not be written:
//
//     EffectId .. SourceNode        flags 0x10000000000014   replicated
//     LastTickTime, TickCount,
//     the five cached hit arrays,
//     AppliedStatMods, CrowdControlInstId,
//     ReactionInsts, EffectFragilityConditions,
//     bPrimed, bRemovePostPromotion,
//     bFXCulled, FX, bExpiredOnClient   flags 0x...80......  RepSkip
//
// This file used to claim the opposite -- "none of them is RepSkip" -- and
// wrote every one of them. The client said so in its own log, and then said
// what it does about it:
//
//     NetDeltaSerialize - Mismatch read. Property: CurrentEffects
//     ReceivedBunch: FieldCache->bIncompatible == true. Field: CurrentEffects
//
// After the first mismatch the field is marked incompatible for the rest of
// the connection and every later delta is dropped, which is why a mob's burn
// icon appeared once, never counted down, never went away, and came back on
// the body when it stood up.
//
// `0x80000000` is `CPF_RepSkip` (client type layout,
// pinned by tools/test_class_registration.py).
// `design generator members EffectInst`, which reads the
// client image on disk, not a running client, shows which members carry it:
//   - as it was before its CPF_RepSkip fix -- it tested bit 43,
//     CPF_Protected (Basic.hpp:1070) -- it printed every member with its
//     flags: the three `FFastArraySerializerItem` fields at
//     0x10000080400000, EffectId .. SourceNode at 0x10000000000014, and
//     every member of the RepSkip list above with 0x80000000 set. The
//     element rows of the arrays among them (HitInst, StatModInst,
//     ReactionInst, FragileEffectData) print without it: an array's inner
//     property does not carry the array's flags.
//   - fixed, it leaves the RepSkip members out: EffectId .. SourceNode,
//     then those element rows alone.
// So EffectId .. SourceNode is what replicates, and it is all
// `EffectInstanceCodec::write_item` writes.
#include "protocol/emit/bunch_writer.h"
#include "world/game_clock.h"
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <vector>

namespace aoc::protocol::emit {

// One entry of CurrentEffects: what the HUD needs to show a buff.
struct EffectInstance {
    int64_t instance_id = 0;          // EffectId, the server's own handle
    uint64_t record_id = 0;           // EffectGUID, the design record
    double start_time = 0;            // when it began, on the shared clock
    float duration = 0;               // how long it lasts, in seconds
    float tick_time = 0;
    int32_t stacks = 1;
    std::array<uint32_t, 4> instigator{}; // the caster's character GUID
    std::array<uint32_t, 4> source{};
    bool pvp_forced = false;
    int64_t source_node = 0;          // SourceNode: the node a node boon is from, 0 for any other effect
};

class EffectInstanceCodec {
public:
    // What an effect with no clock carries in its Duration. Not zero: across
    // 4324 items decoded out of the captures, 990 endless ones carry FLT_MAX
    // and not one carries 0.0 -- General_Sprint, Heartseeker_Tracker and
    // General_Rest among them, all three of them records that name a number
    // and go out without one (2026-09-23 structure audit).
    static constexpr float kEndless = std::numeric_limits<float>::max();
    static constexpr uint32_t kCurrentEffectsField = 11;
    // The stats component's class net cache: 13 replicated properties and 9
    // net functions, the bound the working stat array already uses.
    static constexpr uint32_t kFieldMax = 23;

    static BunchWriter current_effect(uint64_t component_guid, uint32_t array_key, uint32_t item_id,
                                      const EffectInstance& effect) {
        return current_effect_at(component_guid, 0, 0, array_key, item_id, effect);
    }

    // The same, on a component that is not the player's own.
    //
    // A player's stats component is reached with a bare object id, because a
    // player's components are stably named and a stably named reference
    // carries no server id and no randomizer. An NPC's is not: its actor was
    // opened dynamically and its stats component travels as the full owner
    // triple, exactly as `replicate_npc_health` already sends its health
    // (docs/character-guid-replication.md). Sending a mob's buff down the
    // player's addressing resolves to nothing on the client.
    static BunchWriter current_effect_at(uint64_t component_guid, uint32_t server_id,
                                         uint32_t randomizer, uint32_t array_key, uint32_t item_id,
                                         const EffectInstance& effect) {
        if (!component_guid || !array_key || array_key > 0x7fffffff || !item_id)
            throw std::invalid_argument("Invalid effect delta");
        if (!effect.record_id) throw std::invalid_argument("An effect needs its record");
        BunchWriter item;
        write_item(item, effect);
        return component(component_guid, server_id, randomizer, array_key, item_id, item, false);
    }

    // The effect ended: the same item, deleted.
    static BunchWriter effect_ended(uint64_t component_guid, uint32_t array_key, uint32_t item_id) {
        return effect_ended_at(component_guid, 0, 0, array_key, item_id);
    }

    static BunchWriter effect_ended_at(uint64_t component_guid, uint32_t server_id,
                                       uint32_t randomizer, uint32_t array_key, uint32_t item_id) {
        if (!component_guid || !array_key || !item_id) throw std::invalid_argument("Invalid effect delta");
        BunchWriter empty;
        return component(component_guid, server_id, randomizer, array_key, item_id, empty, true);
    }

    // Several changes in one delta, which is what retail sends and what the
    // two calls above cannot express between them. An effect that replaces
    // another -- a stack that restacks, a stealth that breaks and leaves its
    // Recent behind -- arrives as one delta that deletes and adds together:
    // on one array key, a 161-bit delete and a 770-bit add, which are this
    // same shape with both counts set (the rogue thump capture at t=0.803,
    // decoded in the 2026-09-23 structure audit).
    //
    // The deleted ids come first, then the changed items, and the client
    // applies them in that order.
    struct EffectChange {
        uint32_t item_id = 0;
        EffectInstance effect;
    };
    static BunchWriter effects_delta_at(uint64_t component_guid, uint32_t server_id, uint32_t randomizer,
                                        uint32_t array_key, const std::vector<uint32_t>& deleted,
                                        const std::vector<EffectChange>& changed) {
        if (!component_guid || !array_key || array_key > 0x7fffffff)
            throw std::invalid_argument("Invalid effect delta");
        if (deleted.empty() && changed.empty()) throw std::invalid_argument("An effect delta changes nothing");
        BunchWriter delta;
        delta.write_uint32(array_key);
        delta.write_uint32(array_key - 1);
        delta.write_uint32(static_cast<uint32_t>(deleted.size()));
        delta.write_uint32(static_cast<uint32_t>(changed.size()));
        for (const auto item_id : deleted) {
            if (!item_id) throw std::invalid_argument("Invalid effect delta");
            delta.write_uint32(item_id);
        }
        for (const auto& change : changed) {
            if (!change.item_id) throw std::invalid_argument("Invalid effect delta");
            if (!change.effect.record_id) throw std::invalid_argument("An effect needs its record");
            delta.write_uint32(change.item_id);
            write_item(delta, change.effect);
        }
        return wrap(component_guid, server_id, randomizer, delta);
    }

    // The client forms (float)(StartTime + Duration) and, on this server's
    // clock (about 9.8e6, where a float steps a whole second), that end
    // lands on a whole second -- sometimes early, so the countdown sat at
    // 1 s until the remove came. Moving StartTime later so the end IS a
    // whole second makes the cast exact and puts the end at or after the
    // real one, never before (playtest 2026-10-03, every timed buff).
    static double wire_start_time(double start, float duration) {
        if (!(duration > 0) || duration >= kEndless / 2) return start;
        return std::ceil(start + duration) - static_cast<double>(duration);
    }

    // One item, the way CurrentEffects' FastArray carries it. Public so that a
    // block that carries this field beside the stats component's others in one
    // stream writes the item itself (features/caravans/wire/
    // caravan_open_codec.cpp); the blocks above wrap one field each.
    static void write_item(BunchWriter& out, const EffectInstance& effect) {
        out.write_uint64(static_cast<uint64_t>(effect.instance_id)); // EffectId
        out.write_uint64(effect.record_id);                          // EffectGUID
        out.write_double(aoc::world::GameClock::to_client(wire_start_time(effect.start_time, effect.duration))); // StartTime
        out.write_float(effect.duration);                            // Duration
        out.write_float(effect.tick_time);                           // TickTime
        out.write_int32(effect.stacks);                              // CurrentStacks
        write_guid(out, effect.instigator);                          // InstigatorGuid
        write_guid(out, effect.source);                              // SourceGuid
        out.write_bit(effect.pvp_forced);                            // bPvPForceFlag
        out.write_uint64(static_cast<uint64_t>(effect.source_node)); // SourceNode
        // and nothing further: the rest of FEffectInst is RepSkip.
    }

private:
    static void write_guid(BunchWriter& out, const std::array<uint32_t, 4>& guid) {
        for (const auto part : guid) out.write_uint32(part);
    }
    static BunchWriter component(uint64_t component_guid, uint32_t server_id, uint32_t randomizer,
                                 uint32_t array_key, uint32_t item_id,
                                 const BunchWriter& item, bool deleted) {
        BunchWriter delta;
        delta.write_uint32(array_key);
        // The key this delta builds on: the one sent before it, never -1.
        //
        // -1 says "a complete state rather than a delta" and is the
        // safer-looking choice. It is also the one `ActiveAbilityCodec`
        // already learned not to make, in as many words: it is not what a
        // capture shows the client, and a receiver that cannot chain a delta
        // onto what it already holds is entitled to ignore it -- which is
        // what this client did. A mob's burn icon appeared once and then
        // never changed and never went away, because every update and every
        // deletion after the first was dropped on the floor.
        delta.write_uint32(array_key - 1);
        delta.write_uint32(deleted ? 1 : 0);   // deleted items
        delta.write_uint32(deleted ? 0 : 1);   // changed items
        delta.write_uint32(item_id);
        if (!deleted) delta.write_bit_range(item.data(), 0, item.bit_pos());
        return wrap(component_guid, server_id, randomizer, delta);
    }
    // The delta, in the block that carries it to the component.
    static BunchWriter wrap(uint64_t component_guid, uint32_t server_id, uint32_t randomizer,
                            const BunchWriter& delta) {
        BunchWriter fields;
        fields.write_serialize_int(kCurrentEffectsField, kFieldMax);
        fields.write_sip(1 + delta.bit_pos());
        fields.write_bit(0);                   // the legacy fast array path
        fields.write_bit_range(delta.data(), 0, delta.bit_pos());
        BunchWriter out;
        out.write_bit(0); out.write_bit(0);    // a custom delta on a subobject
        out.write_uint64(component_guid);
        out.write_uint32(server_id); out.write_uint32(randomizer);
        out.write_bit(1);                      // the component is stably named
        out.write_sip(fields.bit_pos());
        out.write_bit_range(fields.data(), 0, fields.bit_pos());
        return out;
    }
};
}
