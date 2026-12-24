#pragma once
// ============================================================================
//  protocol/emit/quest_codec.h
//
//  A player's quests on the wire: the controller's QuestConsumerComponent
//  (docs/crafting.md C5b, section 5.4; the boards verifier's decoder,
//  design generator and v20_fixtures.py).
//
//  The component is a stably named sub-object of the controller -- retail's
//  export name is QuestConsumerComponent, XPTracker + 6 -- with no rep
//  layout: a block is [0][0][its GUID][1 stably named][SIP bits] and then
//  custom-delta fields, each [SerializeInt field, max 16][SIP bits][payload]:
//
//    2  ReplicatedQuestCache   FastArray of FNarrativeQuestInstance
//    3  ObjectiveMarkerCache   FastArray of an objective's map markers: [FGuid
//                              ContextGuid][i64 ObjectiveId][FGuid
//                              RequesterContextGuid = the objective's
//                              InstanceGuid][u16 n][n x the marker cluster
//                              below] -- the circle the world map draws
//                              (rottenrogues pkt202, the Emberspring revive's
//                              pkt476, unstuck pkt3152; docs/crafting.md C5c)
//    4  RepQuestVariables      FastArray of FFMapFGuidFHashedVariable: a
//                              quest's variables, keyed by its InstanceGuid
//    5  QuestGiverInfos        FastArray of FFDesignDataObjectIdFQuestGiverInfo-
//                              MapElement: the marker over a quest giver's
//                              head and on the map (below; the Emberspring
//                              revive's pkt476 and pkt1105)
//
//  An accept's block carries them in that order, 2, 3, 4 (pkt202); field 3
//  keeps its own array keys. The client draws a field-3 item on the
//  objective whose record and InstanceGuid it names while that objective is
//  Active (exe protocol-ref).
//
//  A FastArray delta is [1][u32 ArrayReplicationKey][i32 BaseReplicationKey]
//  [u32 nDeleted][u32 nChanged], the deleted ReplicationIDs, then each
//  changed item as [u32 ReplicationID][the item whole]. World entry sends
//  the whole cache against base 0; an accept adds one item; a progress
//  re-sends the variables item whole (requisition pkt249); a completion
//  deletes the item from fields 2 and 4 (pkt575, 161 bits each).
//
//  FNarrativeQuestInstance, member by member (the SDK's order, the base
//  FBaseNarrativeInstance's InstanceGuid and RecordId last):
//
//    FNCSItemContextWrapper   u64 item, u64 its TypeId, FName, FGuid, 4 bits rarity
//    FGuid SourceActorGuid, FGuid ParentQuestInstanceGuid, FGuid QuestPreviewGuid
//    u16 n Objectives         { FGuid InstanceGuid, u64 RecordId, f64 StartTime,
//                               u16 m u64 Participants, FQuantizedVector Location,
//                               1 bPendingCompletion, 1 bRewardAggregated }
//    f64 StartTime, u16 n FGuid ActiveSubquests, u16 n FGuid AllTimeSubquests,
//    i32, i32, 2 bits Locality
//    FRewardInstance          u32 n FItemInstance (NetSerialize), i32 NodeXp,
//                             i32 GuildXp, u32 n {u64 Guid, u64 TypeId, i32} XP,
//                             u32 n the same for currencies, u32 n {u64, u64} tables
//    u64 NodeId, the marker cluster {2 bits display, FQuantizedVector center,
//                             f32 radius, 1 bCompletesGoTo, u64 location, 1 override}
//    u16 SpawnQueries, u8 Priority, FGuid ObjectiveInstigator, 1 bBlacklisted
//    FGuid InstanceGuid, u64 RecordId
//
//  FQuantizedVector: a 7-bit header whose low six bits are each component's
//  width; a width of 0 means three raw 64-bit doubles follow (unstuck
//  pkt3152's markers). The zero vector is header 65, three one-bit zeros.
//  A marker's center is scale 1: each component rounded, the least two's-
//  complement width (`quantize`; pkt202's -1162808.4, -484640.8, 16552.3
//  is header 86, width 22).
//
//  A quest variable's key is the CityHash64 of its name (cityhash64.h):
//  "<quest>.{Completed,Active,Failed,Paused}" and "<quest>.<objective>.
//  {Completed,Active,Failed,Succeeded,Hidden,Count,Awake}", the ids signed
//  decimal; an accepted commission's are those eleven in that order. A quest's
//  local variables come after its objectives' and are keyed by the hash of a
//  plain design name ("<quest name>.<objective name>.NumObjectiveCompletions",
//  pkt2180's DutyPatrol: 4 + 3 x 7 + 1 = 26; `quest_variables`).
//
//  Field 5, QuestGiverInfos. Its field index and its item's members are the
//  client's own registration records (design generator `fields
//  QuestGiverInfos` = 5, `members FDesignDataObjectIdFQuestGiverInfoMapElement`):
//  the item is no natively serialized struct, so it travels as its leaves --
//  Value, an FQuestGiverInfo {QuestGiverId, QuestFlavor, MapRegistrationId},
//  then Key -- where each FDesignDataObjectId (and FMapRegistrationId, which
//  adds nothing to it) is [u64 Guid][u64 TypeId][FName Name], as an RPC's
//  (skill_purchase_codec.h), and QuestFlavor an EQuestFlavor of 4 bits
//  (CeilLogTwo(_MAX 9 + 1), the rule EItemRarity's 4 bits above follow with
//  _MAX 8). What the client does with it (CL439850):
//
//    * OnRep_QuestGiverInfos (exe protocol-ref) refreshes, on a client, every
//      ANPCCharacter's NPCSecondaryInfo (actor+0x7d8, exe protocol-ref);
//    * that refresh takes the NPC's MapRegistrationComponent (a component of
//      Quest_NPC_Master's construction script, MapRegistrationComponentBP)
//      and the NPC's own key (exe protocol-ref): the population instance
//      record its replicated PopInstanceId names, when that record's
//      OfferedQuests is not empty, {PopInstanceId, PopulationInstance
//      0x5e90c28e5dce67ac}; else {PopAssetId, PopulationAsset
//      0x7f906b92fbe43be2};
//    * it looks that key up in the map (exe protocol-ref, whose hash and
//      compare read Guid and TypeId only -- the Name is never asked);
//    * found, a MapRegistrationId that resolves to a MapRegistration record
//      (TypeId 0x4d0c5455d059f075, its MapIconVisualId the giver's icon) is
//      added to the component's QuestMapRegistrationIds (exe protocol-ref,
//      kind 2: an AddUnique on the array at +0x130, exe protocol-ref, which
//      keeps the ones there); a zero one empties them (exe protocol-ref,
//      kind 2 with a zero Guid: the array's Num set to 0); not found,
//      nothing changes -- and OnRep_QuestGiverInfos empties nothing before
//      it refreshes. So a marker comes down by its item changed to a zero
//      MapRegistrationId, not by a delete -- a delete leaves it standing --
//      and a giver's marker that moves to another quest's map registration
//      is taken down first and marked anew in a later block: changed
//      straight from one to the other, the first would stay beside the
//      second (world/story_quest_state.h story_giver_changes).
//
//  Retail's (pcaps/pcap_zip_all.zip "aoc character EmberSpring Revive Home":
//  pkt476 at world entry with fields 2, 3 and 4, twelve givers against base
//  0, ReplicationIDs from 1; pkt1105 one more in a block of its own; tools/re/
//  crafting/boards/make_giver_fixtures.py) read with exactly these leaves to
//  the last bit: one item a giver, its population instance both Key and
//  QuestGiverId, flavour Quest, MapRegistrationId the quest's
//  QuestGiverMapRegistrationId (Node_TownCrier for a Town Crier's), every
//  Name NAME_None. No capture takes one down; a changed item with a zero
//  MapRegistrationId is what the client's code above clears on
//  (world/story_quest_state.h story_giver_wire).
// ============================================================================
#include "protocol/emit/bunch_writer.h"
#include "protocol/emit/cityhash64.h"
#include "protocol/emit/craft_state_codec.h"
#include "world/game_clock.h"
#include "protocol/emit/item_instance_codec.h"
#include "protocol/emit/item_storage_event_codec.h"
#include "protocol/wire/ue5_primitives.h"

