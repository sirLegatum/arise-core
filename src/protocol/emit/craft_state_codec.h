#pragma once
// ============================================================================
//  protocol/emit/craft_state_codec.h
//
//  FCraftItemState -- one processing job as the wire carries it -- and the
//  RPCs that carry it (docs/crafting.md C3 and section 5.2; the Python
//  reference is design generator `state`/`put_state`, the
//  serializer the client's protocol-ref):
//
//    FCraftItemState NetSerialize, every member through FArchive <<:
//
//      i64 RecipeId, i64 SubRecipeId, f64 StartTime, f32 Duration, i32 Quantity
//      i32 n GeneralResources  { u64 record, i32 m { u8 Rarity, i32 Count, u32 bFromWarehouse } }
//      i32 n FlexibleResources   the same element
//      i32 n TagResources      { i32 r { the same element }, i32 t FString SerializedTags }
//      FGuid ClientTransactionId, FGuid CraftId, u8 Status (EProcessingJobState)
//      i32 n FuelItems         FItemInstance NetSerialize (protocol-ref), each
//      only when Status == Complete (3):
//        i32 n XpRolls         { u64 XpId.Guid, u64 XpId.TypeId, i64 XPAmount }
//        i32 n ItemRolls       FItemInstance NetSerialize, each
//        i32 NodeXp, i32 GuildXp, i32 PlayerLevelAtQueue
//      u32 bUsesExactItems (a bool through FArchive), u8 at +0xB5 (0 in every capture)
//
//    S>C controller 299 ClientUpdateCraftingStationUI (ACraftingStationBase*,
//        const TArray<FCraftItemState>&): [1][station][1][u16 n][n states].
//        A job's change: queued (InProgress or Pending), done (Complete, with
//        its rolls), promoted (InProgress), claimed or cancelled (no rolls).
//
//    C>S controller 842 ServerSendProcessingStationRequest
//        (AProcessingStationActor*, const FCraftItemState&, EProcessingJobState
//        RequestType, bool bWarehouse): [1][station][1][the state as the client
//        holds it, a Complete one with its rolls][1][3 bits RequestType]
//        [bWarehouse]. Claimed (4) is captured; Cancelled (5) is what the
//        client's HandleCancelAccepted sends (synthetic_842_cancelled).
//
//  The 192 carries the same states (crafting_codec.h), and 240 the claim's
//  items (item_storage_event_codec.h encode_batch).
// ============================================================================
#include "protocol/emit/bunch_writer.h"
#include "protocol/emit/intrepid_netguid.h"
#include "protocol/emit/item_instance_codec.h"
#include "world/game_clock.h"
#include "protocol/emit/item_storage_event_codec.h"
#include "protocol/wire/ue5_primitives.h"

#include <array>
#include <bit>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

