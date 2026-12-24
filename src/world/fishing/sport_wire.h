#pragma once
// Sport fishing on the wire (docs/sport-fishing.md "The wire"): every message
// the minigame sends that no codec of this server already writes, and the
// fast-array items the existing codecs keep private, so a delta can carry the
// keys, base keys and lead bit retail does.
//
// Everything here is static and writes bits only -- no state, no I/O. Each
// writer is held bit for bit to a protocol observations by test_sport_fishing_wire
// (design generator, 111 fixtures of 18 captures, index.json
// says which packet each one is).
//
// The shapes, as the repo's codecs and these captures agree on them:
//
//   * a rep layout block on a sub-object  [1][0][128 ref][1 stably named][SIP n][stream]
//   * a fields block on a sub-object      [0][0][128 ref][1][SIP n] then per field
//                                         [SerializeInt(field, max)][SIP bits][bits]
//   * a fast-array delta in a field       [1 lead][u32 key][u32 base][u32 nDel][u32 nChg]
//                                         [nDel x u32 id][nChg x (u32 id + item)]
//   * an actor's own block                [1][1][SIP n][stream]
//   * a property stream                   [0 no checksum]([SIP handle][value])* [SIP 0]
//
// Retail's lead bit is 1 on every delta of every capture; its base key is the
// key it sent last on that field of that component, which jumps (key 14 on
// base 8, sf27) when several deltas folded into one. The existing codecs write
// `key - 1` and lead 0 (pawn) -- both accepted by the client -- so this file
// takes the key, the base and the lead from the caller.
#include "protocol/emit/ability_component_codec.h"
#include "protocol/emit/active_ability_codec.h"
#include "protocol/emit/actor_movement_codec.h"
#include "protocol/emit/alignment_codec.h"
#include "protocol/emit/bunch_writer.h"
#include "protocol/emit/cooldown_codec.h"
#include "protocol/emit/effect_instance_codec.h"
#include "protocol/emit/hit_confirmation_codec.h"
#include "protocol/emit/intrepid_netguid.h"
#include "protocol/emit/mob_loot_codec.h"
#include "protocol/emit/package_map_exporter.h"
#include "protocol/emit/rep_root_motion_codec.h"
#include "world/game_clock.h"

#include <array>
#include <cmath>
#include <cstdint>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace aoc::world::fishing {

using SportGuid = std::array<uint32_t, 4>;                        // an FGuid's words A..D
using SportNetRef = protocol::emit::FIntrepidNetworkGUID;         // object id, server id, randomizer

struct SportWire {
    using BunchWriter = protocol::emit::BunchWriter;

    // ---- property handles (retail's, read off the captures) ----------------
    // UPlayerInfo (the pawn's "BaseCharacterInfo"): SportFishingData's two
    // leaves and CurrentFishingGrounds.
    static constexpr uint32_t kHookedFish = 54, kIsSportFishing = 55, kCurrentFishingGrounds = 56;
    // UOwnerInfoComponent::NpcAttackers, a TArray<FGuid>: element i's leaves
    // are handles 4i+1 .. 4i+4.
    static constexpr uint32_t kNpcAttackers = 59;
    // UPlayerCombatInfo and UNPCCombatInfo share these four.
    static constexpr uint32_t kIsDead = 5, kActiveTargets = 7, kInCombat = 16, kNotTargetable = 18;
    // UNpcInfo: CharacterGuid A..D are 3..6, ServerId 12, bHideNameplate 15.
    static constexpr uint32_t kCharacterGuidA = 3, kNpcServerId = 12, kHideNameplate = 15;
    // ASportFish, the actor's own rep layout. 71..74 are SportFishInfo.Size,
    // .FishWeight, .FishLength and ActiveFisher -- the capture proves the
    // leaves; the SDK layout tool numbers 71/72 otherwise (it takes
    // FSportFishInfo as native).
    static constexpr uint32_t kAuthServerId = 1, kReplicatedMovement = 7, kRemoteRole = 8, kOwner = 15, kRole = 16,
                              kInstigator = 18, kController = 22, kServerTimestamp = 31, kMovementMode = 33,
                              kRootMotionAnimation = 40, kRootMotionActive = 41, kRootMotionPosition = 44,
                              kRootMotionLocation = 45, kRootMotionRotation = 46, kRootMotionVelocity = 51,
                              kFishSize = 71, kFishWeight = 72, kFishLength = 73, kActiveFisher = 74;
    // Fast arrays: the field numbers and each class net cache's bound.
    static constexpr uint32_t kStatsFieldMax = 23, kStatRepInt32EveryoneProxy = 6, kCurrentEffects = 11;
    static constexpr uint32_t kAbilityFieldMax = 31, kCooldowns = 3, kActiveAbilities = 4;
    // UActorTrackingComponent: 2 replicated properties ahead of ActorLocations
    // and one net function; SerializeInt(2, 4) is the two bits sf84 opens with.
    static constexpr uint32_t kTrackingFieldMax = 4, kActorLocations = 2;
    // AAoCPlayerController RPC (net/rpc/net_function_table.inc): BP_AddLocalizedCallout 117 + 2. The rod's
    // ClientUpdateItemDurability is protocol/emit/item_durability_codec.h's, as the AFK lane's and the boats'.
    static constexpr uint32_t kAddLocalizedCallout = 119;
    // ENetRole, EMovementMode.
    static constexpr uint8_t kRoleSimulatedProxy = 1, kRoleAuthority = 4;
    static constexpr uint8_t kMoveNone = 0, kMoveFalling = 3, kMoveSwimming = 4, kMoveCustom = 16;
    // The fish's components, relative to its actor (retail's layout in all
    // six opens: 648258 -> +2 its AI controller, never opened, +4 the
    // CollisionCylinder, +6 AlignmentComponent, +8 InteractInfo, +10
    // BaseCharacterInfo, +12 CombatInfo, +14 AbilityComponent, +16
    // StatsComponent). The corpse's loot sub-objects take +32 on.
    static constexpr uint64_t kFishController = 2, kFishCapsule = 4, kFishAlignment = 6, kFishInteractInfo = 8,
                              kFishNpcInfo = 10, kFishCombat = 12, kFishAbility = 14, kFishStats = 16,
                              kFishLoot = 32;
    static SportNetRef at(const SportNetRef& actor, uint64_t offset) {
        return {actor.ObjectId + offset, actor.ServerId, actor.Randomizer};
    }
    static protocol::emit::ObjectReference object(const SportNetRef& ref) {
        return {ref.ObjectId, ref.ServerId, ref.Randomizer};
    }