#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace aoc::protocol::emit {

using QuestGuid = std::array<uint32_t, 4>;

/// An FName as FArchive nets it: a hardcoded index, or the text and a
/// number.
struct QuestFName {
    bool hardcoded = true;
    uint32_t index = 0;          // NAME_None
    std::string text;
    int32_t number = 0;
    bool operator==(const QuestFName&) const = default;
};

/// FQuantizedVector: the header, and each component's bits (a raw double's
/// when the width is 0).
struct QuestVector {
    uint8_t header = 65;         // the zero vector
    std::array<uint64_t, 3> components{};
    bool operator==(const QuestVector&) const = default;
};

struct QuestMarkerCluster {
    uint8_t display = 0;         // 2 bits EMarkerDisplayType
    QuestVector center;
    float radius = 0;
    bool completes_goto = true;
    uint64_t location_id = 0;
    bool override_set = false;
    bool operator==(const QuestMarkerCluster& o) const {
        return display == o.display && center == o.center && std::memcmp(&radius, &o.radius, 4) == 0 &&
               completes_goto == o.completes_goto && location_id == o.location_id && override_set == o.override_set;
    }
};

/// One ObjectiveMarkerCache item (field 3): the markers of one objective of
/// one quest -- FObjectiveIndicatorCluster each, a RadiusArea (display 1)
/// the circle the map draws.
struct QuestObjectiveMarkerWire {
    QuestGuid context{};         // ContextGuid: zero for a commission (pkt202, pkt476)
    uint64_t objective = 0;      // ObjectiveId, the t366 record
    QuestGuid requester{};       // RequesterContextGuid: the objective's InstanceGuid in field 2
    std::vector<QuestMarkerCluster> locations;
    bool operator==(const QuestObjectiveMarkerWire&) const = default;
};

