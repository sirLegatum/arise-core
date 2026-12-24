// Holds the bodies moved out of alignment_codec.h.
// The header's own file comment explains the thing.
#include "protocol/emit/alignment_codec.h"
#include "protocol/emit/cityhash64.h"
#include "world/game_clock.h"

namespace aoc::protocol::emit {

namespace {

uint32_t ue_hash_combine(uint32_t a, uint32_t c) {
    // UE Core HashCombine (Bob Jenkins mix, Runtime/Core/Public/Templates/TypeHash.h).
    uint32_t b = 0x9e3779b9u;
    a += b;
    a -= b; a -= c; a ^= (c >> 13);
    b -= c; b -= a; b ^= (a << 8);
    c -= a; c -= b; c ^= (b >> 13);
    a -= b; a -= c; a ^= (c >> 12);
    b -= c; b -= a; b ^= (a << 16);
    c -= a; c -= b; c ^= (b >> 5);
    a -= b; a -= c; a ^= (c >> 3);
    b -= c; b -= a; b ^= (a << 10);
    c -= a; c -= b; c ^= (b >> 15);
    return c;
}

}  // namespace

uint32_t alignment_timer_key(uint64_t record_id, const std::array<uint32_t, 4>& instance) {
    // GetTypeHash(uint64): low + high * 23 (UE TypeHash.h); FGuid hashes its 16 little-endian bytes via CityHash64.
    const uint32_t record_hash = static_cast<uint32_t>(record_id) + static_cast<uint32_t>(record_id >> 32) * 23u;
    char bytes[16];
    for (size_t i = 0; i < 4; ++i) {
        const uint32_t w = instance[i];
        bytes[4 * i + 0] = static_cast<char>(w & 0xffu);
        bytes[4 * i + 1] = static_cast<char>((w >> 8) & 0xffu);
        bytes[4 * i + 2] = static_cast<char>((w >> 16) & 0xffu);
        bytes[4 * i + 3] = static_cast<char>((w >> 24) & 0xffu);
    }
    const uint32_t guid_hash = static_cast<uint32_t>(cityhash64(std::string_view(bytes, sizeof(bytes))));
    return ue_hash_combine(record_hash, guid_hash);
}

BunchWriter AlignmentCodec::alignments_properties(const std::vector<Alignment>& alignments,
                                                  const std::vector<AlignmentTimer>& timers) {
        BunchWriter out;
        out.write_bit(0);
        out.write_sip(kAlignments);
        write_container(out, alignments, timers);
        out.write_sip(0);
        return out;
}

std::vector<Alignment> AlignmentCodec::creature_alignments(const std::vector<uint64_t>& records,
                                                           uint64_t instigator,
                                                           const std::array<uint32_t, 4>& identity) {
    std::vector<Alignment> out;
    out.reserve(records.size() + 1);
    for (const auto record : records)
        if (record != instigator) out.push_back({record, {}});
    out.push_back({instigator, {identity}});
    return out;
}

BunchWriter AlignmentCodec::creature_alignments_block(const FIntrepidNetworkGUID& component,
                                                      const std::vector<uint64_t>& records, uint64_t instigator,
                                                      const std::array<uint32_t, 4>& identity) {
    if (!component.ObjectId) throw std::invalid_argument("AlignmentComponent GUID must be set");
    return write_subobject_rep_layout_block(
        component, alignments_properties(creature_alignments(records, instigator, identity)));
}

BunchWriter AlignmentCodec::inherited_and_own_properties(const std::vector<Alignment>& inherited,
                                                         const std::vector<Alignment>& own) {
        BunchWriter out;
        out.write_bit(0);
        out.write_sip(kInheritedAlignments);
        write_container(out, inherited);
        out.write_sip(kAlignments);
        write_container(out, own);
        out.write_sip(0);
        return out;
}

void AlignmentCodec::write_container(BunchWriter& out, const std::vector<Alignment>& alignments,
                                     const std::vector<AlignmentTimer>& timers) {
        out.write_uint32(static_cast<uint32_t>(alignments.size()));
        for (const auto& alignment : alignments) {
            if (!alignment.record_id) throw std::invalid_argument("An alignment needs a record id");
            out.write_uint64(alignment.record_id);
            const auto instances = alignment.instances.empty() ? 1u
                                 : static_cast<uint32_t>(alignment.instances.size());
            out.write_uint32(instances);
            if (alignment.instances.empty()) {
                for (int part = 0; part < 4; ++part) out.write_uint32(0);
                continue;
            }
            for (const auto& instance : alignment.instances)
                for (const auto part : instance) out.write_uint32(part);
        }
        out.write_uint32(static_cast<uint32_t>(timers.size()));
        for (const auto& timer : timers) {
            if (!timer.record_id) throw std::invalid_argument("An alignment timer needs a record id");
            out.write_uint32(timer.key);
            out.write_double(aoc::world::GameClock::to_client(timer.set_at));
            out.write_uint64(timer.record_id);
            out.write_uint64(kTimerAlignmentType);
        }
}

}  // namespace aoc::protocol::emit
