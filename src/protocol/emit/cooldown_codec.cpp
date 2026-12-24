// Holds the bodies moved out of cooldown_codec.h.
// The header's own file comment explains the thing.
#include "protocol/emit/cooldown_codec.h"
#include "world/game_clock.h"

#include <stdexcept>

namespace aoc::protocol::emit {

BunchWriter CooldownCodec::cooldown(uint64_t component_guid, uint32_t array_key, uint32_t item_id,
                                    const AbilityCooldown& entry) {
    if (!component_guid || !array_key || array_key > 0x7fffffff || !item_id)
        throw std::invalid_argument("Invalid cooldown delta");
    if (!entry.ability_id) throw std::invalid_argument("A cooldown needs an ability");
    return component({component_guid, 0, 0}, false, array_key, array_key - 1, item_of(item_id, entry), 0);
}

BunchWriter CooldownCodec::cooldown_at(const FIntrepidNetworkGUID& component_guid, uint32_t array_key, uint32_t item_id,
                                       const AbilityCooldown& entry) {
    if (!component_guid.ObjectId || !array_key || array_key > 0x7fffffff || !item_id)
        throw std::invalid_argument("Invalid cooldown delta");
    if (!entry.ability_id) throw std::invalid_argument("A cooldown needs an ability");
    return component(component_guid, true, array_key, array_key - 1, item_of(item_id, entry), 0);
}

BunchWriter CooldownCodec::cooldown_ended(uint64_t component_guid, uint32_t array_key, uint32_t item_id) {
    if (!component_guid || !array_key || !item_id)
        throw std::invalid_argument("Invalid cooldown delta");
    BunchWriter item;
    item.write_uint32(item_id);
    return component({component_guid, 0, 0}, false, array_key, array_key - 1, item, 1);
}

BunchWriter CooldownCodec::cooldown_ended_at(const FIntrepidNetworkGUID& component_guid, uint32_t array_key,
                                             uint32_t base_key, uint32_t item_id) {
    if (!component_guid.ObjectId || !array_key || array_key > 0x7fffffff || base_key >= array_key || !item_id)
        throw std::invalid_argument("Invalid cooldown delta");
    BunchWriter item;
    item.write_uint32(item_id);
    return component(component_guid, true, array_key, base_key, item, 1);
}

BunchWriter CooldownCodec::item_of(uint32_t item_id, const AbilityCooldown& entry) {
    BunchWriter item;
    item.write_uint32(item_id);
    item.write_uint64(entry.ability_id);
    item.write_bit(entry.triggered);
    item.write_float(entry.seconds);
    item.write_double(aoc::world::GameClock::to_client(entry.started));
    item.write_double(aoc::world::GameClock::to_client(entry.ends));
    item.write_int32(entry.charges);
    return item;
}

BunchWriter CooldownCodec::component(const FIntrepidNetworkGUID& component_guid, bool delta_bit, uint32_t array_key,
                                     uint32_t base_key, const BunchWriter& item, uint32_t deleted) {
    BunchWriter delta;
    delta.write_uint32(array_key);
    delta.write_uint32(base_key);
    delta.write_uint32(deleted);
    delta.write_uint32(deleted ? 0 : 1);
    delta.write_bit_range(item.data(), 0, item.bit_pos());

    BunchWriter fields;
    fields.write_serialize_int(kCooldownsField, kFieldMax);
    fields.write_sip(1 + delta.bit_pos());
    fields.write_bit(delta_bit);      // clear: the legacy fast array path; set: a trade wagon's (cooldown_at)
    fields.write_bit_range(delta.data(), 0, delta.bit_pos());

    BunchWriter out;
    out.write_bit(0); out.write_bit(0);   // a custom delta on a subobject
    write_intrepid_guid(out, component_guid);
    out.write_bit(1);                     // the component is stably named
    out.write_sip(fields.bit_pos());
    out.write_bit_range(fields.data(), 0, fields.bit_pos());
    return out;
}

}  // namespace aoc::protocol::emit