    static void append(BunchWriter& out, const BunchWriter& in) { out.write_bit_range(in.data(), 0, in.bit_pos()); }
    static void write_ref(BunchWriter& out, const SportNetRef& ref) {
        out.write_uint64(ref.ObjectId);
        out.write_uint32(ref.ServerId);
        out.write_uint32(ref.Randomizer);
    }
    static void write_guid(BunchWriter& out, const SportGuid& guid) {
        for (const auto word : guid) out.write_uint32(word);
    }

    // The quantized vector (FVector_NetQuantize10/100) and the short rotation (FRotator::SerializeCompressedShort)
    // every writer below uses are protocol/emit/rep_root_motion_codec.h's, which the sf21 and sf18 captures proved
    // here first: write_net_quantized_vector and write_short_rotation. A creature's RepRootMotion block is written
    // by the same two.

    // ---- property streams ----------------------------------------------------
    class Stream {
    public:
        Stream() { out_.write_bit(0); }  // no property checksum
        Stream& bit(uint32_t handle, bool value) { out_.write_sip(handle); out_.write_bit(value); return *this; }
        Stream& bits(uint32_t handle, uint64_t value, int width) {
            out_.write_sip(handle); out_.write_bits(value, width); return *this;
        }
        Stream& u8(uint32_t handle, uint8_t value) { return bits(handle, value, 8); }
        Stream& u32(uint32_t handle, uint32_t value) { return bits(handle, value, 32); }
        Stream& i32(uint32_t handle, int32_t value) { return bits(handle, static_cast<uint32_t>(value), 32); }
        Stream& f32(uint32_t handle, float value) { out_.write_sip(handle); out_.write_float(value); return *this; }
        Stream& ref(uint32_t handle, const SportNetRef& value) { out_.write_sip(handle); write_ref(out_, value); return *this; }
        // AActor::ReplicatedMovement at a Character's quantisation
        // (NpcEmitter::rep_movement's): location in hundredths, velocity in
        // whole cm/s, a byte of each angle.
        Stream& movement(const protocol::emit::ActorMovement& movement) {
            out_.write_sip(kReplicatedMovement);
            protocol::emit::ActorMovementCodec::write(out_, movement,
                                                      protocol::emit::MovementQuantization::character());
            return *this;
        }
        Stream& vector(uint32_t handle, double x, double y, double z, double scale) {
            out_.write_sip(handle); protocol::emit::write_net_quantized_vector(out_, x, y, z, scale); return *this;
        }
        Stream& rotator(uint32_t handle, double pitch, double yaw, double roll) {
            out_.write_sip(handle); protocol::emit::write_short_rotation(out_, pitch, yaw, roll); return *this;
        }
        // A TArray of object references: its count, then the elements
        // written (1-based handles), then the array's own end. Retail's
        // ActiveTargets counts two and writes the first alone.
        Stream& ref_array(uint32_t handle, uint16_t count, const std::vector<std::pair<uint32_t, SportNetRef>>& written) {
            out_.write_sip(handle);
            out_.write_uint16(count);
            for (const auto& [index, value] : written) {
                out_.write_sip(index + 1);
                write_ref(out_, value);
            }
            out_.write_sip(0);
            return *this;
        }
        // A TArray<FGuid>: element i's four words at handles 4i+1 .. 4i+4.
        Stream& guid_array(uint32_t handle, const std::vector<SportGuid>& guids) {
            out_.write_sip(handle);
            out_.write_uint16(static_cast<uint16_t>(guids.size()));
            for (size_t i = 0; i < guids.size(); ++i)
                for (uint32_t word = 0; word < 4; ++word) {
                    out_.write_sip(static_cast<uint32_t>(4 * i + word + 1));
                    out_.write_uint32(guids[i][word]);
                }
            out_.write_sip(0);
            return *this;
        }
        BunchWriter finish() const {
            BunchWriter out = out_;
            out.write_sip(0);
            return out;
        }

    private:
        BunchWriter out_;
    };

    // ---- blocks ------------------------------------------------------------
    static BunchWriter actor_block(const BunchWriter& stream) {
        BunchWriter out;
        out.write_bit(1);  // a rep layout stream
        out.write_bit(1);  // the channel's actor itself
        out.write_sip(stream.bit_pos());
        append(out, stream);
        return out;
    }
    static BunchWriter rep_block(const SportNetRef& component, const BunchWriter& stream) {
        return protocol::emit::write_subobject_rep_layout_block(component, stream);
    }
    static BunchWriter fields_block(const SportNetRef& component, const BunchWriter& fields) {
        BunchWriter out;
        out.write_bit(0);  // custom deltas
        out.write_bit(0);  // on a sub-object
        write_ref(out, component);
        out.write_bit(1);  // stably named
        out.write_sip(fields.bit_pos());
        append(out, fields);
        return out;
    }