namespace aoc::protocol::emit {

/// One stack choice of a GeneralResources / FlexibleResources entry
/// (FCraftingResourceCostAndCount): the rarity band (EItemRarity, 0
/// Common ... 6 Artifact), how many, and whether from the warehouse.
struct CraftCost {
    uint8_t rarity = 0;
    int32_t count = 0;
    bool from_warehouse = false;
    bool operator==(const CraftCost&) const = default;
};
/// An item record and the stacks of it the client chose.
struct StationCraftResourceSelection {
    uint64_t item = 0;
    std::vector<CraftCost> costs;
    bool operator==(const StationCraftResourceSelection&) const = default;
};
/// One tag cost of the recipe (FCraftingResourceTagCostSelection): the
/// items that fill it, and the recipe's own tags ("Item.Resource.Raw.Plant";
/// "harvesting.type.ore" and "Riverlands" at a crate station).
struct CraftTagSelection {
    std::vector<StationCraftResourceSelection> resources;
    std::vector<std::string> tags;
    bool operator==(const CraftTagSelection&) const = default;
};

/// FXpContainer: a job's XP on one clock -- the profession's t49 record or
/// the Adventuring leveling type, the struct's own type id, the amount.
struct StationCraftXpRoll {
    uint64_t xp_guid = 0;
    uint64_t xp_type = 0;
    int64_t amount = 0;
    bool operator==(const StationCraftXpRoll&) const = default;
};

/// EProcessingJobState (the enum is 3 bits on 842: EProcessingJobState_MAX 7).
enum class ProcessingJobStatus : uint8_t { Reserved = 0, Pending = 1, InProgress = 2, Complete = 3, Claimed = 4,
                                           Cancelled = 5 };
inline const char* processing_job_status_name(uint8_t status) {
    static constexpr const char* kNames[] = {"Reserved", "Pending", "InProgress", "Complete", "Claimed", "Cancelled"};
    return status < 6 ? kNames[status] : "unknown";
}

/// FCraftItemState. The float and double are kept as the wire's values;
/// `transaction` and `craft_id` are FGuid A B C D.
struct StationCraftItemState {
    uint64_t recipe = 0;
    uint64_t sub_recipe = 0;
    double start_time = 0;
    float duration = 0;
    int32_t quantity = 0;
    std::vector<StationCraftResourceSelection> general, flexible;
    std::vector<CraftTagSelection> tags;
    std::array<uint32_t, 4> transaction{};
    std::array<uint32_t, 4> craft_id{};
    uint8_t status = 0;
    std::vector<PlainItemWireState> fuel;          // none in any capture
    // Sent only with Status Complete:
    std::vector<StationCraftXpRoll> xp_rolls;
    std::vector<PlainItemWireState> item_rolls;
    int32_t node_xp = 0, guild_xp = 0, player_level_at_queue = 0;
    uint32_t uses_exact_items = 1;                 // 1 in every processing capture
    uint8_t pad_b5 = 0;
    bool complete() const { return status == static_cast<uint8_t>(ProcessingJobStatus::Complete); }
};

/// 842's parameters, each behind its presence bit but bWarehouse.
struct ProcessingStationRequest {
    std::optional<FIntrepidNetworkGUID> station;
    std::optional<StationCraftItemState> state;
    std::optional<uint8_t> request;                // EProcessingJobState: 4 Claimed, 5 Cancelled
    bool warehouse = false;
};

namespace craft_wire {

/// A bounded bit reader over one RPC's parameters: nothing past `end`, and
/// FArchive counts never negative nor above what a craft could name.
struct Reader {
    const uint8_t* data;
    size_t data_len;
    size_t pos;
    size_t end;
    std::optional<uint64_t> take(int n) {
        if (pos + static_cast<size_t>(n) > end) return std::nullopt;
        return ue5::read_bits(data, data_len, pos, n);
    }
    bool guid(FIntrepidNetworkGUID& out) {
        if (pos + 128 > end) return false;
        out = read_intrepid_guid(data, data_len, pos);
        return true;
    }
    /// An FArchive i32 count.
    std::optional<uint32_t> count32(uint32_t max = 64) {
        const auto value = take(32);
        if (!value || *value > max) return std::nullopt;
        return static_cast<uint32_t>(*value);
    }
    /// FString: i32 length with the NUL, then the bytes (negative: UTF-16
    /// code units, kept as their low bytes).
    std::optional<std::string> fstring() {
        const auto raw = take(32);
        if (!raw) return std::nullopt;
        const auto length = static_cast<int32_t>(static_cast<uint32_t>(*raw));
        if (length == 0) return std::string{};
        const bool wide = length < 0;
        const uint32_t units = static_cast<uint32_t>(wide ? -static_cast<int64_t>(length) : length);
        if (units > 512) return std::nullopt;
        std::string text;
        for (uint32_t i = 0; i < units; ++i) {
            const auto unit = take(wide ? 16 : 8);
            if (!unit) return std::nullopt;
            if (*unit) text.push_back(static_cast<char>(*unit & 0xFF));
        }
        return text;
    }
    /// An FItemInstance through its NetSerialize, presence bit first.
    std::optional<PlainItemWireState> item() {
        try {
            size_t at = pos;
            auto read = ItemStorageEventCodec::decode_item(data, end, at);
            if (!read || at > end) return std::nullopt;
            pos = at;
            return read;
        } catch (const std::exception&) {
            return std::nullopt;
        }
    }
};

/// An FArchive FString as the client writes an ASCII one: the length with
/// its NUL, the bytes, the NUL; an empty one is its length 0 alone.
inline void write_fstring(BunchWriter& out, const std::string& text) {
    if (text.empty()) {
        out.write_int32(0);
        return;
    }
    out.write_int32(static_cast<int32_t>(text.size() + 1));
    for (const char c : text) out.write_uint8(static_cast<uint8_t>(c));
    out.write_uint8(0);
}

}  // namespace craft_wire

class CraftStateCodec {
public:
    // AAoCPlayerController's own field indices (net/rpc/net_function_table.inc;
    // test_craft_state_codec checks them against the table).
    static constexpr uint32_t kClientUpdateCraftingStationUI = 299;
    static constexpr uint32_t kServerSendProcessingStationRequest = 842;
    /// XpId.TypeId of a profession's XP and of Adventuring's (every capture).
    static constexpr uint64_t kProfessionXpType = 0x4de5233a47b064b0ULL;
    static constexpr uint64_t kAdventuringXpType = 0x52923a2d78d37dafULL;
    /// LevelingTypeDef_Adventuring, the Adventuring roll's XpId.Guid.
    static constexpr uint64_t kAdventuringXpGuid = 0x62d14d5b567aULL;