struct QuestObjectiveWire {
    QuestGuid instance{};
    uint64_t record = 0;
    double start = 0;
    std::vector<uint64_t> participants;
    QuestVector location;
    bool pending_completion = false;
    bool reward_aggregated = false;
};

/// FDesignDataObjectId inside an FRewardInstance: its Guid and TypeId, no
/// Name.
struct RewardDesignId {
    uint64_t guid = 0, type = 0;
    bool operator==(const RewardDesignId&) const = default;
};

struct RewardInstanceWire {
    std::vector<PlainItemWireState> items;
    int32_t node_xp = 0, guild_xp = 0;
    std::vector<std::pair<RewardDesignId, int32_t>> experience, currency;
    std::vector<RewardDesignId> source_tables;
};

struct QuestInstanceWire {
    // FNCSItemContextWrapper: the item a quest came from; an empty one names
    // no item, the item table's TypeId, NAME_None.
    uint64_t instigator_item = 0, instigator_item_type = 0;
    QuestFName instigator_name;
    QuestGuid instigator_guid{};
    uint8_t instigator_rarity = 0;          // 4 bits
    QuestGuid source_actor{}, parent{}, preview{};
    std::vector<QuestObjectiveWire> objectives;
    double start = 0;
    std::vector<QuestGuid> active, all_time;
    int32_t active_count = 0, all_time_count = 0;
    uint8_t locality = 1;                   // 2 bits ENarrativeLocality: Local
    RewardInstanceWire reward;
    uint64_t node = 0;
    QuestMarkerCluster marker;
    uint16_t spawn_queries = 0;
    uint8_t priority = 0;
    QuestGuid objective_instigator{};
    bool blacklisted = false;
    QuestGuid instance{};
    uint64_t record = 0;
};

/// One RepQuestVariables item: a quest's variables, keyed by its instance.
struct QuestVariablesWire {
    std::vector<std::pair<uint64_t, int32_t>> vars;
    QuestGuid key{};
    bool operator==(const QuestVariablesWire&) const = default;
};

/// An FDesignDataObjectId as a struct's leaves carry it: Guid, TypeId, Name
/// (NAME_None unless set).
struct QuestDesignId {
    uint64_t guid = 0, type = 0;
    QuestFName name;
    bool operator==(const QuestDesignId&) const = default;
};

/// One QuestGiverInfos item (field 5): FFDesignDataObjectIdFQuestGiverInfo-
/// MapElement, its leaves in their order.
struct QuestGiverInfoWire {
    QuestDesignId giver;              // FQuestGiverInfo.QuestGiverId
    uint8_t flavor = 7;               // EQuestFlavor: None, the client's own default (exe protocol-ref)
    QuestDesignId map_registration;   // FQuestGiverInfo.MapRegistrationId
    QuestDesignId key;                // the map's key: the giver NPC's (see above)
    bool operator==(const QuestGiverInfoWire&) const = default;
};

template <class T>
struct QuestFastArray {
    uint32_t array_key = 0;
    int32_t base_key = 0;
    std::vector<uint32_t> deleted;
    std::vector<std::pair<uint32_t, T>> changed;
};

/// The state an accepted commission's quest and objective are in, as its
/// eleven variables carry it.
struct QuestFlags {
    bool completed = false, active = true, failed = false, paused = false;
};
struct ObjectiveFlags {
    bool completed = false, active = true, failed = false, succeeded = false, hidden = false;
    int32_t count = 0;
    bool awake = true;
};

/// One objective of a quest and the seven variables it carries (quest_variables).
struct QuestObjectiveVariables {
    uint64_t id = 0;
    ObjectiveFlags flags;
};

/// A variable that belongs to the quest and not to an objective: its key is the CityHash64 of its PLAIN name, which is no
/// number-and-suffix name but a design name (pkt2180's NumObjectiveCompletions of DutyPatrol; a destiny's Destiny_Reward,
/// docs/destinies.md:271-274).
struct QuestLocalVariable {
    std::string name;
    int32_t value = 0;
};