    // ---- fast arrays ---------------------------------------------------------
    struct Delta {
        uint32_t key = 0;
        uint32_t base = 0;
        bool lead = true;
        std::vector<uint32_t> deleted;
        std::vector<std::pair<uint32_t, BunchWriter>> changed;  // item id, the item after it
    };
    static void append_field(BunchWriter& fields, uint32_t field, uint32_t field_max, const Delta& delta) {
        if (!delta.key || delta.key > 0x7fffffff) throw std::invalid_argument("A fast-array delta needs its key");
        if (delta.deleted.empty() && delta.changed.empty())
            throw std::invalid_argument("A fast-array delta changes something");
        BunchWriter body;
        body.write_bit(delta.lead);
        body.write_uint32(delta.key);
        body.write_uint32(delta.base);
        body.write_uint32(static_cast<uint32_t>(delta.deleted.size()));
        body.write_uint32(static_cast<uint32_t>(delta.changed.size()));
        for (const auto id : delta.deleted) body.write_uint32(id);
        for (const auto& [id, item] : delta.changed) {
            body.write_uint32(id);
            append(body, item);
        }
        fields.write_serialize_int(field, field_max);
        fields.write_sip(body.bit_pos());
        append(fields, body);
    }

    // FEffectInst, EffectId .. SourceNode (the rest is RepSkip;
    // protocol/emit/effect_instance_codec.h).
    static BunchWriter effect_item(const protocol::emit::EffectInstance& effect) {
        if (!effect.record_id) throw std::invalid_argument("An effect needs its record");
        BunchWriter out;
        out.write_uint64(static_cast<uint64_t>(effect.instance_id));
        out.write_uint64(effect.record_id);
        out.write_double(aoc::world::GameClock::to_client(effect.start_time));
        out.write_float(effect.duration);
        out.write_float(effect.tick_time);
        out.write_int32(effect.stacks);
        write_guid(out, effect.instigator);
        write_guid(out, effect.source);
        out.write_bit(effect.pvp_forced);
        out.write_uint64(0);  // SourceNode
        return out;
    }
    // FStatInt32InstRep: the record and the value's bits (a float stat
    // travels as its IEEE bits, protocol/wire/stat_int32_delta.h).
    static BunchWriter stat_item(uint64_t stat, float value) {
        BunchWriter out;
        out.write_uint64(stat);
        out.write_float(value);
        return out;
    }
    // FReplicatedAbilityInfo, leaf by leaf (ActiveAbilityCodec::write_item's,
    // which is private there).
    static BunchWriter ability_item(const protocol::emit::ActiveAbility& ability) {
        if (!ability.ability_id) throw std::invalid_argument("An active ability needs a record");
        BunchWriter out;
        out.write_uint64(ability.ability_id);
        out.write_uint64(static_cast<uint64_t>(ability.server_instance_id));
        out.write_uint16(static_cast<uint16_t>(ability.targets.size()));
        for (const auto& target : ability.targets) write_object(out, target);
        out.write_uint16(ability.has_placement ? 1 : 0);
        if (ability.has_placement) {
            for (int axis = 0; axis < 3; ++axis) out.write_double(0.0);
            out.write_double(ability.place_x);
            out.write_double(ability.place_y);
            out.write_double(ability.place_z);
            for (int axis = 0; axis < 3; ++axis) out.write_double(1.0);
        }
        out.write_bit(ability.pvp_forced);
        out.write_int32(0);
        out.write_float(0.0f);
        out.write_float(ability.cast_duration);
        out.write_bit(ability.branch_predicted);
        out.write_fname_string(ability.montage_group);
        write_object(out, ability.montage);
        out.write_float(ability.play_rate);
        out.write_float(ability.montage_position);
        out.write_bit(ability.may_jump);
        out.write_int32(ability.animation_counter);
        out.write_uint16(ability.mesh_yaw);
        write_object(out, ability.instigator);
        return out;
    }
    // FAbilityCooldown (CooldownCodec's item, without its id).
    static BunchWriter cooldown_item(const protocol::emit::AbilityCooldown& cooldown) {
        BunchWriter out;
        out.write_uint64(cooldown.ability_id);
        out.write_bit(cooldown.triggered);
        out.write_float(cooldown.seconds);
        out.write_double(aoc::world::GameClock::to_client(cooldown.started));
        out.write_double(aoc::world::GameClock::to_client(cooldown.ends));
        out.write_int32(cooldown.charges);
        return out;
    }

    // One fishing ground on the pawn's ActorTrackingComponent (sf84, sf86):
    // FActorLocationInfo with the fishing-ground map visuals (variant 3).
    struct TrackedGround {
        SportGuid tracking_guid{};
        double x = 0, y = 0, z = 0;
        uint8_t variant = 3;                         // FishingGroundMapVisuals
        uint64_t map_icon = 0x5429e8f9e8850012ULL;   // MapIconVisual_FishingGrounds
        uint64_t map_icon_type = 0x34663598b474d0fcULL;
        double chum_expiration = 0;                  // synchronized clock (Unix) seconds; in the past: not chummed
    };
    static BunchWriter tracking_item(const TrackedGround& ground) {
        BunchWriter out;
        write_guid(out, ground.tracking_guid);
        out.write_double(ground.x);
        out.write_double(ground.y);
        out.write_double(ground.z);
        out.write_uint8(ground.variant);
        out.write_uint64(ground.map_icon);
        out.write_uint64(ground.map_icon_type);
        out.write_double(aoc::world::GameClock::to_client(ground.chum_expiration));
        return out;
    }

