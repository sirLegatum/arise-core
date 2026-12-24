// ============================================================================
//  features/duels/wire/duel_center_emitter.cpp -- see duel_center_emitter.h
//  for the wire layout and where each bit comes from.
// ============================================================================
#include "features/duels/wire/duel_center_emitter.h"

#include "net/bootstrap/netguid_allocator.h"
#include "net/npc/npc_emitter.h"
#include "protocol/emit/lingering_effect_codec.h"
#include "protocol/emit/package_map_exporter.h"
#include "world/game_clock.h"

#include <cmath>
#include <memory>
#include <stdexcept>

namespace aoc::duels {

using protocol::emit::BunchWriter;
using protocol::emit::ExportEntry;
using protocol::emit::PackageMapExporter;
using protocol::emit::write_intrepid_guid;
using aoc::net::NpcEmitter;

namespace {

void check(const DuelCenterPlacement& p) {
    if (const auto why = DuelCenterEmitter::refusal(p); !why.empty()) throw std::invalid_argument(why);
}

// One participant's six commands, element handles first + 0 .. first + 5.
void write_participant(BunchWriter& out, uint32_t first, const DuelParticipantState& who) {
    out.write_sip(first);
    out.write_bits(who.role, DuelCenterEmitter::kParticipantRoleBits);
    for (uint32_t part = 0; part < 4; ++part) {
        out.write_sip(first + 1 + part);
        out.write_uint32(who.character[part]);
    }
    out.write_sip(first + 5);
    out.write_double(aoc::world::GameClock::to_client(who.exit_radius_timestamp));
}

}  // namespace

std::string DuelCenterEmitter::refusal(const DuelCenterPlacement& p) {
    if (!p.actor.ObjectId || (p.actor.ObjectId & 1)) return "a duel center needs a dynamic (even, non-zero) actor NetGUID";
    for (const double v : {p.x_cm, p.y_cm, p.z_cm})
        if (!std::isfinite(v) || std::abs(v) > 10000000.0) return "a duel center needs a finite point inside the world";
    if (!(p.instance[0] | p.instance[1] | p.instance[2] | p.instance[3])) return "a duel center needs the duel's InstanceGuid";
    for (const auto& who : p.participants) {
        if (who.role > 1) return "a duel participant's role is Instigator (0) or Recipient (1)";
        if (!(who.character[0] | who.character[1] | who.character[2] | who.character[3])) return "a duel participant needs its CharacterGuid";
    }
    if (!p.class_default_id || !p.class_package_id) return "a duel center needs its class default's and its package's NetGUIDs";
    return {};
}

BunchWriter DuelCenterEmitter::actor_state(const DuelCenterPlacement& p) {
    check(p);
    BunchWriter out;
    out.write_bit(0);  // no checksum
    out.write_sip(kAuthServerId);
    out.write_uint32(0);
    out.write_sip(kRemoteRole);
    out.write_bits(kSimulatedProxy, kRoleBits);
    out.write_sip(kOwner);
    write_intrepid_guid(out, p.owner);
    out.write_sip(kRole);
    out.write_bits(kAuthority, kRoleBits);
    out.write_sip(kInstigator);
    write_intrepid_guid(out, p.owner);
    for (uint32_t part = 0; part < 4; ++part) {
        out.write_sip(kInstanceGuidFirst + part);
        out.write_uint32(p.instance[part]);
    }
    out.write_sip(kParticipants);
    out.write_uint16(static_cast<uint16_t>(p.participants.size()));
    for (uint32_t i = 0; i < p.participants.size(); ++i) write_participant(out, 1 + i * kElementCommands, p.participants[i]);
    out.write_sip(0);  // end of the array
    out.write_sip(0);  // end of the stream
    return out;
}

BunchWriter DuelCenterEmitter::sync_begin_time(double seconds) {
    BunchWriter stream;
    stream.write_bit(0);  // no checksum
    stream.write_sip(kSyncBeginTime);
    stream.write_double(aoc::world::GameClock::to_client(seconds));
    stream.write_sip(0);
    return protocol::emit::LingeringEffectCodec::actor_block(stream);
}

BunchWriter DuelCenterEmitter::active() {
    BunchWriter stream;
    stream.write_bit(0);  // no checksum
    stream.write_sip(kIsActive);
    stream.write_bit(1);
    stream.write_sip(0);
    return protocol::emit::LingeringEffectCodec::actor_block(stream);
}

BunchWriter DuelCenterEmitter::build_payload(const DuelCenterPlacement& p, size_t& split, bool with_exports) {
    check(p);
    const std::string path = kClassPath;
    const auto dot = path.rfind('.');
    const auto package = path.substr(0, dot);
    const auto cdo = "Default__" + path.substr(dot + 1);
    BunchWriter payload;
    split = 0;
    if (with_exports) {
        // The class default object with its package, flags 5 each and the package's checksum 0, as retail's frame 4991; no level entry.
        std::vector<ExportEntry> exports;
        ExportEntry class_entry = NpcEmitter::asset_entry({cdo.c_str(), p.class_default_id, kClassChecksum, /*has_checksum=*/true, /*no_load=*/false});
        class_entry.outer = std::make_unique<ExportEntry>(
            NpcEmitter::asset_entry({package.c_str(), p.class_package_id, 0, /*has_checksum=*/true, /*no_load=*/false}));
        exports.push_back(std::move(class_entry));
        PackageMapExporter::write_export_section(payload, exports);
        split = payload.bit_pos();
    }
    write_intrepid_guid(payload, p.actor);
    write_intrepid_guid(payload, {p.class_default_id, 0, 0});  // archetype: the class default
    write_intrepid_guid(payload, {aoc::net::bootstrap::NetGUIDAllocator::kPersistentLevel, 0, 0});
    NpcEmitter::write_spawn_transform(payload, p.x_cm, p.y_cm, p.z_cm, 0, 1.0, NpcEmitter::ZeroRotation::Omitted);
    const BunchWriter actor = actor_state(p);
    payload.write_bit(1);  // a rep layout stream
    payload.write_bit(1);  // the channel's actor itself
    payload.write_sip(actor.bit_pos());
    payload.write_bit_range(actor.data(), 0, actor.bit_pos());
    return payload;
}

std::vector<BunchWriter> DuelCenterEmitter::build_open(const DuelCenterPlacement& p, uint32_t channel, uint32_t ch_sequence, bool with_exports) {
    if (!channel || channel > 32767) throw std::invalid_argument("invalid duel center channel");
    size_t split = 0;
    const auto payload = build_payload(p, split, with_exports);
    return NpcEmitter::open_fragments(payload, split, channel, ch_sequence);
}

}  // namespace aoc::duels