    /// One FCraftItemState as NetSerialize writes it.
    static void write_state(BunchWriter& out, const StationCraftItemState& state) {
        out.write_uint64(state.recipe);
        out.write_uint64(state.sub_recipe);
        out.write_uint64(std::bit_cast<uint64_t>(aoc::world::GameClock::to_client(state.start_time)));
        out.write_uint32(std::bit_cast<uint32_t>(state.duration));
        out.write_int32(state.quantity);
        for (const auto* list : {&state.general, &state.flexible}) {
            out.write_int32(static_cast<int32_t>(list->size()));
            for (const auto& selection : *list) write_selection(out, selection);
        }
        out.write_int32(static_cast<int32_t>(state.tags.size()));
        for (const auto& tag : state.tags) {
            out.write_int32(static_cast<int32_t>(tag.resources.size()));
            for (const auto& selection : tag.resources) write_selection(out, selection);
            out.write_int32(static_cast<int32_t>(tag.tags.size()));
            for (const auto& text : tag.tags) craft_wire::write_fstring(out, text);
        }
        for (const auto word : state.transaction) out.write_uint32(word);
        for (const auto word : state.craft_id) out.write_uint32(word);
        out.write_uint8(state.status);
        out.write_int32(static_cast<int32_t>(state.fuel.size()));
        for (const auto& item : state.fuel) write_item(out, item);
        if (state.complete()) {
            out.write_int32(static_cast<int32_t>(state.xp_rolls.size()));
            for (const auto& roll : state.xp_rolls) {
                out.write_uint64(roll.xp_guid);
                out.write_uint64(roll.xp_type);
                out.write_uint64(static_cast<uint64_t>(roll.amount));
            }
            out.write_int32(static_cast<int32_t>(state.item_rolls.size()));
            for (const auto& item : state.item_rolls) write_item(out, item);
            out.write_int32(state.node_xp);
            out.write_int32(state.guild_xp);
            out.write_int32(state.player_level_at_queue);
        }
        out.write_uint32(state.uses_exact_items);
        out.write_uint8(state.pad_b5);
    }

