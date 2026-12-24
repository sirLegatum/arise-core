// Holds the bodies moved out of interactable_channel_codec.h.
// The header's own file comment explains the thing.
#include "protocol/emit/interactable_channel_codec.h"

#include "world/game_clock.h"

namespace aoc::protocol::emit {

BunchWriter InteractableChannelCodec::ic_channel_start(const FIntrepidNetworkGUID& ic_guid,
                                                      const FIntrepidNetworkGUID& interacting_pawn,
                                                      const std::array<uint32_t, 4>& channeler_guid, uint32_t status) {
        BunchWriter body;
        body.write_bit(0); // checksums disabled
        write_channel_start_fields(body, interacting_pawn, channeler_guid, status);
        body.write_sip(0); // end of the property stream
        return wrap(body, ic_guid);
}

void InteractableChannelCodec::write_channel_start_fields(BunchWriter& body, const FIntrepidNetworkGUID& interacting_pawn,
                                                         const std::array<uint32_t, 4>& channeler_guid, uint32_t status) {
        body.write_sip(kInputEffectStatusesHandle);
        body.write_uint16(kInputEffectStatusesArrayNum);
        body.write_sip(1); body.write_uint32(status);           // [0].InputEffectStatus
        body.write_sip(2); body.write_bit(1);                   // [0].bWasInteractedWith
        body.write_sip(3); write_intrepid_guid(body, interacting_pawn); // [0].InteractingPlayer
        body.write_sip(0); // end of InputEffectStatuses' own inner stream
        body.write_sip(kPlayerGuidsActiveChannelingHandle);
        body.write_uint16(1); // ArrayNum: one channeler
        for (size_t i = 0; i < channeler_guid.size(); ++i) {
            body.write_sip(static_cast<uint32_t>(1 + i));
            body.write_uint32(channeler_guid[i]);
        }
        body.write_sip(0); // end of PlayerGuidsActiveChanneling's own inner stream
}

BunchWriter InteractableChannelCodec::ic_lock(const FIntrepidNetworkGUID& ic_guid, const FIntrepidNetworkGUID& interacting_pawn,
                                             uint32_t status) {
        BunchWriter body;
        body.write_bit(0); // checksums disabled
        // Inner handles 1/5/9/13: element index * 4 leaves + 1 (Current.
        // InteractionState), the same stride LootPileCodec::
        // interactable_component's own CurrentInputStates write already
        // uses -- a hunting carcass's lock touches all four elements.
        write_lock_fields(body, interacting_pawn, status, std::array{1u, 5u, 9u, 13u});
        body.write_sip(0); // end of the property stream
        return wrap(body, ic_guid);
}

void InteractableChannelCodec::write_lock_fields(BunchWriter& body, const FIntrepidNetworkGUID& interacting_pawn, uint32_t status,
                                                std::span<const uint32_t> current_input_states_handles) {
        body.write_sip(kInputEffectStatusesHandle);
        body.write_uint16(kInputEffectStatusesArrayNum);
        body.write_sip(1); body.write_uint32(status);                    // [0].InputEffectStatus
        body.write_sip(3); write_intrepid_guid(body, interacting_pawn);  // [0].InteractingPlayer
        body.write_sip(0); // end of InputEffectStatuses' own inner stream
        body.write_sip(kPlayerGuidsActiveChannelingHandle);
        body.write_uint16(0); // ArrayNum 0: no channeler once locked
        body.write_sip(0); // end of PlayerGuidsActiveChanneling's own inner stream (immediate, empty)
        body.write_sip(kCanInputActivateHandle);
        body.write_uint16(4); // ArrayNum 4
        body.write_sip(1); body.write_bit(0); // [0] = false
        body.write_sip(0); // end of CanInputActivate's own inner stream
        body.write_sip(kCurrentInputStatesHandle);
        body.write_uint16(4); // ArrayNum 4
        for (const uint32_t inner : current_input_states_handles) { body.write_sip(inner); body.write_bits(0, 4); }
        body.write_sip(0); // end of CurrentInputStates' own inner stream
}

BunchWriter InteractableChannelCodec::ic_interactor_clear(const FIntrepidNetworkGUID& ic_guid, uint32_t status) {
        BunchWriter body;
        body.write_bit(0); // checksums disabled
        body.write_sip(kInputEffectStatusesHandle);
        body.write_uint16(kInputEffectStatusesArrayNum);
        body.write_sip(1); body.write_uint32(status);                            // [0].InputEffectStatus
        body.write_sip(3); write_intrepid_guid(body, FIntrepidNetworkGUID{0, 0, 0}); // [0].InteractingPlayer
        body.write_sip(0); // end of InputEffectStatuses' own inner stream
        body.write_sip(0); // end of the property stream
        return wrap(body, ic_guid);
}

BunchWriter InteractableChannelCodec::ic_channel_clear(const FIntrepidNetworkGUID& ic_guid, uint32_t status,
                                                      const FIntrepidNetworkGUID& interacting_pawn) {
        BunchWriter body;
        body.write_bit(0); // checksums disabled
        write_channel_clear_fields(body, status, interacting_pawn);
        body.write_sip(0); // end of the property stream
        return wrap(body, ic_guid);
}

BunchWriter InteractableChannelCodec::ic_status(const FIntrepidNetworkGUID& ic_guid, uint32_t status) {
        BunchWriter body;
        body.write_bit(0); // checksums disabled
        body.write_sip(kInputEffectStatusesHandle);
        body.write_uint16(kInputEffectStatusesArrayNum);
        body.write_sip(1); body.write_uint32(status); // [0].InputEffectStatus
        body.write_sip(0); // end of InputEffectStatuses' own inner stream
        body.write_sip(0); // end of the property stream
        return wrap(body, ic_guid);
}

void InteractableChannelCodec::write_channel_clear_fields(BunchWriter& body, uint32_t status,
                                                         const FIntrepidNetworkGUID& interacting_pawn) {
        body.write_sip(kInputEffectStatusesHandle);
        body.write_uint16(kInputEffectStatusesArrayNum);
        body.write_sip(1); body.write_uint32(status);                 // [0].InputEffectStatus
        body.write_sip(3); write_intrepid_guid(body, interacting_pawn); // [0].InteractingPlayer
        body.write_sip(0); // end of InputEffectStatuses' own inner stream
        body.write_sip(kPlayerGuidsActiveChannelingHandle);
        body.write_uint16(0); // ArrayNum 0: no active channeler
        body.write_sip(0); // end of PlayerGuidsActiveChanneling's own inner stream
}

BunchWriter InteractableChannelCodec::channeling(uint64_t component_guid, uint32_t server_id, uint32_t randomizer,
                                                const FIntrepidNetworkGUID& target_actor, uint8_t status,
                                                std::optional<double> clock_seconds,
                                                std::optional<float> duration_seconds,
                                                std::optional<int64_t> tool_item_id,
                                                std::optional<std::array<uint32_t, 4>> tool_instance_guid) {
        BunchWriter body;
        body.write_bit(0); // checksums disabled
        body.write_sip(kChannelingDataHandle);
        write_intrepid_guid(body, target_actor);
        body.write_uint8(kInteractableComponentChannelType); // Type: always INTERACTABLE_COMPONENT
        body.write_uint8(status);
        body.write_uint16(0); // InteractableComponentZoneID: unevidenced non-zero
        // ClockSeconds: the synchronized clock, as the client states it.
        if (clock_seconds) clock_seconds = aoc::world::GameClock::to_client(*clock_seconds);
        write_slot(body, clock_seconds, write_double);
        write_slot(body, duration_seconds, write_float);
        write_slot(body, tool_item_id, [](BunchWriter& out, int64_t v) { out.write_uint64(static_cast<uint64_t>(v)); });
        write_slot(body, tool_instance_guid, write_guid);
        body.write_sip(0); // end of the property stream
        BunchWriter out;
        append_component_block(out, body, component_guid, /*rep_layout=*/true, server_id, randomizer);
        return out;
}

BunchWriter InteractableChannelCodec::channeling_clear(uint64_t component_guid, uint32_t server_id, uint32_t randomizer) {
        BunchWriter body;
        body.write_bit(0); // checksums disabled
        body.write_sip(kChannelingDataHandle);
        write_intrepid_guid(body, FIntrepidNetworkGUID{0, 0, 0});
        body.write_uint8(kChannelingTypeNone); // Type: EChannelingType::NONE (0)
        body.write_uint8(kChannelingRunning);
        body.write_uint16(0);
        write_slot<double>(body, std::nullopt, write_double);
        write_slot<float>(body, std::nullopt, write_float);
        write_slot<int64_t>(body, std::nullopt, [](BunchWriter& out, int64_t v) { out.write_uint64(static_cast<uint64_t>(v)); });
        write_slot<std::array<uint32_t, 4>>(body, std::nullopt, write_guid);
        body.write_sip(0); // end of the property stream
        BunchWriter out;
        append_component_block(out, body, component_guid, /*rep_layout=*/true, server_id, randomizer);
        return out;
}

BunchWriter InteractableChannelCodec::wrap(const BunchWriter& body, const FIntrepidNetworkGUID& ic_guid) {
        BunchWriter out;
        const FIntrepidNetworkGUID class_guid{LootPileCodec::kInteractableComponentClassGuid, 0, 0};
        append_dynamic_component_block(out, body, ic_guid, class_guid);
        return out;
}

}  // namespace aoc::protocol::emit