    // One ship on the pawn's ActorTrackingComponent (summoning_corsair_ship_in_dock.pcap pkt2675,
    // corsair_ship_movement.pcap pkt205/7870, corsair_docking.pcap pkt1002): FActorLocation::NetSerialize
    // with FTrackingPropertyBag_ShipMapVisuals::Serialize (variant 2).
    static constexpr uint8_t kVariantShip = 2;
    static constexpr uint64_t kShipMapIcon = 0x5429e8f64df70000ULL;       // MapIconVisual_Ship
    static constexpr uint64_t kShipMapIconType = 0x34663598b474d0fcULL;   // MapIconVisual
    struct TrackedShip {
        SportGuid tracking_guid{};                   // ActiveBoat::character_guid (128 bits)
        double x = 0, y = 0, z = 0;                  // world location in cm (192 bits)
        uint8_t variant = kVariantShip;              // ShipMapVisuals (8 bits)
        uint64_t map_icon = kShipMapIcon;            // MapIconVisual_Ship (64 bits)
        uint64_t map_icon_type = kShipMapIconType;   // MapIconVisual type ID (64 bits)
        float yaw_deg = 0.0f;                        // ship heading in degrees (32 bits)
        std::string owner_name;                      // raw owner character name (e.g. "Chadnar")
        float max_health = 0.0f;                     // ActiveBoat::hull_max (32 bits)
    };
    static BunchWriter tracking_item(const TrackedShip& ship) {
        BunchWriter out;
        write_guid(out, ship.tracking_guid);
        out.write_double(ship.x);
        out.write_double(ship.y);
        out.write_double(ship.z);
        out.write_uint8(ship.variant);
        out.write_uint64(ship.map_icon);
        out.write_uint64(ship.map_icon_type);
        out.write_float(ship.yaw_deg);
        if (ship.owner_name.empty()) out.write_uint32(0);
        else out.write_fstring_ansi(ship.owner_name);
        out.write_float(ship.max_health);
        return out;
    }

    // ---- the player --------------------------------------------------------
    static BunchWriter player_info_sport_fishing(bool on) { return Stream().bit(kIsSportFishing, on).finish(); }
    static BunchWriter player_info_hooked_fish(const SportNetRef& fish) { return Stream().ref(kHookedFish, fish).finish(); }
    // Both at once, as the catch and the escape send them (sf45's first 154 bits).
    static BunchWriter player_info_sport_fishing_over() {
        return Stream().ref(kHookedFish, SportNetRef{}).bit(kIsSportFishing, false).finish();
    }
    // CurrentFishingGrounds = [] (sf66): retail sent it when the ground the
    // player stood in went away (its actor's channel closed in the same packet).
    static BunchWriter player_info_fishing_grounds_empty() {
        return Stream().ref_array(kCurrentFishingGrounds, 0, {}).finish();
    }
    // CurrentFishingGrounds naming the ground actors the player stands in.
    // The client's IsWithinFishingGround (the chum's requirement) and
    // IsWithinActiveFishingGround (the chum's and the cast's) read nothing
    // else: CL439850 protocol-ref walks UPlayerInfo +0x548 and asks each
    // TWeakObjectPtr<AFishingGround> IsValid; protocol-ref also wants the
    // ground's bIsChummed (+0x420). So each element must be a ground actor
    // open on that client (ground_open_payload). Empty, it is sf66.
    static BunchWriter player_info_fishing_grounds(const std::vector<SportNetRef>& grounds) {
        if (grounds.size() > 0xffff) throw std::invalid_argument("CurrentFishingGrounds counts in 16 bits");
        std::vector<std::pair<uint32_t, SportNetRef>> written;
        for (size_t i = 0; i < grounds.size(); ++i) written.emplace_back(static_cast<uint32_t>(i), grounds[i]);
        return Stream().ref_array(kCurrentFishingGrounds, static_cast<uint16_t>(grounds.size()), written).finish();
    }