    /// One FCraftItemState read; nothing when it runs past `in.end` or
    /// names more than a job could.
    static std::optional<StationCraftItemState> read_state(craft_wire::Reader& in) {
        StationCraftItemState state;
        const auto recipe = in.take(64), sub = in.take(64), start = in.take(64), duration = in.take(32),
                   quantity = in.take(32);
        if (!recipe || !sub || !start || !duration || !quantity) return std::nullopt;
        state.recipe = *recipe;
        state.sub_recipe = *sub;
        state.start_time = aoc::world::GameClock::from_client(std::bit_cast<double>(*start));
        state.duration = std::bit_cast<float>(static_cast<uint32_t>(*duration));
        state.quantity = static_cast<int32_t>(static_cast<uint32_t>(*quantity));
        for (auto* list : {&state.general, &state.flexible}) {
            const auto count = in.count32();
            if (!count) return std::nullopt;
            for (uint32_t i = 0; i < *count; ++i) {
                auto selection = read_selection(in);
                if (!selection) return std::nullopt;
                list->push_back(std::move(*selection));
            }
        }
        const auto tags = in.count32();
        if (!tags) return std::nullopt;
        for (uint32_t i = 0; i < *tags; ++i) {
            CraftTagSelection tag;
            const auto resources = in.count32();
            if (!resources) return std::nullopt;
            for (uint32_t r = 0; r < *resources; ++r) {
                auto selection = read_selection(in);
                if (!selection) return std::nullopt;
                tag.resources.push_back(std::move(*selection));
            }
            const auto texts = in.count32();
            if (!texts) return std::nullopt;
            for (uint32_t t = 0; t < *texts; ++t) {
                auto text = in.fstring();
                if (!text) return std::nullopt;
                tag.tags.push_back(std::move(*text));
            }
            state.tags.push_back(std::move(tag));
        }
        for (auto* guid : {&state.transaction, &state.craft_id})
            for (auto& word : *guid) {
                const auto value = in.take(32);
                if (!value) return std::nullopt;
                word = static_cast<uint32_t>(*value);
            }
        const auto status = in.take(8);
        if (!status) return std::nullopt;
        state.status = static_cast<uint8_t>(*status);
        const auto fuel = in.count32(16);
        if (!fuel) return std::nullopt;
        for (uint32_t i = 0; i < *fuel; ++i) {
            auto item = in.item();
            if (!item) return std::nullopt;
            state.fuel.push_back(std::move(*item));
        }
        if (state.complete()) {
            const auto xp = in.count32(16);
            if (!xp) return std::nullopt;
            for (uint32_t i = 0; i < *xp; ++i) {
                const auto guid = in.take(64), type = in.take(64), amount = in.take(64);
                if (!guid || !type || !amount) return std::nullopt;
                state.xp_rolls.push_back({*guid, *type, static_cast<int64_t>(*amount)});
            }
            const auto items = in.count32(256);
            if (!items) return std::nullopt;
            for (uint32_t i = 0; i < *items; ++i) {
                auto item = in.item();
                if (!item) return std::nullopt;
                state.item_rolls.push_back(std::move(*item));
            }
            const auto node = in.take(32), guild = in.take(32), level = in.take(32);
            if (!node || !guild || !level) return std::nullopt;
            state.node_xp = static_cast<int32_t>(static_cast<uint32_t>(*node));
            state.guild_xp = static_cast<int32_t>(static_cast<uint32_t>(*guild));
            state.player_level_at_queue = static_cast<int32_t>(static_cast<uint32_t>(*level));
        }
        const auto exact = in.take(32), pad = in.take(8);
        if (!exact || !pad) return std::nullopt;
        state.uses_exact_items = static_cast<uint32_t>(*exact);
        state.pad_b5 = static_cast<uint8_t>(*pad);
        return state;
    }

    /// A TArray<FCraftItemState> RPC parameter: [0] when empty, else [1][u16 n]
    /// and the states (192's CraftItemStates, 299's CraftStates).
    static void write_states(BunchWriter& out, const std::vector<StationCraftItemState>& states) {
        if (states.size() > 0xFFFF) throw std::invalid_argument("Too many craft states for one RPC");
        out.write_bit(!states.empty());
        if (states.empty()) return;
        out.write_uint16(static_cast<uint16_t>(states.size()));
        for (const auto& state : states) write_state(out, state);
    }
    static std::optional<std::vector<StationCraftItemState>> read_states(craft_wire::Reader& in) {
        std::vector<StationCraftItemState> states;
        const auto present = in.take(1);
        if (!present) return std::nullopt;
        if (!*present) return states;
        const auto count = in.take(16);
        if (!count || *count > 256) return std::nullopt;
        for (uint64_t i = 0; i < *count; ++i) {
            auto state = read_state(in);
            if (!state) return std::nullopt;
            states.push_back(std::move(*state));
        }
        return states;
    }

    /// 299 ClientUpdateCraftingStationUI's parameters.
    static BunchWriter update_station_ui_parameters(const FIntrepidNetworkGUID& station,
                                                    const std::vector<StationCraftItemState>& states) {
        BunchWriter out;
        out.write_bit(1);
        write_intrepid_guid(out, station);
        write_states(out, states);
        return out;
    }
    struct UpdateStationUi {
        std::optional<FIntrepidNetworkGUID> station;
        std::vector<StationCraftItemState> states;
    };
    /// 299 read back, for the test: nothing unless the shape runs to its
    /// last bit.
    static std::optional<UpdateStationUi> read_update_station_ui(const uint8_t* data, size_t data_len, size_t position,
                                                                 uint64_t bits) {
        craft_wire::Reader in{data, data_len, position, position + static_cast<size_t>(bits)};
        UpdateStationUi out;
        const auto present = in.take(1);
        if (!present) return std::nullopt;
        if (*present) {
            FIntrepidNetworkGUID station;
            if (!in.guid(station)) return std::nullopt;
            out.station = station;
        }
        auto states = read_states(in);
        if (!states || in.pos != in.end) return std::nullopt;
        out.states = std::move(*states);
        return out;
    }

