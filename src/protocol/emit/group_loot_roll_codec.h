#pragma once
// The group loot roll on the wire: Need / Greed / Pass over a party's mob loot (docs/mob-drops.md, "Party loot";
// world/group_loot_roll.h decides it, mob_loot.inl runs it). Every layout is retail's, SEEN in two Lance Feb 7 boss captures
// (Waterlogged Liffy, Everlasting Sower) and kept as src/protocol/tools/captured_mobloot_roll_*; test_group_loot_roll writes and
// reads them back bit for bit:
//
//   944 ServerStartGroupRollForLoot (C>S): [send][ULootComponent guid128][send][int32 Slot][send][FGuid ItemGuid] -- the client
//       asks for a roll on one slot of the open loot window (slot 0 and a zero guid omitted, as every RPC parameter at its
//       default). captured_mobloot_roll_start_944_liffy_pkt3901.
//   250 ClientRequestRollOnGroupItem (S>C): FLootItemRollData [send][TransactionId FGuid][FItemInstance][2 bits
//       EDefaultLootAllocationMethod][3 bits ELootAllocationMethod][f64 LootStartTime, synchronized seconds][f32 Lifetime].
//       captured_mobloot_roll_request_250_liffy_pkt3911: NeedGreed (2), round robin (0), 30 s.
//   827 ServerRollForItem (C>S): [send][TransactionId][send][ItemId][send][3 bits ELootRollType] -- Need (0) is the default and
//       omitted. captured_mobloot_roll_827_need_liffy_pkt4016, captured_mobloot_roll_827_greed_sower_pkt6693.
//   129 ClientCalloutPlayerRollMessage (S>C): [send][PlayerGuid][FString PlayerName][3 bits RollType][int32 RollValue]
//       [send][FItemInstance Item][bVictory]. captured_mobloot_roll_callout_129_liffy_pkt4030 (a roll as it is made, bVictory 0)
//       and captured_mobloot_roll_victory_129_liffy_pkt4119 (the winner, bVictory 1).
//
// ELootRollType: NEED 0, GREED 1, PASS 2, _MAX 4 (3 bits); EDefaultLootAllocationMethod: ROUND_ROBIN 0, FREE_FOR_ALL 1 (2 bits);
// ELootAllocationMethod: DEFAULT 0, ROLL_PASS 1, NEED_GREED 2, MASTER_LOOTER 3 (3 bits) -- client type layout.
// What the client shows for a 129 (its handler protocol-ref, SEEN in the shipping exe): bVictory "{0} won {1}"; else a zero
// PlayerGuid with RollType Pass "Everyone passed on item {0}"; else Pass "{0} selected {1} for {2}"; else "{0} selected {1} and
// rolled {2} for {3}".
#include "protocol/emit/bunch_writer.h"
#include "protocol/emit/chat_message_codec.h"
#include "protocol/emit/intrepid_netguid.h"
#include "world/game_clock.h"
#include "protocol/emit/item_instance_codec.h"
#include "protocol/wire/ue5_primitives.h"

#include <array>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <stdexcept>
#include <string>

namespace aoc::protocol::emit {

/// An FGuid as four words, the order ItemInstanceCodec and CharacterGuidCodec use.
using RollGuid = std::array<uint32_t, 4>;

/// ELootRollType.
enum class LootRollType : uint8_t { Need = 0, Greed = 1, Pass = 2 };

/// FLootItemRollData, the 250.
struct LootItemRollData {
    RollGuid transaction{};
    PlainItemWireState item;
    uint8_t default_method = 0;       // EDefaultLootAllocationMethod
    uint8_t allocation_method = 2;    // ELootAllocationMethod
    double start_time = 0;            // LootStartTime, synchronized seconds
    float lifetime = 30.0f;           // seconds
};

/// The 129: one roll, or the winner (victory).
struct PlayerRollCallout {
    RollGuid player{};                // zero with Pass: "Everyone passed"
    std::string name;
    LootRollType roll_type = LootRollType::Need;
    int32_t value = 0;
    PlainItemWireState item;
    bool victory = false;
};

/// The 944.
struct GroupRollStart {
    FIntrepidNetworkGUID loot_component;
    int32_t slot = 0;
    RollGuid item{};
};

/// The 827.
struct ItemRollChoice {
    RollGuid transaction{};
    RollGuid item{};
    LootRollType roll_type = LootRollType::Need;
};

class GroupLootRollCodec {
public:
    static constexpr int kRollTypeBits = 3;       // ELootRollType, _MAX 4
    static constexpr int kDefaultMethodBits = 2;  // EDefaultLootAllocationMethod
    static constexpr int kMethodBits = 3;         // ELootAllocationMethod