    // ---- the fishing ground actor (AFishingGround) ----------------------------
    // Retail's grounds are population actors (FishingGrounds_DeepSea_Medium ->
    // BP_FishingGroundMed_C, FishingGrounds_FreshWater_Medium ->
    // BP_FishingGroundFreshwaterMed_C; design/population-assets.json) open on
    // the client: the critical-catch capture closes one (ch 5, opened before
    // the capture began) in the very packet that sets CurrentFishingGrounds
    // to [] (pkt6533). No capture holds an open, so the shape here is a plain
    // actor's (the commission board's and the stations', bit for bit retail's
    // there) with AFishingGround's two properties at the handles
    // design generator derives from the client's registration
    // records -- TrackingGuid 19 (an FGuid, four words, 19-22) and bIsChummed
    // 23, as it derives the board's BoardGuid 19 and CommissionBoardId 23 that
    // retail's boards carry. INFERRED: config/sport-fishing.json ground_actors.
    static constexpr uint32_t kGroundTrackingGuid = 19, kGroundIsChummed = 23;
    struct GroundOpen {
        SportNetRef actor;                  // dynamic (even object id)
        uint64_t class_guid = 0, package_guid = 0;
        std::string cdo, package;           // "Default__BP_FishingGroundMed_C", "/Game/Blueprints/BP_FishingGroundMed"
        uint64_t level_guid = 16442478405498561049ULL;  // PersistentLevel, as the world bootstrap names it
        double x = 0, y = 0, z = 0;
        double yaw = 0;                     // a ground's is 0; a test places a retail board's
        SportGuid tracking_guid{};          // the radar item's TrackingGuid
        bool chummed = false;               // bIsChummed
    };
    // The actor's own stream: AuthServerIDReplicated 0, bReplicateMovement,
    // ReplicatedMovement at a plain actor's whole centimetres (no trailing
    // acceleration bit), the role pair, then TrackingGuid and bIsChummed.
    static BunchWriter ground_actor_stream(const GroundOpen& ground) {
        for (const double v : {ground.x, ground.y, ground.z, ground.yaw})
            if (!std::isfinite(v) || std::abs(v) > 10000000.0)
                throw std::invalid_argument("A fishing ground stands inside the world");
        BunchWriter out;
        out.write_bit(0);                   // no checksum
        out.write_sip(1);
        out.write_uint32(0);                // AuthServerIDReplicated
        out.write_sip(2);
        out.write_bit(1);                   // bReplicateMovement
        out.write_sip(protocol::emit::ActorMovementCodec::kReplicatedMovement);
        protocol::emit::ActorMovement movement;
        movement.x = ground.x;
        movement.y = ground.y;
        movement.z = ground.z;
        movement.yaw = ground.yaw;
        protocol::emit::MovementQuantization quantization;   // whole centimetres, a plain actor's
        quantization.acceleration_bit = false;
        protocol::emit::ActorMovementCodec::write(out, movement, quantization);
        out.write_sip(16);                  // the role pair every plain actor sends (docs/embersprings.md)
        out.write_bits(2, 3);
        out.write_bits(0x840, 12);
        for (uint32_t i = 0; i < 4; ++i) {
            out.write_sip(kGroundTrackingGuid + i);
            out.write_uint32(ground.tracking_guid[i]);
        }
        out.write_sip(kGroundIsChummed);
        out.write_bit(ground.chummed);
        out.write_sip(0);
        return out;
    }
    // bIsChummed changed (OnRep_IsChummed: the chummed water's effect).
    static BunchWriter ground_chummed(bool chummed) { return Stream().bit(kGroundIsChummed, chummed).finish(); }
    // The whole open, exports first (the class default and its package, path
    // and a zero checksum -- the client checks only a stored non-zero one);
    // returns where the exports end (the partial chain's split).
    static size_t ground_open_payload(const GroundOpen& ground, BunchWriter& out) {
        namespace emit = protocol::emit;
        if (!ground.actor.ObjectId || (ground.actor.ObjectId & 1))
            throw std::invalid_argument("A fishing ground needs a dynamic (even, non-zero) actor NetGUID");
        if (!ground.class_guid || !ground.package_guid || ground.cdo.empty() || ground.package.empty())
            throw std::invalid_argument("A fishing ground needs its class");
        const size_t start = out.bit_pos();
        std::vector<emit::ExportEntry> exports;
        emit::ExportEntry cdo;
        cdo.guid.ObjectId = ground.class_guid;
        cdo.has_path = true;
        cdo.has_checksum = true;
        cdo.path = ground.cdo;
        cdo.checksum = 0;
        auto package = std::make_unique<emit::ExportEntry>();
        package->guid.ObjectId = ground.package_guid;
        package->has_path = true;
        package->has_checksum = true;
        package->path = ground.package;
        package->checksum = 0;
        cdo.outer = std::move(package);
        exports.push_back(std::move(cdo));
        emit::PackageMapExporter::write_export_section(out, exports);
        const size_t exports_end = out.bit_pos() - start;
        write_ref(out, ground.actor);
        write_ref(out, SportNetRef{ground.class_guid, 0, 0});
        write_ref(out, SportNetRef{ground.level_guid, 0, 0});
        write_spawn_transform(out, ground.x, ground.y, ground.z, ground.yaw);
        append(out, actor_block(ground_actor_stream(ground)));
        return exports_end;
    }
    static BunchWriter owner_info_npc_attackers(const std::vector<SportGuid>& attackers) {
        return Stream().guid_array(kNpcAttackers, attackers).finish();
    }
    // ActiveTargets, as retail writes it for the player and the fish: two
    // slots counted, the first written (sf13, sf51, sf07d, sf48c).
    static BunchWriter active_target(const SportNetRef& target) {
        return Stream().ref_array(kActiveTargets, 2, {{0, target}}).finish();
    }
    static BunchWriter combat_flag(uint32_t handle, bool value) { return Stream().bit(handle, value).finish(); }

    // BP_AddLocalizedCallout (119): TableId, Key, Category, CalloutType, no
    // Emblems, no ToastRecordId, PointSize (sf14, sf42, sf60, sf70, sf97, sf98).
    static BunchWriter localized_callout(const std::string& table, const std::string& key, uint8_t category,
                                         uint8_t type, uint8_t point_size = 32) {
        if (table.empty() || key.empty()) throw std::invalid_argument("A localized callout names its table and key");
        if (type > 31) throw std::invalid_argument("ECalloutType is five bits");
        BunchWriter out;
        out.write_bit(1); out.write_fstring_ansi(table);
        out.write_bit(1); out.write_fstring_ansi(key);
        out.write_bit(1); out.write_uint8(category);
        out.write_bit(1); out.write_bits(type, 5);
        out.write_bit(0);  // Emblems
        out.write_bit(0);  // ToastRecordId
        out.write_bit(1); out.write_uint8(point_size);
        return out;
    }