    /// 842 read: nothing when it runs past its bits or leaves any over.
    static std::optional<ProcessingStationRequest> read_processing_request(const uint8_t* data, size_t data_len,
                                                                           size_t position, uint64_t bits) {
        craft_wire::Reader in{data, data_len, position, position + static_cast<size_t>(bits)};
        ProcessingStationRequest out;
        auto bit = in.take(1);
        if (!bit) return std::nullopt;
        if (*bit) {
            FIntrepidNetworkGUID station;
            if (!in.guid(station)) return std::nullopt;
            out.station = station;
        }
        if (!(bit = in.take(1))) return std::nullopt;
        if (*bit) {
            auto state = read_state(in);
            if (!state) return std::nullopt;
            out.state = std::move(*state);
        }
        if (!(bit = in.take(1))) return std::nullopt;
        if (*bit) {
            const auto request = in.take(3);
            if (!request) return std::nullopt;
            out.request = static_cast<uint8_t>(*request);
        }
        if (!(bit = in.take(1))) return std::nullopt;
        out.warehouse = *bit != 0;
        if (in.pos != in.end) return std::nullopt;
        return out;
    }
    /// 842 written: what the test holds the reader to.
    static BunchWriter processing_request_parameters(const ProcessingStationRequest& request) {
        BunchWriter out;
        out.write_bit(request.station.has_value());
        if (request.station) write_intrepid_guid(out, *request.station);
        out.write_bit(request.state.has_value());
        if (request.state) write_state(out, *request.state);
        out.write_bit(request.request.has_value());
        if (request.request) out.write_bits(*request.request, 3);
        out.write_bit(request.warehouse);
        return out;
    }

    /// An FGuid's A B C D as 32 lowercase hex digits, and back (nothing for
    /// anything else).
    static std::string guid_hex(const std::array<uint32_t, 4>& words) {
        static constexpr char kHex[] = "0123456789abcdef";
        std::string out;
        for (const auto word : words)
            for (int shift = 28; shift >= 0; shift -= 4) out.push_back(kHex[(word >> shift) & 0xF]);
        return out;
    }
    static std::optional<std::array<uint32_t, 4>> guid_words(const std::string& hex) {
        if (hex.size() != 32) return std::nullopt;
        std::array<uint32_t, 4> words{};
        for (size_t i = 0; i < 32; ++i) {
            const char c = hex[i];
            uint32_t nibble;
            if (c >= '0' && c <= '9') nibble = static_cast<uint32_t>(c - '0');
            else if (c >= 'a' && c <= 'f') nibble = static_cast<uint32_t>(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') nibble = static_cast<uint32_t>(c - 'A' + 10);
            else return std::nullopt;
            words[i / 8] = (words[i / 8] << 4) | nibble;
        }
        return words;
    }

private:
    static void write_selection(BunchWriter& out, const StationCraftResourceSelection& selection) {
        out.write_uint64(selection.item);
        out.write_int32(static_cast<int32_t>(selection.costs.size()));
        for (const auto& cost : selection.costs) {
            out.write_uint8(cost.rarity);
            out.write_int32(cost.count);
            out.write_uint32(cost.from_warehouse ? 1 : 0);
        }
    }
    static std::optional<StationCraftResourceSelection> read_selection(craft_wire::Reader& in) {
        StationCraftResourceSelection selection;
        const auto item = in.take(64);
        const auto costs = in.count32(1024);
        if (!item || !costs) return std::nullopt;
        selection.item = *item;
        for (uint32_t c = 0; c < *costs; ++c) {
            const auto rarity = in.take(8), amount = in.take(32), warehouse = in.take(32);
            if (!rarity || !amount || !warehouse || *warehouse > 1) return std::nullopt;
            selection.costs.push_back({static_cast<uint8_t>(*rarity), static_cast<int32_t>(static_cast<uint32_t>(*amount)),
                                       *warehouse != 0});
        }
        return selection;
    }
    static void write_item(BunchWriter& out, const PlainItemWireState& item) {
        const auto written = ItemInstanceCodec::encode_plain(item);
        out.write_bit_range(written.data(), 0, written.bit_pos());
    }
};

}  // namespace aoc::protocol::emit