class QuestCodec {
public:
    static constexpr uint32_t kQuestCacheField = 2, kMarkerCacheField = 3, kVariablesField = 4, kGiverInfosField = 5;
    static constexpr uint32_t kFieldMax = 16;
    /// EQuestFlavor (client type layout) and its width.
    static constexpr uint8_t kFlavorQuest = 0, kFlavorNone = 7;
    static constexpr int kFlavorBits = 4;
    /// The record types a QuestGiverInfos item names (docs/npc-interaction-
    /// vendor-quest.md "Design records"; the MapRegistration type is
    /// FMapRegistrationId's own constructor's, exe protocol-ref).
    static constexpr uint64_t kPopulationInstanceType = 0x5e90c28e5dce67acULL,
                              kPopulationAssetType = 0x7f906b92fbe43be2ULL,
                              kMapRegistrationType = 0x4d0c5455d059f075ULL;

    // ---- the variables -----------------------------------------------------
    static std::string variable_name(uint64_t quest, const char* suffix) {
        return std::to_string(static_cast<int64_t>(quest)) + "." + suffix;
    }
    static std::string variable_name(uint64_t quest, uint64_t objective, const char* suffix) {
        return std::to_string(static_cast<int64_t>(quest)) + "." + std::to_string(static_cast<int64_t>(objective)) +
               "." + suffix;
    }
    /// The eleven of a one-objective quest, in retail's order (rottenrogues
    /// pkt202, requisition pkt249): q.Completed, q.Active, q.Failed,
    /// q.Paused, o.Completed, o.Active, o.Failed, o.Succeeded, o.Hidden,
    /// o.Count, o.Awake.
    static QuestVariablesWire variables(uint64_t quest, uint64_t objective, const QuestFlags& q,
                                        const ObjectiveFlags& o, const QuestGuid& key) {
        QuestObjectiveVariables each;
        each.id = objective;
        each.flags = o;
        return quest_variables(quest, q, std::vector<QuestObjectiveVariables>{each}, {}, key);
    }
    /// The variables of a quest of any number of objectives, as retail's field 4 carries them (pkt2180's 26 of DutyPatrol, a
    /// story quest's pkt476 46): the quest's four, then each objective's seven in the order given -- the quest's own order --
    /// then the quest's local variables last. 4 + 7N + the locals, so a quest of three objectives and one local is 26, not 25.
    /// Defined in quest_codec.cpp.
    static QuestVariablesWire quest_variables(uint64_t quest, const QuestFlags& q,
                                              const std::vector<QuestObjectiveVariables>& objectives,
                                              const std::vector<QuestLocalVariable>& locals, const QuestGuid& key);