    // ---- the fish ----------------------------------------------------------
    // The actor's stream in its open (sf07a, sf99a-e).
    struct FishActorOpen {
        SportNetRef actor;                    // the fish; Owner and Controller are actor+2
        protocol::emit::ActorMovement movement;
        std::optional<float> server_timestamp;  // h31, on some retail opens
        uint8_t size = 1;                // ESportFishSize: 1 small, 2 medium, 3 large
        float weight = 0, length = 0;    // SportFishInfo's own (not the crate's)
        SportNetRef fisher;                   // ActiveFisher: the player's pawn
    };
    static BunchWriter fish_open_stream(const FishActorOpen& open) {
        Stream stream;
        stream.u32(kAuthServerId, 0)
              .movement(open.movement)
              .bits(kRemoteRole, kRoleSimulatedProxy, 3)
              .ref(kOwner, at(open.actor, kFishController))
              .bits(kRole, kRoleAuthority, 3)
              .ref(kInstigator, open.actor)
              .ref(kController, at(open.actor, kFishController));
        if (open.server_timestamp) stream.f32(kServerTimestamp, *open.server_timestamp);
        stream.u8(kMovementMode, kMoveSwimming)
              .bits(kFishSize, open.size, 3)
              .f32(kFishWeight, open.weight)
              .f32(kFishLength, open.length)
              .ref(kActiveFisher, open.fisher);
        return stream.finish();
    }
    // ReplicatedMovement and the server's timestamp, and the movement mode
    // when it changes (sf17, sf32, sf35; sf48a and sf62 with h33).
    static BunchWriter fish_movement(const protocol::emit::ActorMovement& movement, float timestamp,
                                     std::optional<uint8_t> mode = std::nullopt) {
        Stream stream;
        stream.movement(movement).f32(kServerTimestamp, timestamp);
        if (mode) stream.u8(kMovementMode, *mode);
        return stream.finish();
    }
    // A problem's montage starting (sf18): RepRootMotion's Animation, its
    // bIsActive the first time only, Location and Rotation.
    static BunchWriter fish_root_motion_start(const SportNetRef& montage, bool first, double x, double y, double z,
                                              double yaw) {
        Stream stream;
        stream.ref(kRootMotionAnimation, montage);
        if (first) stream.bit(kRootMotionActive, true);
        stream.vector(kRootMotionLocation, x, y, z, 100.0).rotator(kRootMotionRotation, 0, yaw, 0);
        return stream.finish();
    }
    // One root-motion step (sf21): ReplicatedMovement, the timestamp, the
    // montage position, Location, Rotation, LinearVelocity.
    struct RootMotionStep {
        protocol::emit::ActorMovement movement;  // h7
        float timestamp = 0;                     // h31
        std::optional<SportNetRef> montage;           // h40, when the montage changed (sf29)
        float position = 0;                      // h44, montage seconds
        std::optional<double> rotation_yaw;      // h46, when sent
        double vx = 0, vy = 0, vz = 0;           // h51, cm/s, FVector_NetQuantize10
    };
    static BunchWriter fish_root_motion_step(const RootMotionStep& step) {
        Stream stream;
        stream.movement(step.movement).f32(kServerTimestamp, step.timestamp);
        if (step.montage) stream.ref(kRootMotionAnimation, *step.montage);
        stream.f32(kRootMotionPosition, step.position)
              .vector(kRootMotionLocation, step.movement.x, step.movement.y, step.movement.z, 100.0);
        if (step.rotation_yaw) stream.rotator(kRootMotionRotation, 0, *step.rotation_yaw, 0);
        stream.vector(kRootMotionVelocity, step.vx, step.vy, step.vz, 10.0);
        return stream.finish();
    }

    // UNpcInfo in the open: the fish's CharacterGuid and the server's id, no
    // name and no level (sf07c).
    static BunchWriter fish_npc_info(const SportGuid& character, int32_t server_id) {
        Stream stream;
        for (uint32_t word = 0; word < 4; ++word)
            stream.u32(kCharacterGuidA + word, character[word]);
        return stream.i32(kNpcServerId, server_id).finish();
    }
    // UNPCCombatInfo in the open (sf07d): alive, the fisher targeted, in combat.
    static BunchWriter fish_open_combat(const SportNetRef& fisher) {
        return Stream().bit(kIsDead, false).ref_array(kActiveTargets, 2, {{0, fisher}}).bit(kInCombat, true).finish();
    }
    // ... and at its death (sf48c): nobody targeted, out of combat.
    static BunchWriter fish_corpse_combat() {
        return Stream().ref_array(kActiveTargets, 2, {{0, SportNetRef{}}}).bit(kInCombat, false).finish();
    }

    // The stats component's fields block: StatRepInt32EveryoneProxy and
    // CurrentEffects, either or both (sf07f, sf20, sf27, sf31, sf41, sf63 ...).
    static BunchWriter stats_fields(const Delta* stats, const Delta* effects) {
        BunchWriter fields;
        if (stats) append_field(fields, kStatRepInt32EveryoneProxy, kStatsFieldMax, *stats);
        if (effects) append_field(fields, kCurrentEffects, kStatsFieldMax, *effects);
        return fields;
    }
    static BunchWriter ability_fields(const Delta* cooldowns, const Delta* abilities) {
        BunchWriter fields;
        if (cooldowns) append_field(fields, kCooldowns, kAbilityFieldMax, *cooldowns);
        if (abilities) append_field(fields, kActiveAbilities, kAbilityFieldMax, *abilities);
        return fields;
    }
    static BunchWriter tracking_fields(const Delta& delta) {
        BunchWriter fields;
        append_field(fields, kActorLocations, kTrackingFieldMax, delta);
        return fields;
    }

