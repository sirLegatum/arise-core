// A boat's blocks (protocol/emit/boats/ship_open_codec.h).
#include "protocol/emit/boats/ship_open_codec.h"

#include "protocol/emit/actor_movement_codec.h"
#include "protocol/emit/mount_link_codec.h"
#include "world/game_clock.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <stdexcept>

namespace aoc::protocol::emit {
namespace {

void write_reference(BunchWriter& out, const FIntrepidNetworkGUID& reference) { write_intrepid_guid(out, reference); }

void write_name(BunchWriter& out, const std::string& name) {
    if (name.empty()) throw std::invalid_argument("an FName leaf needs its text");
    out.write_fname_string(name);
}

// FRepMovement at a Character's quantisation (the ships are ABaseCharacters):
// hundredths of a centimetre, a byte of yaw, standing still.
void write_movement(BunchWriter& out, const std::array<double, 3>& location, double yaw) {
    ActorMovement movement;
    movement.x = location[0];
    movement.y = location[1];
    movement.z = location[2];
    movement.yaw = yaw;
    ActorMovementCodec::write(out, movement, MovementQuantization::character());
}

// An FGuid array element list: element i's words at leaves 4i+1..4i+4, then
// the array's own terminator.
void write_guid_array(BunchWriter& out, uint64_t handle, const std::vector<ShipOpenCodec::Guid>& guids) {
    if (guids.size() > 0xFFFF) throw std::invalid_argument("too many state guids");
    out.write_sip(handle);
    out.write_uint16(static_cast<uint16_t>(guids.size()));
    for (size_t i = 0; i < guids.size(); ++i)
        for (uint64_t word = 0; word < 4; ++word) {
            out.write_sip(4 * i + word + 1);
            out.write_uint32(guids[i][word]);
        }
    out.write_sip(0);
}

BunchWriter rep_block_for(const FIntrepidNetworkGUID& component, const BunchWriter& properties) {
    if (!component.ObjectId) throw std::invalid_argument("a component block needs its GUID");
    return write_subobject_rep_layout_block(component, properties);
}

// An FText with a Base history: [u32 flags][i8 history 0][FString namespace]
// [FString key][FString source].
std::string text_bits(const std::string& ns, const std::string& key, const std::string& source) {
    BunchWriter out;
    out.write_uint32(0);
    out.write_uint8(0);
    out.write_fstring_ansi(ns);
    out.write_fstring_ansi(key);
    out.write_fstring_ansi(source);
    std::string bits;
    bits.reserve(out.bit_pos());
    for (size_t i = 0; i < out.bit_pos(); ++i) bits.push_back(((out.data()[i >> 3] >> (i & 7)) & 1) ? '1' : '0');
    return bits;
}

}  // namespace

BunchWriter ShipOpenCodec::ship_actor_state(const ShipActor& ship) {
    BunchWriter out;
    out.write_bit(0);                               // no checksum
    out.write_sip(1);                               // AuthServerIDReplicated
    out.write_uint32(0);
    out.write_sip(ActorMovementCodec::kReplicatedMovement);
    write_movement(out, ship.location, ship.yaw);
    out.write_sip(MountLinkCodec::kRemoteRole);
    out.write_bits(1, 3);                           // ROLE_SimulatedProxy, until someone takes the helm
    out.write_sip(16);                              // Role
    out.write_bits(4, 3);                           // ROLE_Authority
    out.write_sip(18);                              // Instigator: the ship itself
    write_reference(out, ship.actor);
    if (ship.transform_time) {
        out.write_sip(MountLinkCodec::kTransformUpdateTime);
        out.write_float(*ship.transform_time);
    }
    out.write_sip(MountLinkCodec::kReplicatedMovementMode);
    out.write_uint8(ship.movement_mode);
    if (ship.swimming_at_top) {
        out.write_sip(68);                          // bIsSwimmingAtTop
        out.write_bit(*ship.swimming_at_top);
    }
    for (uint64_t word = 0; word < 4; ++word) {
        out.write_sip(ship.guid_handle + word);
        out.write_uint32(ship.guid[word]);
    }
    out.write_sip(0);
    return out;
}

BunchWriter ShipOpenCodec::attached_actor_state(const AttachedActor& attached) {
    BunchWriter out;
    out.write_bit(0);
    out.write_sip(1);                               // AuthServerIDReplicated
    out.write_uint32(0);
    out.write_sip(MountLinkCodec::kRemoteRole);
    out.write_bits(1, 3);
    out.write_sip(MountLinkCodec::kAttachParent);
    write_reference(out, attached.ship);
    out.write_sip(MountLinkCodec::kLocationOffset);
    MountLinkCodec::write_packed_vector(out, attached.offset_cm[0], attached.offset_cm[1], attached.offset_cm[2],
                                        100.0, 1);
    out.write_sip(MountLinkCodec::kRelativeScale);
    MountLinkCodec::write_packed_vector(out, 1.0, 1.0, 1.0, 100.0, 1);
    out.write_sip(MountLinkCodec::kRotationOffset);
    MountLinkCodec::write_compressed_rotation(out, 0, attached.yaw, 0);
    out.write_sip(MountLinkCodec::kAttachSocket);
    write_name(out, attached.socket);
    out.write_sip(MountLinkCodec::kAttachComponent);
    write_reference(out, attached.mesh);
    out.write_sip(MountLinkCodec::kOwner);
    write_reference(out, attached.ship);
    out.write_sip(16);                              // Role
    out.write_bits(4, 3);
    out.write_sip(18);                              // Instigator: the ship
    write_reference(out, attached.ship);
    out.write_sip(23);                              // BasedMovement.BaseID
    out.write_uint16(1);
    out.write_sip(24);                              // bServerHasBaseComponent
    out.write_bit(1);
    out.write_sip(25);                              // bRelativeRotation
    out.write_bit(1);
    out.write_sip(27);                              // BoneName
    write_name(out, attached.socket);
    out.write_sip(28);                              // MovementBase: the ship's mesh
    write_reference(out, attached.mesh);
    out.write_sip(29);                              // Location, relative
    MountLinkCodec::write_packed_vector(out, attached.offset_cm[0], attached.offset_cm[1], attached.offset_cm[2],
                                        100.0, 1);
    out.write_sip(30);                              // Rotation, relative
    MountLinkCodec::write_compressed_rotation(out, 0, attached.yaw, 0);
    out.write_sip(MountLinkCodec::kInteractableZoneID);
    out.write_uint16(0xFFFF);                       // no input of anyone's
    out.write_sip(MountLinkCodec::kAttachParentValid);
    out.write_bit(1);
    if (attached.holding_tank)
        for (uint64_t word = 0; word < 4; ++word) {
            out.write_sip(kHoldingTankGuid + word);
            out.write_uint32((*attached.holding_tank)[word]);
        }
    out.write_sip(0);
    return out;
}

BunchWriter ShipOpenCodec::docked_state(const std::array<double, 3>& location, double yaw, float transform_time) {
    BunchWriter out;
    out.write_bit(0);
    out.write_sip(1);
    out.write_uint32(0);
    out.write_sip(ActorMovementCodec::kReplicatedMovement);
    write_movement(out, location, yaw);
    out.write_sip(MountLinkCodec::kRemoteRole);
    out.write_bits(1, 3);
    out.write_sip(MountLinkCodec::kOwner);
    write_reference(out, {});
    out.write_sip(MountLinkCodec::kPlayerState);
    write_reference(out, {});
    out.write_sip(MountLinkCodec::kController);
    write_reference(out, {});
    out.write_sip(MountLinkCodec::kTransformUpdateTime);
    out.write_float(transform_time);
    out.write_sip(MountLinkCodec::kReplicatedMovementMode);
    out.write_uint8(kMoveNone);
    out.write_sip(MountLinkCodec::kCurrentMovementInput);
    out.write_bits(0, 4);
    out.write_sip(68);                              // bIsSwimmingAtTop
    out.write_bit(0);
    out.write_sip(kDocked);
    out.write_bit(1);
    out.write_sip(0);
    return out;
}

BunchWriter ShipOpenCodec::character_info(const FIntrepidNetworkGUID& component, const Guid& guid,
                                          const std::string& name, const std::string& owner_name, uint32_t server_id) {
    BunchWriter properties;
    properties.write_bit(0);
    for (uint64_t word = 0; word < 4; ++word) {
        properties.write_sip(3 + word);             // CharacterGuid
        properties.write_uint32(guid[word]);
    }
    if (!name.empty()) {
        properties.write_sip(8);                    // CharacterName
        properties.write_fstring_ansi(name);
    }
    properties.write_sip(9);                        // CreatureOwnerName
    if (owner_name.empty()) properties.write_uint32(0);
    else properties.write_fstring_ansi(owner_name);
    properties.write_sip(12);                       // ServerId
    properties.write_uint32(server_id);
    properties.write_sip(0);
    return rep_block_for(component, properties);
}

BunchWriter ShipOpenCodec::combat_info(const FIntrepidNetworkGUID& component, uint64_t alignment_context) {
    BunchWriter properties;
    properties.write_bit(0);
    properties.write_sip(MountLinkCodec::kIsDead);
    properties.write_bit(0);
    if (alignment_context) {
        properties.write_sip(MountLinkCodec::kAlignmentContext);
        properties.write_uint64(alignment_context);
    }
    properties.write_sip(0);
    return rep_block_for(component, properties);
}

BunchWriter ShipOpenCodec::interactable_properties(const std::vector<InteractionPoint>& points,
                                                   const std::vector<InputState>& states) {
    constexpr uint64_t kStride = MountLinkCodec::kInteractionEntryStride;
    BunchWriter out;
    out.write_bit(0);
    out.write_sip(MountLinkCodec::kInteractionInputData);
    out.write_uint16(MountLinkCodec::kInteractionPoints);
    auto sorted = points;
    std::sort(sorted.begin(), sorted.end(),
              [](const InteractionPoint& a, const InteractionPoint& b) { return a.element < b.element; });
    for (const auto& point : sorted) {
        if (point.element >= MountLinkCodec::kInteractionPoints) throw std::invalid_argument("an IC has four inputs");
        const uint64_t base = point.element * kStride;
        if (!point.icon_package.empty()) {
            out.write_sip(base + 1);
            write_name(out, point.icon_package);
        }
        if (!point.icon_asset.empty()) {
            out.write_sip(base + 2);
            write_name(out, point.icon_asset);
        }
        if (point.definition) {
            out.write_sip(base + MountLinkCodec::kInteractionGuid);
            out.write_uint64(point.definition);
        }
        if (point.can_attach) {
            out.write_sip(base + MountLinkCodec::kInteractionCanAttach);
            out.write_bit(*point.can_attach);
        }
        if (!point.socket.empty()) {
            out.write_sip(base + MountLinkCodec::kInteractionSocket);
            write_name(out, point.socket);
        }
        if (point.animation) {
            out.write_sip(base + MountLinkCodec::kInteractionAnimation);
            write_reference(out, *point.animation);
        }
        if (!point.detach_socket.empty()) {
            out.write_sip(base + 18);
            write_name(out, point.detach_socket);
        }
        if (point.realign_camera) {
            out.write_sip(base + MountLinkCodec::kInteractionRealignCamera);
            out.write_bit(*point.realign_camera);
        }
        if (point.custom_ui) {
            out.write_sip(base + 20);
            out.write_bit(*point.custom_ui);
        }
        if (point.rotation_yaw) {
            out.write_sip(base + 23);
            MountLinkCodec::write_compressed_rotation(out, 0, *point.rotation_yaw, 0);
        }
        if (point.interaction_rotation_yaw) {
            out.write_sip(base + 24);
            MountLinkCodec::write_compressed_rotation(out, 0, *point.interaction_rotation_yaw, 0);
        }
        if (!point.fail_message_bits.empty()) {
            out.write_sip(base + 25);
            for (const char bit : point.fail_message_bits) out.write_bit(bit == '1');
        }
    }
    out.write_sip(0);                               // end of InteractionInputData
    out.write_sip(MountLinkCodec::kCurrentInputStates);
    out.write_uint16(MountLinkCodec::kInteractionPoints);
    auto ordered = states;
    std::sort(ordered.begin(), ordered.end(),
              [](const InputState& a, const InputState& b) { return a.element < b.element; });
    for (const auto& state : ordered) {
        if (state.element >= MountLinkCodec::kInteractionPoints) throw std::invalid_argument("an IC has four inputs");
        const uint64_t base = state.element * MountLinkCodec::kInteractionStateStride;
        out.write_sip(base + MountLinkCodec::kInteractionStateCurrent);
        out.write_bits(state.current, 4);
        if (state.current_guids)
            write_guid_array(out, base + MountLinkCodec::kInteractionStateCurrentGuids, *state.current_guids);
        if (state.cached) {
            out.write_sip(base + MountLinkCodec::kInteractionStateCached);
            out.write_bits(*state.cached, 4);
        }
        if (state.cached_guids)
            write_guid_array(out, base + MountLinkCodec::kInteractionStateCachedGuids, *state.cached_guids);
    }
    out.write_sip(0);                               // end of CurrentInputStates
    out.write_sip(0);                               // end of the changed handles
    return out;
}

BunchWriter ShipOpenCodec::interactable(const FIntrepidNetworkGUID& component, const std::vector<InteractionPoint>& points,
                                        const std::vector<InputState>& states) {
    return rep_block_for(component, interactable_properties(points, states));
}

std::vector<ShipOpenCodec::InputState> ShipOpenCodec::public_except(std::vector<InputState> named) {
    for (uint16_t element = 0; element < MountLinkCodec::kInteractionPoints; ++element)
        if (std::none_of(named.begin(), named.end(), [&](const InputState& s) { return s.element == element; })) {
            InputState state;
            state.element = element;
            state.current = kPublic;
            named.push_back(state);
        }
    std::sort(named.begin(), named.end(), [](const InputState& a, const InputState& b) { return a.element < b.element; });
    return named;
}

const std::string& ShipOpenCodec::fish_tank_fail_message() {
    static const std::string bits = text_bits("[D20C99C24B2FABB4DC05E3BF1EE067C5]", "DE9366D1480E1FC86787B8ACE840245E",
                                              "You don't have permission to access this Fish Holding Tank");
    return bits;
}

BunchWriter ShipOpenCodec::scene_attachment(const FIntrepidNetworkGUID& component, const FIntrepidNetworkGUID& mesh,
                                            const std::string& socket) {
    BunchWriter properties;
    properties.write_bit(0);
    properties.write_sip(3);                        // AttachParent
    write_reference(properties, mesh);
    properties.write_sip(4);                        // AttachSocketName
    write_name(properties, socket);
    properties.write_sip(13);
    properties.write_bit(1);
    properties.write_sip(0);
    return rep_block_for(component, properties);
}

BunchWriter ShipOpenCodec::driven_by(uint8_t remote_role, const FIntrepidNetworkGUID& controller,
                                     const FIntrepidNetworkGUID& player_state,
                                     std::optional<bool> radar_operated) {
    BunchWriter properties;
    properties.write_bit(0);                        // no checksum
    properties.write_sip(1);                        // AuthServerIDReplicated, retail's 0
    properties.write_uint32(0);
    properties.write_sip(MountLinkCodec::kRemoteRole);
    properties.write_bits(remote_role, 3);
    properties.write_sip(MountLinkCodec::kOwner);
    write_reference(properties, controller);
    properties.write_sip(MountLinkCodec::kPlayerState);
    write_reference(properties, player_state);
    properties.write_sip(MountLinkCodec::kController);
    write_reference(properties, controller);
    if (radar_operated) {
        properties.write_sip(kRadarOperated);       // ARadarStation::bIsOperated
        properties.write_bit(*radar_operated);
    }
    properties.write_sip(0);
    BunchWriter out;
    out.write_bit(1);                               // a rep layout stream
    out.write_bit(1);                               // the channel's actor itself
    out.write_sip(properties.bit_pos());
    out.write_bit_range(properties.data(), 0, properties.bit_pos());
    return out;
}

BunchWriter ShipOpenCodec::child_actor(const FIntrepidNetworkGUID& component, const FIntrepidNetworkGUID& actor) {
    BunchWriter properties;
    properties.write_bit(0);
    properties.write_sip(18);                       // the actor it carries
    write_reference(properties, actor);
    properties.write_sip(0);
    return rep_block_for(component, properties);
}

BunchWriter ShipOpenCodec::bound_empty(const FIntrepidNetworkGUID& component) {
    if (!component.ObjectId) throw std::invalid_argument("a component block needs its GUID");
    BunchWriter out;
    out.write_bit(0);                               // no rep layout stream (retail's row_open_rowboat_pkt555 block 8)
    out.write_bit(0);                               // addressed to a subobject
    write_intrepid_guid(out, component);
    out.write_bit(1);                               // stably named
    out.write_sip(0);                               // and nothing in it
    return out;
}

BunchWriter ShipOpenCodec::stabled_vehicle_boat(const FIntrepidNetworkGUID& component, const Guid& owner,
                                                uint64_t caravan_base,
                                                const std::vector<StabledVehicleCodec::Component>& parts) {
    BunchWriter properties;
    properties.write_bit(0);                        // no checksum
    for (uint64_t word = 0; word < 4; ++word) {
        properties.write_sip(3 + word);             // h3..h6 PersistData.OwningPlayer
        properties.write_uint32(owner[word]);
    }
    properties.write_sip(7);                        // h7 StabledVehicleType (EAoCStabledVehicleType::Boat = 2, 2 bits)
    properties.write_bits(2, 2);
    if (caravan_base) {
        properties.write_sip(9);                    // h9 CaravanBaseGuid (vessel template_id)
        properties.write_uint64(caravan_base);
    }
    if (!parts.empty()) write_caravan_components(properties, parts.size(), 0, parts);
    properties.write_sip(0);                        // end of rep layout
    return rep_block_for(component, properties);
}

void ShipOpenCodec::write_caravan_components(BunchWriter& properties, size_t count, size_t first,
                                             const std::vector<StabledVehicleCodec::Component>& parts) {
    // h10 CaravanComponents (FCaravanInstData, client type layout): the count, then each
    // FCaravanComponentInstance's three leaves -- EquipSlot (7 bits), ComponentItem, bIsBaseComponent -- as the
    // caravans' wagon writes them (caravan_open_codec.cpp vehicle_component_block); pkt2669 block 8 carries 9 (#1821).
    properties.write_sip(10);
    properties.write_uint16(static_cast<uint16_t>(count));
    for (size_t i = 0; i < parts.size(); ++i) {
        const uint64_t leaf = 3 * (first + i);
        properties.write_sip(leaf + 1);
        properties.write_bits(parts[i].slot, 7);
        properties.write_sip(leaf + 2);
        const auto item = ItemInstanceCodec::encode_plain(parts[i].item);
        properties.write_bit_range(item.data(), 0, item.bit_pos());
        properties.write_sip(leaf + 3);
        properties.write_bit(parts[i].base);
    }
    properties.write_sip(0);                        // end of CaravanComponents
}

BunchWriter ShipOpenCodec::stabled_vehicle_parts(const FIntrepidNetworkGUID& component, size_t count, size_t first,
                                                 const std::vector<StabledVehicleCodec::Component>& parts) {
    BunchWriter properties;
    properties.write_bit(0);                        // no checksum
    write_caravan_components(properties, count, first, parts);
    properties.write_sip(0);                        // end of rep layout
    return rep_block_for(component, properties);
}

BunchWriter ShipOpenCodec::ic_maps(const FIntrepidNetworkGUID& component, uint16_t zone, const Guid& owner,
                                   bool visible, bool gameplay) {
    BunchWriter fields;
    for (const auto& [field, flag] : {std::pair{kVisibleStateMap, visible}, std::pair{kGameplayStateMap, gameplay}}) {
        BunchWriter item;
        item.write_uint32(1);                       // ReplicationID
        item.write_uint64(zone);                    // the key
        item.write_uint32(1);                       // one player
        for (const auto word : owner) item.write_uint32(word);
        item.write_uint32(flag ? 1 : 0);
        const auto delta = delta_field(field, kInteractableFields, 2, 0, {}, item, 1);
        fields.write_bit_range(delta.data(), 0, delta.bit_pos());
    }
    return delta_block(component, fields);
}

BunchWriter ShipOpenCodec::ride_input_taken(const FIntrepidNetworkGUID& component, uint16_t zone,
                                            const FIntrepidNetworkGUID& rider,
                                            const std::optional<std::vector<Guid>>& cached_guids) {
    if (zone >= MountLinkCodec::kInteractionPoints) throw std::invalid_argument("an IC has four inputs");
    BunchWriter properties;
    properties.write_bit(0);
    properties.write_sip(3);                        // InputEffectStatuses
    properties.write_uint16(MountLinkCodec::kInteractionPoints);
    properties.write_sip(3 * zone + 1);             // Status
    properties.write_uint32(0x08000004);
    properties.write_sip(3 * zone + 2);             // bWasInteractedWith
    properties.write_bit(1);
    properties.write_sip(3 * zone + 3);             // InteractingPlayer
    write_reference(properties, rider);
    properties.write_sip(0);
    properties.write_sip(MountLinkCodec::kCurrentInputStates);
    properties.write_uint16(MountLinkCodec::kInteractionPoints);
    const uint64_t base = zone * MountLinkCodec::kInteractionStateStride;
    properties.write_sip(base + MountLinkCodec::kInteractionStateCurrent);
    properties.write_bits(kBusy, 4);
    write_guid_array(properties, base + MountLinkCodec::kInteractionStateCurrentGuids, {});
    if (cached_guids) write_guid_array(properties, base + MountLinkCodec::kInteractionStateCachedGuids, *cached_guids);
    properties.write_sip(0);
    properties.write_sip(0);
    return rep_block_for(component, properties);
}

BunchWriter ShipOpenCodec::delta_field(uint32_t field, uint32_t bound, uint32_t key, int32_t base,
                                       const std::vector<uint32_t>& deleted, const BunchWriter& items,
                                       uint32_t changed) {
    BunchWriter body;
    body.write_bit(1);                              // the boats' components lead with 1 (retail)
    body.write_uint32(key);
    body.write_int32(base);
    body.write_uint32(static_cast<uint32_t>(deleted.size()));
    body.write_uint32(changed);
    for (const auto id : deleted) body.write_uint32(id);
    body.write_bit_range(items.data(), 0, items.bit_pos());
    BunchWriter out;
    out.write_serialize_int(field, bound);
    out.write_sip(body.bit_pos());
    out.write_bit_range(body.data(), 0, body.bit_pos());
    return out;
}

BunchWriter ShipOpenCodec::delta_block(const FIntrepidNetworkGUID& component, const BunchWriter& fields) {
    if (!component.ObjectId) throw std::invalid_argument("a component block needs its GUID");
    BunchWriter out;
    out.write_bit(0);                               // a custom delta, not a rep layout stream
    out.write_bit(0);                               // addressed to a subobject
    write_intrepid_guid(out, component);
    out.write_bit(1);                               // stably named
    out.write_sip(fields.bit_pos());
    out.write_bit_range(fields.data(), 0, fields.bit_pos());
    return out;
}

BunchWriter ShipOpenCodec::stat_rows(uint32_t field, uint32_t key, int32_t base, const std::vector<StatRow>& rows) {
    BunchWriter items;
    for (const auto& row : rows) {
        items.write_uint32(row.id);
        items.write_uint64(row.stat);
        items.write_float(row.value);
    }
    return delta_field(field, kStatsFields, key, base, {}, items, static_cast<uint32_t>(rows.size()));
}

BunchWriter ShipOpenCodec::cooldown(uint32_t key, int32_t base, uint32_t item, uint64_t ability, double start,
                                    double seconds) {
    BunchWriter items;
    items.write_uint32(item);
    items.write_uint64(ability);
    items.write_bit(1);                             // triggered
    items.write_float(1.0f);                        // rate
    items.write_double(aoc::world::GameClock::to_client(start));
    items.write_double(aoc::world::GameClock::to_client(start + seconds));
    items.write_int32(1);                           // charges
    return delta_field(kCooldowns, kAbilityFields, key, base, {}, items, 1);
}

BunchWriter ShipOpenCodec::cooldown_ended(uint32_t key, int32_t base, uint32_t item) {
    return delta_field(kCooldowns, kAbilityFields, key, base, {item}, BunchWriter{}, 0);
}

BunchWriter ShipOpenCodec::effect_added(uint32_t key, int32_t base, uint32_t item, int64_t effect_id, uint64_t record,
                                        double start, const Guid& guid) {
    BunchWriter items;
    items.write_uint32(item);
    items.write_uint64(static_cast<uint64_t>(effect_id));
    items.write_uint64(record);
    items.write_double(aoc::world::GameClock::to_client(start));
    items.write_float(std::numeric_limits<float>::max());   // endless
    items.write_float(0.0f);                        // no tick
    items.write_int32(1);                           // one stack
    for (const auto word : guid) items.write_uint32(word);   // the instance
    for (const auto word : guid) items.write_uint32(word);   // its source
    items.write_bit(0);                             // not PvP
    items.write_uint64(0);                          // no node
    return delta_field(kCurrentEffects, kStatsFields, key, base, {}, items, 1);
}

BunchWriter ShipOpenCodec::effect_removed(uint32_t key, int32_t base, uint32_t item) {
    return delta_field(kCurrentEffects, kStatsFields, key, base, {item}, BunchWriter{}, 0);
}

}  // namespace aoc::protocol::emit
