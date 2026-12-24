#include "features/dynamic_events/wire/global_quest_codec.h"

#include "protocol/wire/ue5_primitives.h"
#include "world/game_clock.h"

#include <cstring>
#include <stdexcept>

namespace aoc::dynamic_events {

namespace emit = aoc::protocol::emit;

bool GlobalQuestItem::operator==(const GlobalQuestItem& o) const {
    // Bit for bit: the wire's floats, not their values (a NaN start is the same item as itself).
    return parent == o.parent && instance == o.instance && record == o.record && marker == o.marker &&
           participants == o.participants && std::memcmp(&start, &o.start, sizeof start) == 0 &&
           location == o.location && std::memcmp(&marker_size, &o.marker_size, sizeof marker_size) == 0;
}

emit::BunchWriter GlobalQuestCodec::delta(uint32_t array_key, int32_t base_key, const std::vector<uint32_t>& deleted,
                                          const std::vector<GlobalQuestChange>& changed) {
    if (array_key == 0 || array_key > kLastArrayKey)
        throw std::invalid_argument("a FastArray's ArrayReplicationKey is above 0 and at most 0x7fffffff");
    emit::BunchWriter out;
    out.write_bit(1);  // the record's flag, 1 in every GameState record (EstateOwnerCodec::delta)
    out.write_uint32(array_key);
    out.write_int32(base_key);
    out.write_uint32(static_cast<uint32_t>(deleted.size()));
    out.write_uint32(static_cast<uint32_t>(changed.size()));
    for (const auto id : deleted) out.write_uint32(id);
    for (const auto& change : changed) write_item(out, change);
    return out;
}

emit::BunchWriter GlobalQuestCodec::record(const emit::BunchWriter& payload) {
    emit::BunchWriter out;
    out.write_serialize_int(kFieldIndex, kFieldMax);
    out.write_sip(payload.bit_pos());
    out.write_bit_range(payload.data(), 0, payload.bit_pos());
    return out;
}

void GlobalQuestCodec::write_item(emit::BunchWriter& out, const GlobalQuestChange& change) {
    if (change.handles == 0 || (change.handles & ~kAllHandles) != 0)
        throw std::invalid_argument("a global quest item carries handles 1 to 14, and at least one");
    const auto& item = change.item;
    out.write_uint32(change.id);
    out.write_bit(1);  // the lead bit: 1 in every item of the captures (WIRE.md 2.1)
    for (uint32_t handle = 1; handle <= kLastHandle; ++handle) {
        if (!(change.handles & (1u << handle))) continue;
        out.write_sip(handle);
        switch (handle) {
            case 1: case 2: case 3: case 4: out.write_uint32(item.parent[handle - 1]); break;
            case 5: case 6: case 7: case 8: out.write_uint32(item.instance[handle - 5]); break;
            case 9: out.write_uint64(item.record); break;
            case 10:
                out.write_bit(item.marker.has_value());
                if (item.marker) emit::QuestCodec::write_vector(out, *item.marker);
                break;
            case 11: out.write_int32(item.participants); break;
            case 12: out.write_double(aoc::world::GameClock::to_client(item.start)); break;
            case 13: out.write_uint64(item.location); break;
            case 14: out.write_float(item.marker_size); break;
        }
    }
    out.write_sip(0);
}

namespace {

// A reader that never reads past `end`.
struct Bits {
    const uint8_t* data;
    size_t len, pos, end;
    bool ok = true;
    uint64_t take(int n) {
        if (!ok || pos + static_cast<size_t>(n) > end) {
            ok = false;
            return 0;
        }
        return ue5::read_bits(data, len, pos, n);
    }
    uint64_t sip() {
        // SerializeIntPacked: seven bits a byte, the low bit says another follows; at most ten bytes.
        uint64_t value = 0;
        for (int shift = 0; shift < 70 && ok; shift += 7) {
            const uint64_t byte = take(8);
            value |= (byte >> 1) << shift;
            if (!(byte & 1)) return value;
        }
        ok = false;
        return 0;
    }
};

}  // namespace

std::optional<GlobalQuestDelta> GlobalQuestCodec::read_payload(const uint8_t* data, size_t data_len, size_t position,
                                                               size_t end) {
    if (end > data_len * 8 || position > end) return std::nullopt;
    Bits in{data, data_len, position, end};
    if (in.take(1) != 1 || !in.ok) return std::nullopt;
    GlobalQuestDelta out;
    out.array_key = static_cast<uint32_t>(in.take(32));
    out.base_key = static_cast<int32_t>(static_cast<uint32_t>(in.take(32)));
    const uint64_t deleted = in.take(32), changed = in.take(32);
    if (!in.ok || deleted > (end - in.pos) / 32 || changed > (end - in.pos) / 33) return std::nullopt;
    for (uint64_t i = 0; i < deleted; ++i) out.deleted.push_back(static_cast<uint32_t>(in.take(32)));
    for (uint64_t i = 0; i < changed && in.ok; ++i) {
        GlobalQuestChange change;
        change.id = static_cast<uint32_t>(in.take(32));
        if (in.take(1) != 1) return std::nullopt;
        uint32_t last = 0;
        for (;;) {
            const uint64_t handle = in.sip();
            if (!in.ok) return std::nullopt;
            if (handle == 0) break;
            if (handle <= last || handle > kLastHandle) return std::nullopt;
            last = static_cast<uint32_t>(handle);
            change.handles |= static_cast<uint16_t>(1u << handle);
            auto& item = change.item;
            switch (handle) {
                case 1: case 2: case 3: case 4: item.parent[handle - 1] = static_cast<uint32_t>(in.take(32)); break;
                case 5: case 6: case 7: case 8: item.instance[handle - 5] = static_cast<uint32_t>(in.take(32)); break;
                case 9: item.record = in.take(64); break;
                case 10:
                    if (in.take(1)) {
                        emit::QuestVector v;
                        v.header = static_cast<uint8_t>(in.take(7));
                        const int width = v.header & 63;
                        for (auto& c : v.components) c = in.take(width ? width : 64);
                        item.marker = v;
                    } else {
                        item.marker.reset();
                    }
                    break;
                case 11: item.participants = static_cast<int32_t>(static_cast<uint32_t>(in.take(32))); break;
                case 12: {
                    const uint64_t bits = in.take(64);
                    std::memcpy(&item.start, &bits, sizeof bits);
                    break;
                }
                case 13: item.location = in.take(64); break;
                case 14: {
                    const uint32_t bits = static_cast<uint32_t>(in.take(32));
                    std::memcpy(&item.marker_size, &bits, sizeof bits);
                    break;
                }
            }
        }
        out.changed.push_back(change);
    }
    if (!in.ok || in.pos != end) return std::nullopt;
    return out;
}

std::optional<GlobalQuestDelta> GlobalQuestCodec::read_record(const uint8_t* data, size_t data_len, size_t position,
                                                              size_t end, size_t* record_end) {
    if (end > data_len * 8 || position > end) return std::nullopt;
    // The index takes 6 bits for 32 under a bound of 36; the size at least one byte.
    if (end - position < 6 + 8) return std::nullopt;
    size_t pos = position;
    if (ue5::read_serialize_int(data, data_len, pos, kFieldMax) != kFieldIndex) return std::nullopt;
    Bits in{data, data_len, pos, end};
    const uint64_t size = in.sip();
    if (!in.ok || size > end - in.pos) return std::nullopt;
    const size_t payload_end = in.pos + static_cast<size_t>(size);
    auto out = read_payload(data, data_len, in.pos, payload_end);
    if (out && record_end) *record_end = payload_end;
    return out;
}

}  // namespace aoc::dynamic_events
