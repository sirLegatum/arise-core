#include "features/nodes/wire/node_summary_codec.h"

#include "protocol/emit/chat_message_codec.h"
#include "world/game_clock.h"

#include <cmath>
#include <limits>
#include <stdexcept>

namespace aoc::protocol::emit {

BunchWriter NodeSummaryCodec::encode(const NodeSummary& summary) {
    BunchWriter out;
    RpcParameterWriter(out).structure([&](BunchWriter& w) {
        w.write_uint64(static_cast<uint64_t>(summary.node));
        w.write_uint64(static_cast<uint64_t>(summary.layout));
        w.write_int32(summary.node_level);
        w.write_bits(summary.culture, 4);
        plot_overview(w, summary.plots);
        write_available_wars(w, summary.available_wars); // AvailableWars: TArray<int64>, the node's war tokens
        write_skill_points(w, summary.node_skill_points); // NodeSkillPoints: TArray<FSkillPointContainer>
        w.write_uint64(static_cast<uint64_t>(summary.time_until_next_maintenance));
        // FString: an empty one is SaveNum 0 only (32 bits), item_storage_codec.h:70-71's
        // convention -- NOT write_fstring_ansi(""), which writes 40 bits; ChatMessageCodec::write_fstring
        // does that, and the UTF-16 form for anything that is not ASCII.
        ChatMessageCodec::write_fstring(w, summary.mayor_message); // MayorMessage
        w.write_uint64(static_cast<uint64_t>(summary.next_mayor_message_edit_time));
        w.write_bits(summary.current_node_essence, 8); // CurrentNodeEssence
        w.write_bits(summary.max_node_essence, 8); // MaxNodeEssence
        w.write_bits(summary.active_relic_slots, 8); // ActiveRelicSlots
        write_relic_instances(w, summary.relic_instances); // RelicInstances: TArray<FRelicInstance>
        write_charges_on_cooldown(w, summary.war_declaration_charges_on_cooldown); // WarDeclarationChargesOnCooldown: TArray<int64>
    });
    return out;
}

std::optional<int64_t> NodeSummaryCodec::requested_node(const uint8_t* data, size_t bit_count, size_t position) {
    try {
        RpcParameterReader reader(data, bit_count, position);
        const auto value = reader.int64();
        return value ? static_cast<int64_t>(*value) : int64_t{0};
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

std::optional<TakeNodeRelicActionRequest> NodeSummaryCodec::decode_take_node_relic_action(
    const uint8_t* data, size_t bit_count, size_t position) {
    try {
        RpcParameterReader reader(data, bit_count, position);
        TakeNodeRelicActionRequest req;
        if (const auto node = reader.int64()) req.node_id = static_cast<int64_t>(*node);
        if (reader.present()) {
            req.relic_guid_a = static_cast<uint32_t>(reader.leaf(32));
            req.relic_guid_b = static_cast<uint32_t>(reader.leaf(32));
            req.relic_guid_c = static_cast<uint32_t>(reader.leaf(32));
            req.relic_guid_d = static_cast<uint32_t>(reader.leaf(32));
        }
        if (reader.present()) {
            req.slot = static_cast<uint8_t>(reader.leaf(8));
        } else {
            req.slot = 0;
        }
        return req;
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

std::optional<GMAddActiveRelicSlotsRequest> NodeSummaryCodec::decode_gm_add_active_relic_slots(
    const uint8_t* data, size_t bit_count, size_t position) {
    try {
        RpcParameterReader reader(data, bit_count, position);
        GMAddActiveRelicSlotsRequest req;
        if (const auto node = reader.int64()) req.node_id = static_cast<int64_t>(*node);
        if (const auto amt = reader.int32()) req.amount = *amt;
        return req;
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

std::optional<GMGiveNodeARelicRequest> NodeSummaryCodec::decode_gm_give_node_a_relic(
    const uint8_t* data, size_t bit_count, size_t position) {
    try {
        RpcParameterReader reader(data, bit_count, position);
        GMGiveNodeARelicRequest req;
        if (const auto node = reader.int64()) req.node_id = static_cast<int64_t>(*node);
        if (const auto item = reader.int64()) req.item_record_id = static_cast<int64_t>(*item);
        req.force = reader.boolean();
        return req;
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

std::optional<GMRemoveRelicTypeRequest> NodeSummaryCodec::decode_gm_remove_relic_type(
    const uint8_t* data, size_t bit_count, size_t position) {
    try {
        RpcParameterReader reader(data, bit_count, position);
        GMRemoveRelicTypeRequest req;
        if (const auto node = reader.int64()) req.node_id = static_cast<int64_t>(*node);
        if (const auto relic = reader.int64()) req.relic_id = static_cast<int64_t>(*relic);
        return req;
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

void NodeSummaryCodec::plot_overview(BunchWriter& w, const std::vector<NodeSummaryPlot>& plots) {
    if (plots.size() > 0xFFFF) throw std::invalid_argument("Too many plots for one PlotOverview");
    w.write_uint16(static_cast<uint16_t>(plots.size()));
    for (const auto& plot : plots) {
        w.write_uint64(static_cast<uint64_t>(plot.plot));
        w.write_uint64(static_cast<uint64_t>(plot.building));
        w.write_bits(plot.state, 4);
        w.write_uint64(static_cast<uint64_t>(aoc::world::GameClock::to_client_whole(plot.building_time_end)));
        write_contributions(w, plot.building_contribution);
        write_contributions(w, plot.expansion_contribution);
        w.write_bits(plot.expansion_state, 4);
        w.write_uint64(static_cast<uint64_t>(plot.in_progress_expansion_id));
        w.write_uint64(static_cast<uint64_t>(aoc::world::GameClock::to_client_whole(plot.expansion_project_time_end)));
        if (plot.purchased_expansions.size() > 0xFFFF)
            throw std::invalid_argument("Too many purchased ranks for one plot");
        w.write_uint16(static_cast<uint16_t>(plot.purchased_expansions.size()));
        for (const auto& purchased : plot.purchased_expansions) {
            w.write_uint64(static_cast<uint64_t>(purchased.rank));
            w.write_uint64(kSkillTreeRankTypeId);
            w.write_bit(1); w.write_sip(0); // FName NAME_None
        }
        w.write_uint32(plot.project_yes_votes);
        w.write_uint32(plot.project_total_votes);
        w.write_bit(plot.has_requester_voted ? 1 : 0);
    }
}

void NodeSummaryCodec::write_available_wars(BunchWriter& w, const std::vector<int64_t>& wars) {
    if (wars.size() > 0xFFFF) throw std::invalid_argument("Too many war tokens for one node summary");
    w.write_uint16(static_cast<uint16_t>(wars.size()));
    for (const auto war : wars) w.write_uint64(static_cast<uint64_t>(war));
}

void NodeSummaryCodec::write_charges_on_cooldown(BunchWriter& w, const std::vector<int64_t>& expirations) {
    if (expirations.size() > 0xFFFF) throw std::invalid_argument("Too many war charges on cooldown for one node summary");
    w.write_uint16(static_cast<uint16_t>(expirations.size()));
    for (const auto at : expirations) w.write_uint64(static_cast<uint64_t>(at));
}

void NodeSummaryCodec::write_skill_points(BunchWriter& w, const std::vector<NodeSummarySkillPoints>& points) {
    if (points.size() > 0xFFFF) throw std::invalid_argument("Too many skill point types for one node summary");
    w.write_uint16(static_cast<uint16_t>(points.size()));
    for (const auto& point : points) {
        w.write_uint64(static_cast<uint64_t>(point.type));
        w.write_uint64(kSkillPointTypeTypeId);
        w.write_bit(1); w.write_sip(0); // FName NAME_None
        w.write_int32(point.quantity);
    }
}

void NodeSummaryCodec::write_relic_instances(BunchWriter& w, const std::vector<NodeSummaryRelicInstance>& items) {
    if (items.size() > 0xFFFF) throw std::invalid_argument("Too many relics for one node summary");
    w.write_uint16(static_cast<uint16_t>(items.size()));
    for (const auto& item : items) {
        w.write_uint64(static_cast<uint64_t>(item.relic_record_id));
        w.write_uint32(item.relic_guid_a);
        w.write_uint32(item.relic_guid_b);
        w.write_uint32(item.relic_guid_c);
        w.write_uint32(item.relic_guid_d);
        w.write_double(aoc::world::GameClock::to_client(item.relic_expiration_in_sync_time));
        w.write_uint64(static_cast<uint64_t>(item.relic_expiration_time_ticks));
        w.write_uint64(static_cast<uint64_t>(item.node_id));
        w.write_bit(item.is_relic_active ? 1 : 0);
        w.write_uint8(item.slot_occupied);
        w.write_uint64(static_cast<uint64_t>(item.activation_cooldown_timestamp));
        w.write_uint32(item.spawn_actor_guid_a);
        w.write_uint32(item.spawn_actor_guid_b);
        w.write_uint32(item.spawn_actor_guid_c);
        w.write_uint32(item.spawn_actor_guid_d);
        w.write_uint32(item.spawn_relic_guid_a);
        w.write_uint32(item.spawn_relic_guid_b);
        w.write_uint32(item.spawn_relic_guid_c);
        w.write_uint32(item.spawn_relic_guid_d);
        w.write_uint64(static_cast<uint64_t>(item.spawn_relic_item_record_guid));
        w.write_double(item.spawn_location_x);
        w.write_double(item.spawn_location_y);
        w.write_double(item.spawn_location_z);
        // CL439850 protocol-ref -> protocol-ref: each axis has a flag and an
        // optional raw16 compressed angle, interleaved. The native oracle
        // executes that routine (docs/node-relic-wire.md), including nonzero axes.
        for (const double degrees : {item.spawn_rotation_pitch, item.spawn_rotation_yaw, item.spawn_rotation_roll}) {
            if (!std::isfinite(degrees)) throw std::invalid_argument("Non-finite relic spawn rotation");
            // protocol-ref-protocol-ref: native RoundToInt64 uses the doubled
            // scale, adds 0.5, rounds to nearest, then arithmetic-shifts by one.
            const double rounded = std::nearbyint(degrees * (65536.0 / 180.0) + 0.5);
            const double min_integer = static_cast<double>(std::numeric_limits<int64_t>::min());
            if (rounded < min_integer || rounded >= -min_integer)
                throw std::invalid_argument("Relic spawn rotation is out of range");
            const auto angle = static_cast<uint16_t>(static_cast<int64_t>(rounded) >> 1);
            w.write_bit(angle != 0);
            if (angle) w.write_uint16(angle);
        }
        ChatMessageCodec::write_fstring(w, item.context_information);
    }
}

void NodeSummaryCodec::write_contributions(BunchWriter& w, const std::vector<NodeSummaryContribution>& items) {
    if (items.size() > 0xFFFF) throw std::invalid_argument("Too many contributions for one plot");
    w.write_uint16(static_cast<uint16_t>(items.size()));
    for (const auto& item : items) {
        w.write_uint64(static_cast<uint64_t>(item.resource));
        w.write_uint32(item.quantity);
    }
}

}  // namespace aoc::protocol::emit
