#include "features/crafting/wire/craft_item_state_codec.h"

#include "protocol/emit/guid_hex.h"
#include "protocol/emit/rpc_parameters.h"
#include "world/game_clock.h"
#include "protocol/wire/ue5_primitives.h"

#include <bit>
#include <cstdio>
#include <stdexcept>
#include <utility>

namespace aoc::protocol::emit {

namespace {

struct In {
    const uint8_t* data;
    size_t end;
    size_t& pos;
    uint64_t bits(int n) {
        if (pos + static_cast<size_t>(n) > end) throw std::invalid_argument("CraftItemState truncated");
        return ue5::read_bits(data, (end + 7) / 8, pos, n);
    }
    bool bit() { return bits(1) != 0; }
    uint32_t u32() { return static_cast<uint32_t>(bits(32)); }
    uint64_t u64() { return bits(64); }
    uint32_t count(uint32_t max, const char* what) {
        const auto n = u32();
        if (n > max) throw std::invalid_argument(std::string("Too many ") + what + " in a CraftItemState");
        return n;
    }
    void empty_array(const char* what) {
        if (u32() != 0) throw std::invalid_argument(std::string("Unsupported CraftItemState ") + what);
    }
    std::string guid() {
        const uint32_t a = u32(), b = u32(), c = u32(), d = u32();  // wire order
        return GuidHex::format({a, b, c, d});
    }
    std::string fstring() {
        const auto length = static_cast<int32_t>(u32());
        if (length == 0) return {};
        const bool wide = length < 0;
        const uint32_t units = static_cast<uint32_t>(wide ? -static_cast<int64_t>(length) : length);
        if (units > 512) throw std::invalid_argument("Tag string too long in a CraftItemState");
        std::string text;
        for (uint32_t i = 0; i < units; ++i) {
            const auto unit = bits(wide ? 16 : 8);
            if (unit) text.push_back(static_cast<char>(unit & 0xFF));
        }
        return text;
    }
};

void write_selection(BunchWriter& out, const CraftResourceSelection& selection) {
    out.write_uint64(selection.record_id);
    out.write_uint32(static_cast<uint32_t>(selection.rarities.size()));
    for (const auto& entry : selection.rarities) {
        out.write_uint8(entry.rarity);
        out.write_int32(entry.count);
        out.write_uint32(entry.from_warehouse ? 1 : 0);
    }
}

CraftResourceSelection read_selection(In& in) {
    CraftResourceSelection selection;
    selection.record_id = in.u64();
    const auto rarities = in.count(CraftItemStateCodec::kMaxRarities, "rarities");
    for (uint32_t j = 0; j < rarities; ++j) {
        CraftRarityCount entry;
        entry.rarity = static_cast<uint8_t>(in.bits(8));
        entry.count = static_cast<int32_t>(in.u32());
        entry.from_warehouse = in.u32() != 0;
        selection.rarities.push_back(entry);
    }
    return selection;
}

void write_fstring(BunchWriter& out, const std::string& text) {
    if (text.empty()) {
        out.write_int32(0);
        return;
    }
    out.write_int32(static_cast<int32_t>(text.size() + 1));
    for (const char c : text) out.write_uint8(static_cast<uint8_t>(c));
    out.write_uint8(0);
}

FIntrepidNetworkGUID read_station(In& in) {
    FIntrepidNetworkGUID station;
    station.ObjectId = in.u64();  // write_intrepid_guid: low word, high word, ServerId, Randomizer
    station.ServerId = in.u32();
    station.Randomizer = in.u32();
    return station;
}

}  // namespace

void CraftItemStateCodec::write_state(BunchWriter& out, const CraftItemState& state) {
    const bool complete = state.status == CraftItemState::kComplete;
    out.write_uint64(state.recipe_id);
    out.write_uint64(state.sub_recipe_id);
    out.write_double(state.start_time);
    out.write_float(state.duration);
    out.write_int32(state.quantity);
    out.write_uint32(static_cast<uint32_t>(state.general.size()));
    for (const auto& selection : state.general) write_selection(out, selection);
    out.write_uint32(0);  // FlexibleResources
    out.write_uint32(static_cast<uint32_t>(state.tags.size()));
    for (const auto& tag : state.tags) {
        out.write_uint32(static_cast<uint32_t>(tag.resources.size()));
        for (const auto& selection : tag.resources) write_selection(out, selection);
        out.write_uint32(static_cast<uint32_t>(tag.tags.size()));
        for (const auto& text : tag.tags) write_fstring(out, text);
    }
    GuidHex::write(out, state.client_transaction_id);
    GuidHex::write(out, state.craft_id);
    out.write_uint8(state.status);
    out.write_uint32(0);  // FuelItems
    if (complete) {
        out.write_uint32(static_cast<uint32_t>(state.xp_rolls.size()));
        for (const auto& roll : state.xp_rolls) {
            out.write_uint64(roll.guid);
            out.write_uint64(roll.type_id);
            out.write_uint64(static_cast<uint64_t>(roll.xp));
        }
        out.write_uint32(static_cast<uint32_t>(state.item_rolls.size()));
        for (const auto& item : state.item_rolls) {
            const auto wire = ItemInstanceCodec::encode_plain(item);
            out.write_bit_range(wire.data(), 0, wire.bit_pos());
        }
        out.write_int32(state.node_xp);
        out.write_int32(state.guild_xp);
        out.write_int32(state.player_level_at_queue);
    }
    out.write_uint32(state.uses_exact_items ? 1 : 0);
    out.write_uint8(state.trailing_byte);
}

CraftItemState CraftItemStateCodec::read_state(const uint8_t* data, size_t end, size_t& pos) {
    In in{data, end, pos};
    CraftItemState state;
    state.recipe_id = in.u64();
    state.sub_recipe_id = in.u64();
    state.start_time = std::bit_cast<double>(in.u64());
    state.duration = std::bit_cast<float>(in.u32());
    state.quantity = static_cast<int32_t>(in.u32());
    const auto general = in.count(kMaxGeneral, "general resources");
    for (uint32_t i = 0; i < general; ++i) state.general.push_back(read_selection(in));
    in.empty_array("flexible resources");
    const auto tags = in.count(kMaxGeneral, "tag resources");
    for (uint32_t i = 0; i < tags; ++i) {
        StartCraftTagSelection tag;
        const auto resources = in.count(kMaxTagResources, "tag resource entries");
        for (uint32_t r = 0; r < resources; ++r) tag.resources.push_back(read_selection(in));
        const auto texts = in.count(kMaxGeneral, "tag strings");
        for (uint32_t t = 0; t < texts; ++t) tag.tags.push_back(in.fstring());
        state.tags.push_back(std::move(tag));
    }
    state.client_transaction_id = in.guid();
    state.craft_id = in.guid();
    state.status = static_cast<uint8_t>(in.bits(8));
    in.empty_array("fuel items");
    if (state.status == CraftItemState::kComplete) {
        const auto xp = in.count(kMaxRolls, "xp rolls");
        for (uint32_t i = 0; i < xp; ++i) {
            CraftXpRoll roll;
            roll.guid = in.u64();
            roll.type_id = in.u64();
            roll.xp = static_cast<int64_t>(in.u64());
            state.xp_rolls.push_back(roll);
        }
        const auto items = in.count(kMaxRolls, "item rolls");
        for (uint32_t i = 0; i < items; ++i) {
            auto item = ItemInstanceCodec::decode_plain(data, end, pos);
            if (!item) throw std::invalid_argument("Empty item roll in a CraftItemState");
            state.item_rolls.push_back(std::move(*item));
        }
        state.node_xp = static_cast<int32_t>(in.u32());
        state.guild_xp = static_cast<int32_t>(in.u32());
        state.player_level_at_queue = static_cast<int32_t>(in.u32());
    }
    state.uses_exact_items = in.u32() != 0;
    state.trailing_byte = static_cast<uint8_t>(in.bits(8));
    return state;
}

BunchWriter CraftItemStateCodec::update_ui(const FIntrepidNetworkGUID& station, const std::vector<CraftItemState>& states) {
    BunchWriter out;
    out.write_bit(1);
    write_intrepid_guid(out, station);
    RpcParameterWriter writer(out);
    if (states.empty()) writer.skipped();
    // write_state also encodes the stored job (ProcessingJobStore) in Unix seconds; the client reads its own clock.
    else writer.array(states, [](BunchWriter& w, CraftItemState state) {
        state.start_time = aoc::world::GameClock::to_client(state.start_time);
        write_state(w, state);
    });
    return out;
}

std::vector<CraftItemState> CraftItemStateCodec::read_update_ui(const uint8_t* data, size_t end, size_t pos,
                                                                FIntrepidNetworkGUID* station) {
    In in{data, end, pos};
    if (in.bit()) {
        const auto guid = read_station(in);
        if (station) *station = guid;
    }
    std::vector<CraftItemState> states;
    if (in.bit()) {
        const auto count = static_cast<uint32_t>(in.bits(16));
        for (uint32_t i = 0; i < count; ++i) {
            states.push_back(read_state(data, end, pos));
            states.back().start_time = aoc::world::GameClock::from_client(states.back().start_time);
        }
    }
    if (pos != end) throw std::invalid_argument("Trailing bits after ClientUpdateCraftingStationUI parameters");
    return states;
}

ProcessingRequest CraftItemStateCodec::read_processing_request(const uint8_t* data, size_t end, size_t pos) {
    In in{data, end, pos};
    ProcessingRequest request;
    if (in.bit()) request.station = read_station(in);
    if (in.bit()) {
        request.state = read_state(data, end, pos);
        request.state.start_time = aoc::world::GameClock::from_client(request.state.start_time);
    }
    if (in.bit()) request.request_type = static_cast<uint8_t>(in.bits(3));  // EProcessingJobState_MAX = 7
    request.warehouse = in.bit();  // a bool parameter has no present bit (rpc_parameters.h)
    if (pos != end) throw std::invalid_argument("Trailing bits after ServerSendProcessingStationRequest parameters");
    return request;
}

BunchWriter CraftItemStateCodec::processing_request(const ProcessingRequest& request) {
    BunchWriter out;
    out.write_bit(1);
    write_intrepid_guid(out, request.station);
    out.write_bit(1);
    auto state = request.state;
    state.start_time = aoc::world::GameClock::to_client(state.start_time);
    write_state(out, state);
    out.write_bit(1);
    out.write_bits(request.request_type, 3);
    out.write_bit(request.warehouse);
    return out;
}

}  // namespace aoc::protocol::emit
