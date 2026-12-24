#pragma once
// ============================================================================
//  protocol/emit/commission_board_codec.h
//
//  A commission board on the wire (docs/crafting.md C5b-d, section 5.4):
//
//  * AAoCPlayerController::CurrentCommissionBoard, an FCommissionBoardList
//    with its own NetSerialize (client protocol-ref), so ONE rep-layout
//    handle, 56 (the boards verifier, verify-boards/v1_structops.py; the
//    lane's 56..63 were wrong). Sent as a controller rep block
//    [1 rep layout][1 actor][SIP bits][0 no checksum][SIP 56][the list][SIP 0]
//    -- the way dialogue_codec.h sends CurrentDialogueInstance -- before 190:
//
//      [i64 NodeGuid][FGuid Guid][f64 TimeOfLastRefresh][i64 BoardRecordId]
//      [i32 n] x FQuestPreview { [u64 QuestId][u64 its TypeId 0x5d6d50f250efd688]
//        [i32 m] x ([u64 ObjectiveId][u64 TypeId 0x1e2eae1f92e369e1])
//        [FRewardInstance][i64 NodeId][FGuid InstanceGuid][u32 bCompletedAlready] }
//
//    Derived from the protocol analysis and never seen on the wire (R2):
//    test_quest_codec checks it against the verifier's derived fixture
//    (verify-boards/fixtures/current_commission_board_avensend_h56), layout
//    only.
//  * 190 ClientOpenCommissionBoardDialog, no parameters (rottenrogues pkt95).
//  * 191 ClientOpenCommissionTurnInWindow(int64 NodeGuid): [1][u64], 65 bits,
//    the shape of 189 (winstead pkt159); derived.
//  * 718 ServerNCSBoardAcceptCommission(FGuid) -- the preview's InstanceGuid
//    -- and 719 ServerNCSCompleteCommission(FGuid) -- the quest's
//    InstanceGuid: [1][FGuid], 129 bits (rottenrogues pkt147, pkt525).
//  * 374 ServerAbandonQuests(TArray<FGuid>, ENCSQuestState): [1][u16 n]
//    [n FGuids][1][4 bits], 150 bits for one (treasuremap pkt129, state 7).
//  * 994 ServerTurnInItems(int64 QuestRecordId, TArray<FUIObjectiveDelivery-
//    Items>): [1][u64][1][u16 n] x {FGuid ContextGuid, i64 ObjectiveId,
//    [u16 n] x {i64 ItemRecordId, [u16 n] FItemInstance SelectedItems,
//    [u16 n] x {FGuid, i32 qty, 5-bit EItemLocation}}} -- derived from the
//    SDK and 521's element rules (R3); 295 ClientTurnInCommissionItems-
//    Rejection sends the same parameters back.
// ============================================================================
#include "protocol/emit/bunch_writer.h"
#include "protocol/emit/craft_state_codec.h"
#include "protocol/emit/quest_codec.h"
#include "protocol/wire/ue5_primitives.h"
#include "world/game_clock.h"

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace aoc::protocol::emit {

struct QuestPreviewWire {
    uint64_t quest = 0;
    std::vector<uint64_t> objectives;
    RewardInstanceWire reward;
    uint64_t node = 0;
    QuestGuid instance{};
    bool completed_already = false;
};

struct CommissionBoardListWire {
    uint64_t node = 0;
    QuestGuid guid{};
    double time_of_last_refresh = 0;
    uint64_t board_record = 0;
    std::vector<QuestPreviewWire> previews;
};

/// One 994 delivery line's item location: which stack, how many, where.
struct TurnInLocation {
    QuestGuid item{};
    int32_t quantity = 0;
    uint8_t location = 0;   // 5 bits EItemLocation
};
struct TurnInItem {
    uint64_t record = 0;
    std::vector<PlainItemWireState> selected;
    std::vector<TurnInLocation> locations;
};
struct TurnInDelivery {
    QuestGuid context{};
    uint64_t objective = 0;
    std::vector<TurnInItem> items;
};
struct TurnInRequest {
    std::optional<uint64_t> quest_record;
    std::vector<TurnInDelivery> deliveries;
};

struct AbandonQuests {
    std::vector<QuestGuid> quests;
    std::optional<uint8_t> state;
};

class CommissionBoardCodec {
public:
    // AAoCPlayerController's field indices (net_function_table.inc; the
    // test holds them to the table).
    static constexpr uint32_t kClientOpenCommissionBoardDialog = 190;
    static constexpr uint32_t kClientOpenCommissionTurnInWindow = 191;
    static constexpr uint32_t kClientTurnInCommissionItemsRejection = 295;
    static constexpr uint32_t kServerAbandonQuests = 374;
    static constexpr uint32_t kServerNCSBoardAcceptCommission = 718;
    static constexpr uint32_t kServerNCSCompleteCommission = 719;
    static constexpr uint32_t kServerTurnInItems = 994;
    /// CurrentCommissionBoard's handle in the controller's rep layout.
    static constexpr uint64_t kCurrentCommissionBoard = 56;
    static constexpr uint64_t kQuestType = 0x5d6d50f250efd688ULL, kObjectiveType = 0x1e2eae1f92e369e1ULL;

    /// FCommissionBoardList::NetSerialize.
    static void write_list(BunchWriter& out, const CommissionBoardListWire& list) {
        out.write_uint64(list.node);
        QuestCodec::write_guid(out, list.guid);
        out.write_double(aoc::world::GameClock::to_client(list.time_of_last_refresh));
        out.write_uint64(list.board_record);
        out.write_int32(static_cast<int32_t>(list.previews.size()));
        for (const auto& p : list.previews) {
            out.write_uint64(p.quest);
            out.write_uint64(kQuestType);
            out.write_int32(static_cast<int32_t>(p.objectives.size()));
            for (const auto objective : p.objectives) {
                out.write_uint64(objective);
                out.write_uint64(kObjectiveType);
            }
            QuestCodec::write_reward(out, p.reward);
            out.write_uint64(p.node);
            QuestCodec::write_guid(out, p.instance);
            out.write_uint32(p.completed_already ? 1 : 0);
        }
    }
    static std::optional<CommissionBoardListWire> read_list(craft_wire::Reader& in) {
        CommissionBoardListWire out;
        const auto node = in.take(64);
        if (!node || !QuestCodec::read_guid(in, out.guid)) return std::nullopt;
        out.node = *node;
        const auto time = in.take(64), record = time ? in.take(64) : std::nullopt;
        const auto n = record ? in.count32(64) : std::nullopt;
        if (!n) return std::nullopt;
        out.time_of_last_refresh = aoc::world::GameClock::from_client(std::bit_cast<double>(*time));
        out.board_record = *record;
        for (uint32_t i = 0; i < *n; ++i) {
            QuestPreviewWire p;
            const auto quest = in.take(64), type = quest ? in.take(64) : std::nullopt;
            const auto m = type ? in.count32(64) : std::nullopt;
            if (!m || *type != kQuestType) return std::nullopt;
            p.quest = *quest;
            for (uint32_t j = 0; j < *m; ++j) {
                const auto objective = in.take(64), otype = objective ? in.take(64) : std::nullopt;
                if (!otype || *otype != kObjectiveType) return std::nullopt;
                p.objectives.push_back(*objective);
            }
            auto reward = QuestCodec::read_reward(in);
            const auto pnode = reward ? in.take(64) : std::nullopt;
            if (!pnode || !QuestCodec::read_guid(in, p.instance)) return std::nullopt;
            p.reward = std::move(*reward);
            p.node = *pnode;
            const auto completed = in.take(32);
            if (!completed || *completed > 1) return std::nullopt;
            p.completed_already = *completed;
            out.previews.push_back(std::move(p));
        }
        return out;
    }
    /// The rep-layout payload: [0][SIP 56][the list][SIP 0].
    static BunchWriter list_payload(const CommissionBoardListWire& list) {
        BunchWriter out;
        out.write_bit(0);
        out.write_sip(kCurrentCommissionBoard);
        write_list(out, list);
        out.write_sip(0);
        return out;
    }
    /// The controller block that carries it: [1 rep layout][1 actor][SIP
    /// bits][payload].
    static BunchWriter list_block(const CommissionBoardListWire& list) {
        const auto payload = list_payload(list);
        BunchWriter out;
        out.write_bit(1);
        out.write_bit(1);
        out.write_sip(payload.bit_pos());
        out.write_bit_range(payload.data(), 0, payload.bit_pos());
        return out;
    }
    /// A payload list_payload wrote, read back.
    static std::optional<CommissionBoardListWire> read_list_payload(const uint8_t* data, size_t bits) {
        craft_wire::Reader in{data, (bits + 7) / 8, 0, bits};
        const auto checksum = in.take(1);
        if (!checksum || *checksum) return std::nullopt;
        if (in.pos + 8 > in.end || ue5::read_sip(data, in.data_len, in.pos) != kCurrentCommissionBoard)
            return std::nullopt;
        auto list = read_list(in);
        if (!list || in.pos + 8 > in.end || ue5::read_sip(data, in.data_len, in.pos) != 0 || in.pos != bits)
            return std::nullopt;
        return list;
    }

    static BunchWriter open_board_dialog_parameters() { return BunchWriter{}; }
    static BunchWriter open_turn_in_window_parameters(uint64_t node) {
        BunchWriter out;
        out.write_bit(node != 0);
        if (node) out.write_uint64(node);
        return out;
    }

    /// 718 and 719: the one FGuid; nothing when it cannot be read or is not
    /// sent.
    static std::optional<QuestGuid> read_guid_parameter(const uint8_t* data, size_t data_len, size_t pos,
                                                        uint64_t bits) {
        craft_wire::Reader in{data, data_len, pos, pos + static_cast<size_t>(bits)};
        const auto sent = in.take(1);
        QuestGuid guid{};
        if (!sent || !*sent || !QuestCodec::read_guid(in, guid) || in.pos != in.end) return std::nullopt;
        return guid;
    }
    static BunchWriter guid_parameter(const QuestGuid& guid) {
        BunchWriter out;
        out.write_bit(1);
        QuestCodec::write_guid(out, guid);
        return out;
    }

    static std::optional<AbandonQuests> read_abandon(const uint8_t* data, size_t data_len, size_t pos, uint64_t bits) {
        craft_wire::Reader in{data, data_len, pos, pos + static_cast<size_t>(bits)};
        AbandonQuests out;
        const auto sent = in.take(1);
        if (!sent) return std::nullopt;
        if (*sent) {
            const auto n = in.take(16);
            if (!n || *n > 64) return std::nullopt;
            for (uint64_t i = 0; i < *n; ++i) {
                QuestGuid guid{};
                if (!QuestCodec::read_guid(in, guid)) return std::nullopt;
                out.quests.push_back(guid);
            }
        }
        const auto state_sent = in.take(1);
        if (!state_sent) return std::nullopt;
        if (*state_sent) {
            const auto state = in.take(4);
            if (!state) return std::nullopt;
            out.state = static_cast<uint8_t>(*state);
        }
        if (in.pos != in.end) return std::nullopt;
        return out;
    }
    static BunchWriter abandon_parameters(const AbandonQuests& request) {
        BunchWriter out;
        out.write_bit(1);
        out.write_uint16(static_cast<uint16_t>(request.quests.size()));
        for (const auto& guid : request.quests) QuestCodec::write_guid(out, guid);
        out.write_bit(request.state.has_value());
        if (request.state) out.write_bits(*request.state, 4);
        return out;
    }

    static void write_turn_in(BunchWriter& out, const TurnInRequest& request) {
        out.write_bit(request.quest_record.has_value());
        if (request.quest_record) out.write_uint64(*request.quest_record);
        out.write_bit(1);
        out.write_uint16(static_cast<uint16_t>(request.deliveries.size()));
        for (const auto& d : request.deliveries) {
            QuestCodec::write_guid(out, d.context);
            out.write_uint64(d.objective);
            out.write_uint16(static_cast<uint16_t>(d.items.size()));
            for (const auto& item : d.items) {
                out.write_uint64(item.record);
                out.write_uint16(static_cast<uint16_t>(item.selected.size()));
                for (const auto& selected : item.selected) {
                    const auto bits = ItemInstanceCodec::encode_plain(selected);
                    out.write_bit_range(bits.data(), 0, bits.bit_pos());
                }
                out.write_uint16(static_cast<uint16_t>(item.locations.size()));
                for (const auto& at : item.locations) {
                    QuestCodec::write_guid(out, at.item);
                    out.write_int32(at.quantity);
                    out.write_bits(at.location, 5);
                }
            }
        }
    }
    /// 994's parameters; the same shape goes back in 295.
    static BunchWriter turn_in_parameters(const TurnInRequest& request) {
        BunchWriter out;
        write_turn_in(out, request);
        return out;
    }
    static std::optional<TurnInRequest> read_turn_in(const uint8_t* data, size_t data_len, size_t pos,
                                                     uint64_t bits) {
        craft_wire::Reader in{data, data_len, pos, pos + static_cast<size_t>(bits)};
        TurnInRequest out;
        const auto quest_sent = in.take(1);
        if (!quest_sent) return std::nullopt;
        if (*quest_sent) {
            const auto quest = in.take(64);
            if (!quest) return std::nullopt;
            out.quest_record = *quest;
        }
        const auto items_sent = in.take(1);
        if (!items_sent) return std::nullopt;
        if (*items_sent) {
            const auto n = in.take(16);
            if (!n || *n > 16) return std::nullopt;
            for (uint64_t i = 0; i < *n; ++i) {
                TurnInDelivery d;
                const auto objective = QuestCodec::read_guid(in, d.context) ? in.take(64) : std::nullopt;
                const auto m = objective ? in.take(16) : std::nullopt;
                if (!m || *m > 32) return std::nullopt;
                d.objective = *objective;
                for (uint64_t j = 0; j < *m; ++j) {
                    TurnInItem item;
                    const auto record = in.take(64), selected = record ? in.take(16) : std::nullopt;
                    if (!selected || *selected > 64) return std::nullopt;
                    item.record = *record;
                    for (uint64_t k = 0; k < *selected; ++k) {
                        auto read = in.item();
                        if (!read) return std::nullopt;
                        item.selected.push_back(std::move(*read));
                    }
                    const auto locations = in.take(16);
                    if (!locations || *locations > 128) return std::nullopt;
                    for (uint64_t k = 0; k < *locations; ++k) {
                        TurnInLocation at;
                        const auto quantity = QuestCodec::read_guid(in, at.item) ? in.take(32) : std::nullopt;
                        const auto location = quantity ? in.take(5) : std::nullopt;
                        if (!location) return std::nullopt;
                        at.quantity = static_cast<int32_t>(static_cast<uint32_t>(*quantity));
                        at.location = static_cast<uint8_t>(*location);
                        item.locations.push_back(at);
                    }
                    d.items.push_back(std::move(item));
                }
                out.deliveries.push_back(std::move(d));
            }
        }
        if (in.pos != in.end) return std::nullopt;
        return out;
    }
};

}  // namespace aoc::protocol::emit
