#include "features/commissions/wire/mayor_commission_codec.h"

#include "protocol/emit/rpc_parameters.h"
#include "protocol/wire/ue5_primitives.h"
#include "world/game_clock.h"

#include <limits>
#include <stdexcept>

namespace aoc::protocol::emit {

namespace {

struct Reader {
    const uint8_t* data;
    size_t bit_count;
    size_t pos;
    uint64_t bits(int n) {
        if (pos + static_cast<size_t>(n) > bit_count) throw std::invalid_argument("Commission parameter truncated");
        return ue5::read_bits(data, (bit_count + 7) / 8, pos, n);
    }
    // A count bounded by the bits left: every element is at least `element_bits` wide.
    size_t count(int width, size_t element_bits) {
        const auto n = bits(width);
        if (n > (bit_count - pos) / element_bits) throw std::invalid_argument("Commission count exceeds the payload");
        return static_cast<size_t>(n);
    }
    WireGuid guid() {
        WireGuid g;
        for (auto& word : g) word = static_cast<uint32_t>(bits(32));
        return g;
    }
};

// Smallest wire size of each element, for Reader::count.
constexpr size_t kMinItemBits = 1;           // the present bit
constexpr size_t kAmountBits = 64 + 64 + 32;
constexpr size_t kIdBits = 64 + 64;
constexpr size_t kGuidBits = 128;

void write_guid(BunchWriter& out, const WireGuid& guid) {
    for (const auto word : guid) out.write_uint32(word);
}

void write_count(BunchWriter& out, size_t n, size_t max) {
    if (n > max) throw std::invalid_argument("Too many commission entries");
    out.write_bits(n, max == 0xFFFF ? 16 : 32);
}

void write_reward(BunchWriter& out, const RewardInstance& reward) {
    write_count(out, reward.items.size(), std::numeric_limits<int32_t>::max());
    for (const auto& item : reward.items) {
        const auto encoded = ItemInstanceCodec::encode_plain(item);
        out.write_bit_range(encoded.data(), 0, encoded.bit_pos());
    }
    out.write_int32(reward.node_experience);
    out.write_int32(reward.guild_experience);
    for (const auto* amounts : {&reward.experience, &reward.currency}) {
        write_count(out, amounts->size(), std::numeric_limits<int32_t>::max());
        for (const auto& entry : *amounts) {
            out.write_uint64(entry.id.guid);
            out.write_uint64(entry.id.type);
            out.write_int32(entry.amount);
        }
    }
    write_count(out, reward.sources.size(), std::numeric_limits<int32_t>::max());
    for (const auto& id : reward.sources) {
        out.write_uint64(id.guid);
        out.write_uint64(id.type);
    }
}

RewardInstance read_reward(Reader& in) {
    RewardInstance reward;
    const auto items = in.count(32, kMinItemBits);
    for (size_t i = 0; i < items; ++i) {
        auto item = ItemInstanceCodec::decode_plain(in.data, in.bit_count, in.pos);
        if (!item) throw std::invalid_argument("Absent reward item");
        reward.items.push_back(std::move(*item));
    }
    reward.node_experience = static_cast<int32_t>(in.bits(32));
    reward.guild_experience = static_cast<int32_t>(in.bits(32));
    for (auto* amounts : {&reward.experience, &reward.currency}) {
        const auto n = in.count(32, kAmountBits);
        for (size_t i = 0; i < n; ++i) {
            RewardAmount entry;
            entry.id.guid = in.bits(64);
            entry.id.type = in.bits(64);
            entry.amount = static_cast<int32_t>(in.bits(32));
            amounts->push_back(entry);
        }
    }
    const auto sources = in.count(32, kIdBits);
    for (size_t i = 0; i < sources; ++i) {
        RewardObjectId id;
        id.guid = in.bits(64);
        id.type = in.bits(64);
        reward.sources.push_back(id);
    }
    return reward;
}

}  // namespace

BunchWriter MayorCommissionCodec::hand_reply(const NodeMayorCommissionData& data) {
    BunchWriter out;
    RpcParameterWriter(out).structure([&](BunchWriter& w) {
        w.write_uint64(static_cast<uint64_t>(data.node));
        write_count(w, data.hand.size(), 0xFFFF);
        for (const auto& entry : data.hand) {
            w.write_uint64(entry.record);
            write_reward(w, entry.reward);
        }
        write_count(w, data.active.size(), 0xFFFF);
        for (const auto& active : data.active) {
            write_guid(w, active.instance_guid);
            w.write_uint64(active.record);
            w.write_uint64(static_cast<uint64_t>(aoc::world::GameClock::to_client_whole(active.expiration_time)));
            w.write_uint64(active.target_node);
            write_count(w, active.characters_completed.size(), 0xFFFF);
            for (const auto& character : active.characters_completed) write_guid(w, character);
            w.write_int32(active.completions);
            w.write_bit(active.supercharged);
            write_reward(w, active.reward);
        }
        write_count(w, data.cooling.size(), 0xFFFF);
        for (const auto& cooling : data.cooling) {
            w.write_uint64(cooling.record);
            w.write_uint64(static_cast<uint64_t>(aoc::world::GameClock::to_client_whole(cooling.cooldown_time_end)));
            w.write_bit(cooling.completed);
            w.write_bit(cooling.acknowledged);
        }
        w.write_int32(data.slot_count);
    });
    return out;
}

std::optional<NodeMayorCommissionData> MayorCommissionCodec::read_hand_reply(const uint8_t* data, size_t bit_count, size_t pos) {
    try {
        Reader in{data, bit_count, pos};
        NodeMayorCommissionData out;
        if (in.bits(1) == 0) return in.pos == bit_count ? std::optional(out) : std::nullopt;
        out.node = static_cast<int64_t>(in.bits(64));
        const auto hand = in.count(16, 64);
        for (size_t i = 0; i < hand; ++i) {
            MayorHandEntry entry;
            entry.record = in.bits(64);
            entry.reward = read_reward(in);
            out.hand.push_back(std::move(entry));
        }
        const auto active = in.count(16, kGuidBits);
        for (size_t i = 0; i < active; ++i) {
            MayorActiveCommission entry;
            entry.instance_guid = in.guid();
            entry.record = in.bits(64);
            entry.expiration_time = aoc::world::GameClock::from_client_whole(static_cast<int64_t>(in.bits(64)));
            entry.target_node = in.bits(64);
            const auto characters = in.count(16, kGuidBits);
            for (size_t c = 0; c < characters; ++c) entry.characters_completed.push_back(in.guid());
            entry.completions = static_cast<int32_t>(in.bits(32));
            entry.supercharged = in.bits(1) != 0;
            entry.reward = read_reward(in);
            out.active.push_back(std::move(entry));
        }
        const auto cooling = in.count(16, 64 + 64 + 2);
        for (size_t i = 0; i < cooling; ++i) {
            MayorCoolingCommission entry;
            entry.record = in.bits(64);
            entry.cooldown_time_end = aoc::world::GameClock::from_client_whole(static_cast<int64_t>(in.bits(64)));
            entry.completed = in.bits(1) != 0;
            entry.acknowledged = in.bits(1) != 0;
            out.cooling.push_back(entry);
        }
        out.slot_count = static_cast<int32_t>(in.bits(32));
        if (in.pos != bit_count) return std::nullopt;
        return out;
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

BunchWriter MayorCommissionCodec::commission_list(int64_t node, const std::vector<MayoralCommissionClientData>& commissions) {
    BunchWriter out;
    RpcParameterWriter(out)
        .array(commissions,
               [](BunchWriter& w, const MayoralCommissionClientData& c) {
                   // FMayoralCommissionClientData property order, client type layout.
                   w.write_uint64(c.record);
                   write_guid(w, c.instance_guid);
                   w.write_bit(c.supercharged);
                   w.write_int32(c.completions);
                   w.write_bit(c.player_already_completed);
                   w.write_uint64(static_cast<uint64_t>(aoc::world::GameClock::to_client_whole(c.expiration)));
                   write_reward(w, c.reward);
               })
        .int64(static_cast<uint64_t>(node));
    return out;
}

std::optional<MayoralCommissionList> MayorCommissionCodec::read_commission_list(const uint8_t* data, size_t bit_count, size_t pos) {
    try {
        Reader in{data, bit_count, pos};
        MayoralCommissionList out;
        if (in.bits(1) != 0) {
            // Every element is at least its fixed leaves wide: 64 + 128 + 1 + 32 + 1 + 64 + the reward's five counts.
            const auto n = in.count(16, 64 + kGuidBits + 1 + 32 + 1 + 64 + 5 * 32);
            for (size_t i = 0; i < n; ++i) {
                MayoralCommissionClientData c;
                c.record = in.bits(64);
                c.instance_guid = in.guid();
                c.supercharged = in.bits(1) != 0;
                c.completions = static_cast<int32_t>(in.bits(32));
                c.player_already_completed = in.bits(1) != 0;
                c.expiration = aoc::world::GameClock::from_client_whole(static_cast<int64_t>(in.bits(64)));
                c.reward = read_reward(in);
                out.commissions.push_back(std::move(c));
            }
        }
        if (in.bits(1) != 0) out.node = static_cast<int64_t>(in.bits(64));
        if (in.pos != bit_count) return std::nullopt;
        return out;
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

std::optional<uint64_t> MayorCommissionCodec::read_purchase(const uint8_t* data, size_t bit_count, size_t pos) {
    try {
        Reader in{data, bit_count, pos};
        uint64_t record = 0;
        if (in.bits(1) != 0) record = in.bits(64);
        if (in.pos != bit_count) return std::nullopt;
        return record;
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

BunchWriter MayorCommissionCodec::purchase_request(uint64_t record) {
    BunchWriter out;
    out.write_bit(1);
    out.write_uint64(record);
    return out;
}

BunchWriter MayorCommissionCodec::activate_request(const WireGuid& instance_guid) {
    BunchWriter out;
    out.write_bit(1);
    write_guid(out, instance_guid);
    return out;
}

}  // namespace aoc::protocol::emit