    // ---- the open --------------------------------------------------------------
    // Everything the fish's ActorOpen carries (sf07_s2c_fish_open_bunch_*):
    // the class default and its package (unless the client has them), the
    // five components, SerializeNewActor, the actor's stream and five blocks.
    struct FishOpen {
        FishActorOpen actor;
        // The class: its default object under its package, both static, both
        // flagged has-path + has-checksum (5), the class's checksum and the
        // package's zero.
        bool export_class = true;
        uint64_t class_guid = 0, package_guid = 0;
        std::string cdo, package;           // "Default__SportFish_Sailfish_C", "/Game/.../SportFish_Sailfish"
        uint32_t class_checksum = 0x993c62b4u;
        uint64_t level_guid = 16442478405498561049ULL;  // PersistentLevel, as the world bootstrap names it
        double spawn_yaw = 0;               // SerializeNewActor's yaw (short); h7 carries it as a byte
        // AlignmentComponent: Instigator {the fish}, SportFish {the fisher}.
        std::vector<protocol::emit::Alignment> alignments;
        SportGuid character{};                   // UNpcInfo CharacterGuid
        int32_t server_id = 0;              // UNpcInfo ServerId
        std::vector<uint64_t> abilities;    // the fish's ReplicatedRecordsToLoad
        Delta stats;                        // StatRepInt32EveryoneProxy: MaxHealth, Health, GravityScale
        Delta effects;                      // CurrentEffects: (Lawless_Buff,) FISH_BrinyBattle
    };
    // The component exports' checksums, retail's (they only have to match
    // when stored non-zero, client_routine.txt:453; these are the client's own).
    static constexpr uint32_t kAlignmentChecksum = 0x3fbd829cu, kNpcInfoChecksum = 0xcc5f18a9u,
                              kCombatChecksum = 0x38e78c41u, kAbilityChecksum = 0x9e63ae5cu,
                              kStatsChecksum = 0xf04938d2u, kInteractInfoChecksum = 0xe2e9ad91u;
    // SerializeNewActor's transform: location in tenths at the narrowest
    // width of at least 24 bits (NpcEmitter's rule; the fish's 26), the
    // rotation's three short axes, no scale, no velocity.
    static void write_spawn_transform(BunchWriter& out, double x, double y, double z, double yaw) {
        out.write_bit(1);  // bSerializeLocation
        out.write_bit(1);  // quantized
        const int64_t values[3] = {std::llround(x * 10.0), std::llround(y * 10.0), std::llround(z * 10.0)};
        int width = 24;
        for (const auto value : values)
            while (value < -(int64_t(1) << (width - 1)) || value >= (int64_t(1) << (width - 1))) ++width;
        out.write_bits(static_cast<uint64_t>(width) | 0x40u, 7);
        const uint64_t mask = (uint64_t(1) << width) - 1;
        for (const auto value : values) out.write_bits(static_cast<uint64_t>(value) & mask, width);
        out.write_bit(1);  // bSerializeRotation
        protocol::emit::write_short_rotation(out, 0, yaw, 0);
        out.write_bit(0);  // bSerializeScale
        out.write_bit(0);  // bSerializeVelocity
    }
    // The whole payload, exports first; returns where the exports end (the
    // partial chain's split).
    static size_t fish_open_payload(const FishOpen& open, BunchWriter& out) {
        namespace emit = protocol::emit;
        const auto& actor = open.actor.actor;
        if (!actor.ObjectId || !open.class_guid) throw std::invalid_argument("A fish open needs its actor and class");
        const size_t start = out.bit_pos();
        std::vector<emit::ExportEntry> exports;
        if (open.export_class) {
            emit::ExportEntry cdo;
            cdo.guid.ObjectId = open.class_guid;
            cdo.has_path = true;
            cdo.has_checksum = true;
            cdo.path = open.cdo;
            cdo.checksum = open.class_checksum;
            auto package = std::make_unique<emit::ExportEntry>();
            package->guid.ObjectId = open.package_guid;
            package->has_path = true;
            package->has_checksum = true;
            package->path = open.package;
            package->checksum = 0;
            cdo.outer = std::move(package);
            exports.push_back(std::move(cdo));
        }
        exports.push_back(protocol::emit::ExportEntry::subobject(at(actor, kFishAlignment), actor, "AlignmentComponent", kAlignmentChecksum));
        exports.push_back(protocol::emit::ExportEntry::subobject(at(actor, kFishNpcInfo), actor, "BaseCharacterInfo", kNpcInfoChecksum));
        exports.push_back(protocol::emit::ExportEntry::subobject(at(actor, kFishCombat), actor, "CombatInfo", kCombatChecksum));
        exports.push_back(protocol::emit::ExportEntry::subobject(at(actor, kFishAbility), actor, "AbilityComponent", kAbilityChecksum));
        exports.push_back(protocol::emit::ExportEntry::subobject(at(actor, kFishStats), actor, "StatsComponent", kStatsChecksum));
        emit::PackageMapExporter::write_export_section(out, exports);
        const size_t exports_end = out.bit_pos() - start;
        write_ref(out, actor);
        write_ref(out, SportNetRef{open.class_guid, 0, 0});
        write_ref(out, SportNetRef{open.level_guid, 0, 0});
        write_spawn_transform(out, open.actor.movement.x, open.actor.movement.y, open.actor.movement.z,
                              open.spawn_yaw);
        append(out, actor_block(fish_open_stream(open.actor)));
        append(out, rep_block(at(actor, kFishAlignment), emit::AlignmentCodec::alignments_properties(open.alignments)));
        append(out, rep_block(at(actor, kFishNpcInfo), fish_npc_info(open.character, open.server_id)));
        append(out, rep_block(at(actor, kFishCombat), fish_open_combat(open.actor.fisher)));
        append(out, rep_block(at(actor, kFishAbility), emit::AbilityComponentCodec::records_to_load_properties(open.abilities)));
        append(out, fields_block(at(actor, kFishStats), stats_fields(&open.stats, &open.effects)));
        return exports_end;
    }