    // ---- writers -------------------------------------------------------------
    static void write_guid(BunchWriter& out, const QuestGuid& guid) {
        for (const auto word : guid) out.write_uint32(word);
    }
    static void write_fname(BunchWriter& out, const QuestFName& name) {
        out.write_bit(name.hardcoded);
        if (name.hardcoded) {
            out.write_sip(name.index);
            return;
        }
        craft_wire::write_fstring(out, name.text);
        out.write_int32(name.number);
    }
    static void write_vector(BunchWriter& out, const QuestVector& vector) {
        if (vector.header >= 128) throw std::invalid_argument("a quantized vector's header is seven bits");
        out.write_bits(vector.header, 7);
        const int width = vector.header & 63;
        for (const auto component : vector.components) out.write_bits(component, width ? width : 64);
    }
    /// A scale-1 FQuantizedVector: each component rounded half away from
    /// zero, then the least two's-complement width that holds all three,
    /// header 0x40 | width (FloatingTextCodec::write_quantized_vector's rule).
    static QuestVector quantize(double x, double y, double z) {
        const int64_t values[3] = {std::llround(x), std::llround(y), std::llround(z)};
        int width = 1;
        for (const auto value : values)
            while (width < 62 && (value < -(int64_t(1) << (width - 1)) || value >= (int64_t(1) << (width - 1))))
                ++width;
        QuestVector out;
        out.header = static_cast<uint8_t>(0x40 | width);
        const uint64_t mask = (uint64_t(1) << width) - 1;
        for (size_t i = 0; i < 3; ++i) out.components[i] = static_cast<uint64_t>(values[i]) & mask;
        return out;
    }
    static void write_marker(BunchWriter& out, const QuestMarkerCluster& marker) {
        out.write_bits(marker.display, 2);
        write_vector(out, marker.center);
        out.write_float(marker.radius);
        out.write_bit(marker.completes_goto);
        out.write_uint64(marker.location_id);
        out.write_bit(marker.override_set);
    }
    /// One field-3 item. The TOptional<FMapMarkerOverrideWrapper> an
    /// override_set cluster carries is not known, so none is written.
    static void write_objective_marker(BunchWriter& out, const QuestObjectiveMarkerWire& item) {
        if (item.locations.size() > 0xffff) throw std::invalid_argument("an objective has at most 65535 markers");
        write_guid(out, item.context);
        out.write_uint64(item.objective);
        write_guid(out, item.requester);
        out.write_uint16(static_cast<uint16_t>(item.locations.size()));
        for (const auto& marker : item.locations) {
            if (marker.override_set) throw std::invalid_argument("a marker's override payload is not known");
            write_marker(out, marker);
        }
    }
    static void write_reward(BunchWriter& out, const RewardInstanceWire& reward) {
        out.write_uint32(static_cast<uint32_t>(reward.items.size()));
        for (const auto& item : reward.items) {
            const auto bits = ItemInstanceCodec::encode_plain(item);
            out.write_bit_range(bits.data(), 0, bits.bit_pos());
        }
        out.write_int32(reward.node_xp);
        out.write_int32(reward.guild_xp);
        for (const auto* list : {&reward.experience, &reward.currency}) {
            out.write_uint32(static_cast<uint32_t>(list->size()));
            for (const auto& [id, value] : *list) {
                out.write_uint64(id.guid);
                out.write_uint64(id.type);
                out.write_int32(value);
            }
        }
        out.write_uint32(static_cast<uint32_t>(reward.source_tables.size()));
        for (const auto& id : reward.source_tables) {
            out.write_uint64(id.guid);
            out.write_uint64(id.type);
        }
    }
    /// FNarrativeQuestInstance in the FastArray item's order: the members, then the base's InstanceGuid and RecordId.
    static void write_quest(BunchWriter& out, const QuestInstanceWire& q) {
        write_quest_members(out, q);
        write_guid(out, q.instance);
        out.write_uint64(q.record);
    }
    /// The members alone, up to bIsReplicationBlacklisted. An RPC parameter of this type carries the base first (DestinyCodec 215).
    static void write_quest_members(BunchWriter& out, const QuestInstanceWire& q) {
        out.write_uint64(q.instigator_item);
        out.write_uint64(q.instigator_item_type);
        write_fname(out, q.instigator_name);
        write_guid(out, q.instigator_guid);
        out.write_bits(q.instigator_rarity, 4);
        write_guid(out, q.source_actor);
        write_guid(out, q.parent);
        write_guid(out, q.preview);
        out.write_uint16(static_cast<uint16_t>(q.objectives.size()));
        for (const auto& o : q.objectives) {
            write_guid(out, o.instance);
            out.write_uint64(o.record);
            out.write_double(aoc::world::GameClock::to_client(o.start));
            out.write_uint16(static_cast<uint16_t>(o.participants.size()));
            for (const auto p : o.participants) out.write_uint64(p);
            write_vector(out, o.location);
            out.write_bit(o.pending_completion);
            out.write_bit(o.reward_aggregated);
        }
        out.write_double(aoc::world::GameClock::to_client(q.start));
        for (const auto* list : {&q.active, &q.all_time}) {
            out.write_uint16(static_cast<uint16_t>(list->size()));
            for (const auto& guid : *list) write_guid(out, guid);
        }
        out.write_int32(q.active_count);
        out.write_int32(q.all_time_count);
        out.write_bits(q.locality, 2);
        write_reward(out, q.reward);
        out.write_uint64(q.node);
        write_marker(out, q.marker);
        out.write_uint16(q.spawn_queries);
        out.write_uint8(q.priority);
        write_guid(out, q.objective_instigator);
        out.write_bit(q.blacklisted);
    }
    static void write_variables(BunchWriter& out, const QuestVariablesWire& v) {
        out.write_uint32(static_cast<uint32_t>(v.vars.size()));
        for (const auto& [key, value] : v.vars) {
            out.write_uint64(key);
            out.write_int32(value);
        }
        write_guid(out, v.key);
    }
    static void write_design_id(BunchWriter& out, const QuestDesignId& id) {
        out.write_uint64(id.guid);
        out.write_uint64(id.type);
        write_fname(out, id.name);
    }
    /// One field-5 item: QuestGiverId, QuestFlavor, MapRegistrationId, Key.
    static void write_giver_info(BunchWriter& out, const QuestGiverInfoWire& item) {
        if (item.flavor >= (1u << kFlavorBits)) throw std::invalid_argument("an EQuestFlavor is four bits");
        write_design_id(out, item.giver);
        out.write_bits(item.flavor, kFlavorBits);
        write_design_id(out, item.map_registration);
        write_design_id(out, item.key);
    }
    template <class T, class Write>
    static BunchWriter fast_array(const QuestFastArray<T>& array, Write write) {
        BunchWriter out;
        out.write_bit(1);
        out.write_uint32(array.array_key);
        out.write_int32(array.base_key);
        out.write_uint32(static_cast<uint32_t>(array.deleted.size()));
        out.write_uint32(static_cast<uint32_t>(array.changed.size()));
        for (const auto id : array.deleted) out.write_uint32(id);
        for (const auto& [id, item] : array.changed) {
            out.write_uint32(id);
            write(out, item);
        }
        return out;
    }
    static BunchWriter quest_cache(const QuestFastArray<QuestInstanceWire>& array) {
        return fast_array(array, [](BunchWriter& out, const QuestInstanceWire& q) { write_quest(out, q); });
    }
    static BunchWriter variables_array(const QuestFastArray<QuestVariablesWire>& array) {
        return fast_array(array, [](BunchWriter& out, const QuestVariablesWire& v) { write_variables(out, v); });
    }
    static BunchWriter marker_cache(const QuestFastArray<QuestObjectiveMarkerWire>& array) {
        return fast_array(array,
                          [](BunchWriter& out, const QuestObjectiveMarkerWire& m) { write_objective_marker(out, m); });
    }
    static BunchWriter giver_infos(const QuestFastArray<QuestGiverInfoWire>& array) {
        return fast_array(array, [](BunchWriter& out, const QuestGiverInfoWire& g) { write_giver_info(out, g); });
    }
    /// The custom-delta fields of one block: [SerializeInt field, 16][SIP
    /// bits][payload], in the order given.
    static BunchWriter fields(const std::vector<std::pair<uint32_t, const BunchWriter*>>& list) {
        BunchWriter out;
        for (const auto& [field, payload] : list) {
            out.write_serialize_int(field, kFieldMax);
            out.write_sip(payload->bit_pos());
            out.write_bit_range(payload->data(), 0, payload->bit_pos());
        }
        return out;
    }
    /// The block: [0 no rep layout][0 not the actor][u64 GUID][u32 0][u32 0]
    /// [1 stably named][SIP bits][fields], as XPTracker's.
    static BunchWriter component_block(uint64_t component, const BunchWriter& fields) {
        BunchWriter out;
        out.write_bit(0);
        out.write_bit(0);
        out.write_uint64(component);
        out.write_uint32(0);
        out.write_uint32(0);
        out.write_bit(1);
        out.write_sip(fields.bit_pos());
        out.write_bit_range(fields.data(), 0, fields.bit_pos());
        return out;
    }