    /// The 32 lowercase hex digits of an FGuid, the form item instance ids are kept in.
    static std::string hex(const RollGuid& guid) {
        char text[33];
        std::snprintf(text, sizeof text, "%08x%08x%08x%08x", guid[0], guid[1], guid[2], guid[3]);
        return text;
    }

    /// ClientRequestRollOnGroupItem's parameter.
    static BunchWriter request_roll(const LootItemRollData& roll) {
        BunchWriter out;
        out.write_bit(1);
        for (const auto word : roll.transaction) out.write_uint32(word);
        const auto item = ItemInstanceCodec::encode_plain(roll.item);
        out.write_bit_range(item.data(), 0, item.bit_pos());
        out.write_bits(roll.default_method, kDefaultMethodBits);
        out.write_bits(roll.allocation_method, kMethodBits);
        out.write_double(aoc::world::GameClock::to_client(roll.start_time));
        out.write_float(roll.lifetime);
        return out;
    }

    /// ClientCalloutPlayerRollMessage's parameters.
    static BunchWriter callout(const PlayerRollCallout& roll) {
        BunchWriter out;
        out.write_bit(1);
        for (const auto word : roll.player) out.write_uint32(word);
        ChatMessageCodec::write_fstring(out, roll.name);
        out.write_bits(static_cast<uint8_t>(roll.roll_type), kRollTypeBits);
        out.write_int32(roll.value);
        out.write_bit(1);
        const auto item = ItemInstanceCodec::encode_plain(roll.item);
        out.write_bit_range(item.data(), 0, item.bit_pos());
        out.write_bit(roll.victory);
        return out;
    }

    /// ServerStartGroupRollForLoot's parameters, from `pos` (advanced past them). Throws on a truncated one.
    static GroupRollStart decode_start(const uint8_t* data, size_t bit_count, size_t& pos) {
        Reader in{data, bit_count, pos};
        GroupRollStart out;
        if (in.bit()) out.loot_component = in.netguid();
        if (in.bit()) out.slot = static_cast<int32_t>(in.bits(32));
        if (in.bit()) out.item = in.guid();
        return out;
    }

    /// ServerRollForItem's parameters, from `pos` (advanced past them). Throws on a truncated one or a RollType past Pass.
    static ItemRollChoice decode_roll(const uint8_t* data, size_t bit_count, size_t& pos) {
        Reader in{data, bit_count, pos};
        ItemRollChoice out;
        if (in.bit()) out.transaction = in.guid();
        if (in.bit()) out.item = in.guid();
        if (in.bit()) {
            const auto type = in.bits(kRollTypeBits);
            if (type > static_cast<uint8_t>(LootRollType::Pass)) throw std::invalid_argument("ServerRollForItem: RollType past Pass");
            out.roll_type = static_cast<LootRollType>(type);
        }
        return out;
    }

private:
    struct Reader {
        const uint8_t* data;
        size_t bit_count;
        size_t& pos;
        uint64_t bits(int n) {
            if (pos + static_cast<size_t>(n) > bit_count) throw std::invalid_argument("Group roll parameter truncated");
            return ue5::read_bits(data, (bit_count + 7) / 8, pos, n);
        }
        bool bit() { return bits(1) != 0; }
        RollGuid guid() {
            RollGuid out{};
            for (auto& word : out) word = static_cast<uint32_t>(bits(32));
            return out;
        }
        FIntrepidNetworkGUID netguid() {
            if (pos + 128 > bit_count) throw std::invalid_argument("Group roll parameter truncated");
            return read_intrepid_guid(data, (bit_count + 7) / 8, pos);
        }
    };
};

}  // namespace aoc::protocol::emit