    // ---- the corpse ------------------------------------------------------------
    // The fish's death bunch with its loot (sf48_s2c_fish_corpse_bunch_sailfish):
    // InteractInfo -- never exported in the open -- and the loot classes
    // first, then the actor's last movement with MovementMode 0, InteractInfo
    // naming the loot, CombatInfo letting go, and the three loot sub-objects
    // (MobLootCodec's). `loot_classes`: export LootComponent and
    // ItemStorageComponent (and the InteractableComponent class when
    // `interactable_class`) -- once per connection, as the mob corpses do.
    static size_t fish_corpse_payload(const SportNetRef& actor, const protocol::emit::MobLootCodec::Corpse& corpse,
                                      const protocol::emit::ActorMovement& movement, float timestamp,
                                      bool loot_classes, bool interactable_class, BunchWriter& out) {
        namespace emit = protocol::emit;
        const size_t start = out.bit_pos();
        std::vector<emit::ExportEntry> exports;
        exports.push_back(protocol::emit::ExportEntry::subobject(at(actor, kFishInteractInfo), actor, "InteractInfo", kInteractInfoChecksum));
        if (loot_classes)
            for (auto& entry : emit::MobLootCodec::class_exports(interactable_class)) exports.push_back(std::move(entry));
        emit::PackageMapExporter::write_export_section(out, exports);
        const size_t exports_end = out.bit_pos() - start;
        append(out, actor_block(fish_movement(movement, timestamp, kMoveNone)));
        append(out, emit::MobLootCodec::secondary_info(corpse.interact_info, corpse.guids));
        append(out, rep_block(at(actor, kFishCombat), fish_corpse_combat()));
        append(out, emit::MobLootCodec::loot_component(corpse.guids, corpse.owner, corpse.top_rarity,
                                                       corpse.has_equipment, corpse.public_loot));
        append(out, emit::MobLootCodec::loot_container(corpse.guids));
        append(out, emit::MobLootCodec::interactable(corpse.guids, corpse.killer, corpse.public_loot));
        return exports_end;
    }

    // ---- hit confirmations (171) ----------------------------------------------
    // A counter's tick on the fish (sf26, sf37, sf38, sf39): the main hit --
    // on the fish, with its stat mod when it moves Health -- then the
    // recursive *_Player hit, sourced at the fish and landing on the player.
    // A wrong counter's tick sends the second alone (sf36). The instance ids
    // are the caller's (unique per hit).
    struct CounterTick {
        uint64_t source_type = 0x198cb7f1dd552cb7ULL;  // an ability's design type
        uint64_t counter = 0;                           // the FISHING_PLAYER_* ability
        SportNetRef pawn, fish, fish_capsule, pawn_capsule;
        std::array<double, 3> fish_at{}, player_at{};
        // The main hit; unset for a failed tick.
        struct Main {
            uint64_t instance = 0, hit = 0;
            std::optional<protocol::emit::HitStatMod> damage;
            uint8_t flags = 0;
        };
        std::optional<Main> main;
        uint64_t player_instance = 0, player_hit = 0;   // FISH_Hit_Problem(Solved|Failed)_Player
        // The impact normals. Unset, each is the unit vector from its target
        // towards the other party; retail's are that, measured a frame apart
        // (sf26's two are not each other's negation, sf38's are).
        std::optional<std::array<double, 3>> main_normal, player_normal;
    };
    static std::array<double, 3> unit(const std::array<double, 3>& from, const std::array<double, 3>& to) {
        const double dx = to[0] - from[0], dy = to[1] - from[1], dz = to[2] - from[2];
        const double length = std::sqrt(dx * dx + dy * dy + dz * dz);
        if (!(length > 0)) return {0, 0, 1};
        return {dx / length, dy / length, dz / length};
    }
    static std::vector<protocol::emit::HitInstance> counter_hits(const CounterTick& tick) {
        namespace emit = protocol::emit;
        std::vector<emit::HitInstance> hits;
        if (tick.main) {
            emit::HitInstance hit;
            hit.instance = tick.main->instance;
            hit.hit_record = tick.main->hit;
            hit.source_type = tick.source_type;
            hit.source_record = tick.counter;
            hit.instigator = tick.pawn;
            hit.source = tick.pawn;
            hit.target.component = tick.fish;
            hit.target.x_cm = tick.fish_at[0];
            hit.target.y_cm = tick.fish_at[1];
            hit.target.z_cm = tick.fish_at[2];
            hit.target.normal = tick.main_normal ? *tick.main_normal : unit(tick.fish_at, tick.player_at);
            if (tick.main->damage) hit.target.stat_mods.push_back(*tick.main->damage);
            hit.target.flags = tick.main->flags;
            hit.unnamed_first = true;
            hit.unnamed_second = false;
            hits.push_back(std::move(hit));
        }
        emit::HitInstance player;
        player.instance = tick.player_instance;
        player.hit_record = tick.player_hit;
        player.source_type = tick.source_type;
        player.source_record = tick.counter;
        player.instigator = tick.pawn;
        player.source = tick.fish;
        player.target.component = tick.pawn;
        player.target.x_cm = tick.player_at[0];
        player.target.y_cm = tick.player_at[1];
        player.target.z_cm = tick.player_at[2];
        player.target.normal = tick.player_normal ? *tick.player_normal : unit(tick.player_at, tick.fish_at);
        player.unnamed_first = false;
        player.unnamed_second = false;
        hits.push_back(std::move(player));
        return hits;
    }

private:
    static void write_object(BunchWriter& out, const protocol::emit::ObjectReference& reference) {
        out.write_uint64(reference.object_id);
        out.write_uint32(reference.server_id);
        out.write_uint32(reference.randomizer);
    }
};

}  // namespace aoc::world::fishing