    // ---- readers (the fixtures, and a sanity check of what is written) ------
    static std::optional<QuestFastArray<QuestInstanceWire>> read_quest_cache(const uint8_t* data, size_t bits) {
        return read_fast_array<QuestInstanceWire>(data, bits, &read_quest);
    }
    static std::optional<QuestFastArray<QuestVariablesWire>> read_variables_array(const uint8_t* data, size_t bits) {
        return read_fast_array<QuestVariablesWire>(data, bits, &read_variables);
    }
    static std::optional<QuestFastArray<QuestObjectiveMarkerWire>> read_marker_cache(const uint8_t* data, size_t bits) {
        return read_fast_array<QuestObjectiveMarkerWire>(data, bits, &read_objective_marker);
    }
    static std::optional<QuestFastArray<QuestGiverInfoWire>> read_giver_infos(const uint8_t* data, size_t bits) {
        return read_fast_array<QuestGiverInfoWire>(data, bits, &read_giver_info);
    }

    static bool read_guid(craft_wire::Reader& in, QuestGuid& out) {
        for (auto& word : out) {
            const auto v = in.take(32);
            if (!v) return false;
            word = static_cast<uint32_t>(*v);
        }
        return true;
    }
    static std::optional<QuestVector> read_vector(craft_wire::Reader& in) {
        QuestVector out;
        const auto header = in.take(7);
        if (!header) return std::nullopt;
        out.header = static_cast<uint8_t>(*header);
        const int width = out.header & 63;
        for (auto& component : out.components) {
            const auto v = in.take(width ? width : 64);
            if (!v) return std::nullopt;
            component = *v;
        }
        return out;
    }
    static std::optional<QuestMarkerCluster> read_marker(craft_wire::Reader& in) {
        QuestMarkerCluster out;
        const auto display = in.take(2);
        const auto center = display ? read_vector(in) : std::nullopt;
        const auto radius = center ? in.take(32) : std::nullopt;
        const auto go = radius ? in.take(1) : std::nullopt;
        const auto location = go ? in.take(64) : std::nullopt;
        const auto over = location ? in.take(1) : std::nullopt;
        if (!over) return std::nullopt;
        out.display = static_cast<uint8_t>(*display);
        out.center = *center;
        const auto word = static_cast<uint32_t>(*radius);
        std::memcpy(&out.radius, &word, 4);
        out.completes_goto = *go;
        out.location_id = *location;
        out.override_set = *over;
        return out;
    }
    static std::optional<RewardInstanceWire> read_reward(craft_wire::Reader& in) {
        RewardInstanceWire out;
        const auto items = in.count32(64);
        if (!items) return std::nullopt;
        for (uint32_t i = 0; i < *items; ++i) {
            auto item = in.item();
            if (!item) return std::nullopt;
            out.items.push_back(std::move(*item));
        }
        const auto node = in.take(32), guild = node ? in.take(32) : std::nullopt;
        if (!guild) return std::nullopt;
        out.node_xp = static_cast<int32_t>(static_cast<uint32_t>(*node));
        out.guild_xp = static_cast<int32_t>(static_cast<uint32_t>(*guild));
        for (auto* list : {&out.experience, &out.currency}) {
            const auto n = in.count32(64);
            if (!n) return std::nullopt;
            for (uint32_t i = 0; i < *n; ++i) {
                const auto g = in.take(64), t = g ? in.take(64) : std::nullopt, v = t ? in.take(32) : std::nullopt;
                if (!v) return std::nullopt;
                list->push_back({{*g, *t}, static_cast<int32_t>(static_cast<uint32_t>(*v))});
            }
        }
        const auto n = in.count32(64);
        if (!n) return std::nullopt;
        for (uint32_t i = 0; i < *n; ++i) {
            const auto g = in.take(64), t = g ? in.take(64) : std::nullopt;
            if (!t) return std::nullopt;
            out.source_tables.push_back({*g, *t});
        }
        return out;
    }
    static std::optional<QuestInstanceWire> read_quest(craft_wire::Reader& in) {
        QuestInstanceWire q;
        if (!read_quest_members(in, q)) return std::nullopt;
        const auto record = read_guid(in, q.instance) ? in.take(64) : std::nullopt;
        if (!record) return std::nullopt;
        q.record = *record;
        return q;
    }
    /// The members alone, up to bIsReplicationBlacklisted; false for a short or unmodelled read.
    static bool read_quest_members(craft_wire::Reader& in, QuestInstanceWire& q) {
        const auto item = in.take(64), type = item ? in.take(64) : std::nullopt;
        if (!type) return false;
        q.instigator_item = *item;
        q.instigator_item_type = *type;
        const auto name = read_fname(in);
        if (!name) return false;
        q.instigator_name = *name;
        if (!read_guid(in, q.instigator_guid)) return false;
        const auto rarity = in.take(4);
        if (!rarity) return false;
        q.instigator_rarity = static_cast<uint8_t>(*rarity);
        if (!read_guid(in, q.source_actor) || !read_guid(in, q.parent) || !read_guid(in, q.preview))
            return false;
        const auto objectives = in.take(16);
        if (!objectives || *objectives > 64) return false;
        for (uint64_t i = 0; i < *objectives; ++i) {
            QuestObjectiveWire o;
            if (!read_guid(in, o.instance)) return false;
            const auto record = in.take(64), start = record ? in.take(64) : std::nullopt,
                       participants = start ? in.take(16) : std::nullopt;
            if (!participants || *participants > 64) return false;
            o.record = *record;
            o.start = std::bit_cast<double>(*start);
            for (uint64_t p = 0; p < *participants; ++p) {
                const auto who = in.take(64);
                if (!who) return false;
                o.participants.push_back(*who);
            }
            const auto location = read_vector(in);
            const auto pending = location ? in.take(1) : std::nullopt, aggregated = pending ? in.take(1) : std::nullopt;
            if (!aggregated) return false;
            o.location = *location;
            o.pending_completion = *pending;
            o.reward_aggregated = *aggregated;
            q.objectives.push_back(std::move(o));
        }
        const auto start = in.take(64);
        if (!start) return false;
        q.start = std::bit_cast<double>(*start);
        for (auto* list : {&q.active, &q.all_time}) {
            const auto n = in.take(16);
            if (!n || *n > 64) return false;
            for (uint64_t i = 0; i < *n; ++i) {
                QuestGuid guid;
                if (!read_guid(in, guid)) return false;
                list->push_back(guid);
            }
        }
        const auto active = in.take(32), all_time = active ? in.take(32) : std::nullopt,
                   locality = all_time ? in.take(2) : std::nullopt;
        if (!locality) return false;
        q.active_count = static_cast<int32_t>(static_cast<uint32_t>(*active));
        q.all_time_count = static_cast<int32_t>(static_cast<uint32_t>(*all_time));
        q.locality = static_cast<uint8_t>(*locality);
        auto reward = read_reward(in);
        if (!reward) return false;
        q.reward = std::move(*reward);
        const auto node = in.take(64);
        const auto marker = node ? read_marker(in) : std::nullopt;
        if (!marker) return false;
        q.node = *node;
        q.marker = *marker;
        const auto spawn = in.take(16), priority = spawn ? in.take(8) : std::nullopt;
        if (!priority || !read_guid(in, q.objective_instigator)) return false;
        q.spawn_queries = static_cast<uint16_t>(*spawn);
        q.priority = static_cast<uint8_t>(*priority);
        const auto blacklisted = in.take(1);
        if (!blacklisted) return false;
        q.blacklisted = *blacklisted;
        return true;
    }
    /// One field-3 item; nothing when a cluster sets its override, whose
    /// payload is not decoded (pkt476's GBL_EVT item has one).
    static std::optional<QuestObjectiveMarkerWire> read_objective_marker(craft_wire::Reader& in) {
        QuestObjectiveMarkerWire out;
        if (!read_guid(in, out.context)) return std::nullopt;
        const auto objective = in.take(64);
        if (!objective || !read_guid(in, out.requester)) return std::nullopt;
        out.objective = *objective;
        const auto n = in.take(16);
        if (!n) return std::nullopt;
        for (uint64_t i = 0; i < *n; ++i) {
            const auto marker = read_marker(in);
            if (!marker || marker->override_set) return std::nullopt;
            out.locations.push_back(*marker);
        }
        return out;
    }
    static std::optional<QuestFName> read_fname(craft_wire::Reader& in) {
        QuestFName out;
        const auto hardcoded = in.take(1);
        if (!hardcoded) return std::nullopt;
        out.hardcoded = *hardcoded;
        if (*hardcoded) {
            if (in.pos + 8 > in.end) return std::nullopt;
            out.index = static_cast<uint32_t>(ue5::read_sip(in.data, in.data_len, in.pos));
            if (in.pos > in.end) return std::nullopt;
            return out;
        }
        const auto text = in.fstring();
        const auto number = text ? in.take(32) : std::nullopt;
        if (!number) return std::nullopt;
        out.text = *text;
        out.number = static_cast<int32_t>(static_cast<uint32_t>(*number));
        return out;
    }
    static std::optional<QuestDesignId> read_design_id(craft_wire::Reader& in) {
        QuestDesignId out;
        const auto guid = in.take(64), type = guid ? in.take(64) : std::nullopt;
        if (!type) return std::nullopt;
        const auto name = read_fname(in);
        if (!name) return std::nullopt;
        out.guid = *guid;
        out.type = *type;
        out.name = *name;
        return out;
    }
    static std::optional<QuestGiverInfoWire> read_giver_info(craft_wire::Reader& in) {
        QuestGiverInfoWire out;
        const auto giver = read_design_id(in);
        const auto flavor = giver ? in.take(kFlavorBits) : std::nullopt;
        const auto map = flavor ? read_design_id(in) : std::nullopt;
        const auto key = map ? read_design_id(in) : std::nullopt;
        if (!key) return std::nullopt;
        out.giver = *giver;
        out.flavor = static_cast<uint8_t>(*flavor);
        out.map_registration = *map;
        out.key = *key;
        return out;
    }
    static std::optional<QuestVariablesWire> read_variables(craft_wire::Reader& in) {
        QuestVariablesWire out;
        const auto n = in.count32(256);
        if (!n) return std::nullopt;
        for (uint32_t i = 0; i < *n; ++i) {
            const auto key = in.take(64), value = key ? in.take(32) : std::nullopt;
            if (!value) return std::nullopt;
            out.vars.push_back({*key, static_cast<int32_t>(static_cast<uint32_t>(*value))});
        }
        if (!read_guid(in, out.key)) return std::nullopt;
        return out;
    }

private:
    template <class T>
    static std::optional<QuestFastArray<T>> read_fast_array(const uint8_t* data, size_t bits,
                                                            std::optional<T> (*read)(craft_wire::Reader&)) {
        craft_wire::Reader in{data, (bits + 7) / 8, 0, bits};
        QuestFastArray<T> out;
        const auto delta = in.take(1), ak = delta ? in.take(32) : std::nullopt, bk = ak ? in.take(32) : std::nullopt;
        const auto deleted = bk ? in.count32(4096) : std::nullopt;
        const auto changed = deleted ? in.count32(4096) : std::nullopt;
        if (!changed || *delta != 1) return std::nullopt;
        out.array_key = static_cast<uint32_t>(*ak);
        out.base_key = static_cast<int32_t>(static_cast<uint32_t>(*bk));
        for (uint32_t i = 0; i < *deleted; ++i) {
            const auto id = in.take(32);
            if (!id) return std::nullopt;
            out.deleted.push_back(static_cast<uint32_t>(*id));
        }
        for (uint32_t i = 0; i < *changed; ++i) {
            const auto id = in.take(32);
            if (!id) return std::nullopt;
            auto item = read(in);
            if (!item) return std::nullopt;
            out.changed.push_back({static_cast<uint32_t>(*id), std::move(*item)});
        }
        if (in.pos != bits) return std::nullopt;
        return out;
    }
};

}  // namespace aoc::protocol::emit
