#include "features/plots/wire/construction_codec.h"
#include "world/game_clock.h"

#include <stdexcept>

namespace aoc::protocol::emit {

namespace {
// An int64 parameter is omitted while it is zero (rpc_parameters.h), as 216's BuildStateTimeEnd...Expansion are in f800.
void int64_or_skip(RpcParameterWriter& w, int64_t value) {
    if (value != 0) w.int64(static_cast<uint64_t>(value));
    else w.skipped();
}
// An enum parameter: 4 bits, omitted while it is 0 (EBuildingState_MAX 8 and EAoCExpansionState_MAX 11 -> 4 bits).
void enum4_or_skip(BunchWriter& out, RpcParameterWriter& w, uint8_t value) {
    if (value == 0) { w.skipped(); return; }
    out.write_bit(1);
    out.write_bits(value, 4);
}
}  // namespace

BunchWriter ConstructionCodec::ic_update(const FIntrepidNetworkGUID& ic, uint32_t status,
                                         bool clear_interacting_player) {
    BunchWriter body;
    body.write_bit(0);  // no checksum
    body.write_sip(3);  // h3 InputEffectStatuses (kInputEffectStatusesHandle)
    body.write_uint16(4);  // ArrayNum, as InteractableChannelCodec's own fixtures
    body.write_sip(1);  // [0].InputEffectStatus
    body.write_uint32(status);
    if (clear_interacting_player) {
        body.write_sip(3);  // [0].InteractingPlayer, the null guid
        write_intrepid_guid(body, FIntrepidNetworkGUID{});
    }
    body.write_sip(0);  // end of the array element
    body.write_sip(0);  // end of the rep layout
    BunchWriter out;
    append_component_block(out, body, ic.ObjectId, /*rep_layout=*/true, ic.ServerId, ic.Randomizer);
    return out;
}

BunchWriter ConstructionCodec::ic_end(const FIntrepidNetworkGUID& ic, uint32_t status,
                                      const FIntrepidNetworkGUID& pawn, const StateMap& visible) {
    InteractableState state;
    state.effect_count = 4;
    state.effect_statuses[0].status = status;
    state.effect_statuses[0].interacting_player = pawn;
    state.channeling = std::vector<std::array<uint32_t, 4>>{};  // h9 emptied (f786: 32 bits)
    state.visible = visible;
    BunchWriter out;
    append_component_block(out, NpcInteractableCodec::write(state), ic.ObjectId, /*rep_layout=*/true, ic.ServerId,
                           ic.Randomizer);
    return out;
}

Callout ConstructionCodec::reputation_gained_callout(std::string_view node_name, int64_t amount, uint64_t creation_ticks,
                                                     const std::array<uint32_t, 4>& key) {
    Callout callout;
    callout.type = 3;           // deliver_mining f792: CalloutType 3
    callout.chat_category = 48;  // ChatCategory 48
    callout.localized_table = "Node";
    callout.localized_key = "ReputationGained";
    callout.format_args = {{"ReputationAmount", std::to_string(amount)}, {"NodeName", std::string(node_name)}};
    callout.creation_ticks = creation_ticks;
    callout.key = key;
    return callout;
}

BunchWriter ConstructionCodec::progress(const BuildingConstructionProgress& reply) {
    BunchWriter out;
    RpcParameterWriter w(out);
    int64_or_skip(w, reply.node);
    int64_or_skip(w, reply.plot);
    enum4_or_skip(out, w, reply.building_state);
    int64_or_skip(w, aoc::world::GameClock::to_client_whole(reply.building_state_time_end));
    int64_or_skip(w, aoc::world::GameClock::to_client_whole(reply.project_time_end));
    int64_or_skip(w, reply.expansion_slot);
    int64_or_skip(w, reply.expansion);
    enum4_or_skip(out, w, reply.expansion_state);
    if (reply.progress.empty()) {
        w.skipped();
    } else {
        w.array(reply.progress, [](BunchWriter& b, const NodeSummaryContribution& c) {
            b.write_uint64(static_cast<uint64_t>(c.resource));
            b.write_uint32(c.quantity);
        });
    }
    return out;
}

BunchWriter ConstructionCodec::item_feed(int64_t node, int64_t plot, int64_t building, int64_t item) {
    BunchWriter out;
    RpcParameterWriter w(out);
    int64_or_skip(w, node);
    int64_or_skip(w, plot);
    int64_or_skip(w, building);
    int64_or_skip(w, item);
    return out;
}

BunchWriter ConstructionCodec::contribution_window(const ContributionWindow& window) {
    BunchWriter out;
    RpcParameterWriter w(out);
    w.structure([&](BunchWriter& b) { write_intrepid_guid(b, window.npc); });  // object reference, as do_interact
    int64_or_skip(w, window.node);
    int64_or_skip(w, window.plot);
    int64_or_skip(w, window.building);
    int64_or_skip(w, aoc::world::GameClock::to_client_whole(window.end_time));
    if (window.cost_ids.empty()) {
        w.skipped();
    } else {
        w.array(window.cost_ids, [](BunchWriter& b, int64_t id) { b.write_uint64(static_cast<uint64_t>(id)); });
    }
    return out;
}

std::optional<ConstructionCodec::ContributionWindow> ConstructionCodec::read_contribution_window(
    const uint8_t* data, size_t bit_count, size_t pos) {
    try {
        RpcParameterReader in(data, bit_count, pos);
        ContributionWindow out;
        if (in.present()) {
            size_t p = in.position();
            out.npc = read_intrepid_guid(data, (bit_count + 7) / 8, p);
            in = RpcParameterReader(data, bit_count, p);
        }
        out.node = static_cast<int64_t>(in.int64().value_or(0));
        out.plot = static_cast<int64_t>(in.int64().value_or(0));
        out.building = static_cast<int64_t>(in.int64().value_or(0));
        out.end_time = aoc::world::GameClock::from_client_whole(static_cast<int64_t>(in.int64().value_or(0)));
        if (const auto count = in.array_count())
            for (uint16_t i = 0; i < *count; ++i) out.cost_ids.push_back(static_cast<int64_t>(in.leaf(64)));
        return out;
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

BunchWriter ConstructionCodec::do_interact(const FIntrepidNetworkGUID& source,
                                           const FIntrepidNetworkGUID& interactable) {
    BunchWriter out;
    out.write_bit(1);
    write_intrepid_guid(out, source);
    out.write_bit(1);
    write_intrepid_guid(out, interactable);
    out.write_bit(0);  // ZoneID at its default
    return out;
}

std::optional<BuildingProgressRequest> ConstructionCodec::read_progress_request(const uint8_t* data,
                                                                                size_t bit_count, size_t pos) {
    try {
        RpcParameterReader in(data, bit_count, pos);
        BuildingProgressRequest out;
        out.node = static_cast<int64_t>(in.int64().value_or(0));
        out.plot = static_cast<int64_t>(in.int64().value_or(0));
        return out;
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

}  // namespace aoc::protocol::emit
