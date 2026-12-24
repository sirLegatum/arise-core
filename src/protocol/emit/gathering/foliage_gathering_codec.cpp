// Holds the bodies moved out of foliage_gathering_codec.h.
// The header's own file comment explains the thing.
#include "protocol/emit/gathering/foliage_gathering_codec.h"
#include "world/game_clock.h"

#include <bit>
#include <stdexcept>

namespace aoc::protocol::emit {

FoliageInteractionRequest FoliageGatheringCodec::decode_start(const uint8_t* data, size_t bit_count, size_t pos) {
    RpcParameterReader in(data, bit_count, pos);
    // InteractionIndex: int32
    // (client type layout),
    // never sent in any capture. Read and discarded rather than
    // rejected: every RPC parameter may be omitted at its default
    // (rpc_parameters.h:7-9), so a client that does send one is not
    // sending anything this codec cannot follow.
    in.int32();
    FoliageInteractionRequest request;
    // OriginalInstanceIndex may likewise be omitted at its default, 0
    // (rpc_parameters.h:7-9); every capture sends it, but nothing here
    // requires that.
    request.original_instance_index = in.int32().value_or(0);
    if (!in.present()) throw std::invalid_argument("Foliage interaction has no FoliageName");
    const auto name = in.fname();
    if (name.hardcoded) throw std::invalid_argument("Foliage interaction names no foliage");
    request.foliage_name = name.text;
    request.foliage_name_number = name.number;
    if (!in.present()) throw std::invalid_argument("Foliage interaction has no FoliageComponentUUID");
    const auto uuid = in.fname();
    if (uuid.hardcoded) throw std::invalid_argument("Foliage interaction names no component");
    request.foliage_component_uuid = uuid.text;
    request.foliage_component_number = uuid.number;
    // FoliageState defaults to 0 (Infancy) when omitted, the same rule
    // (rpc_parameters.h:7-9); its 3 raw bits only follow a present bit
    // that is true.
    request.foliage_state = in.present() ? static_cast<uint32_t>(in.leaf(kFoliageStateBits)) : 0;
    // Every captured request consumes bit_count exactly (docs/gathering-wire.md);
    // anything left over means a half-understood parameter shape.
    if (in.position() != bit_count) throw std::invalid_argument("Foliage interaction has trailing bits");
    return request;
}

BunchWriter FoliageGatheringCodec::component(const FoliageDataFields& fields, uint64_t guid,
                                             uint32_t server_id, uint32_t randomizer) {
    BunchWriter body;
    body.write_bit(0); // checksums disabled
    body.write_sip(kDuration);
    body.write_uint32(std::bit_cast<uint32_t>(fields.duration));
    body.write_sip(kServerStartTime);
    body.write_uint64(std::bit_cast<uint64_t>(aoc::world::GameClock::to_client(fields.server_start_time)));
    body.write_sip(kOriginalInstanceIndex);
    body.write_int32(fields.original_instance_index);
    body.write_sip(kFoliageName);
    write_name(body, fields.foliage_name, fields.foliage_name_number);
    body.write_sip(kFoliageComponentUUID);
    write_name(body, fields.foliage_component_uuid, fields.foliage_component_number);
    body.write_sip(kFoliageState);
    body.write_bits(fields.foliage_state, kFoliageStateBits);
    body.write_sip(kToolRecordId);
    body.write_uint64(fields.tool_record_id);
    for (size_t i = 0; i < fields.tool_item_instance_guid.size(); ++i) {
        body.write_sip(kToolItemInstanceGuidA + i);
        body.write_uint32(fields.tool_item_instance_guid[i]);
    }
    body.write_sip(0); // handle 0: end of the property stream
    BunchWriter out;
    append_component_block(out, body, guid, /*rep_layout=*/true, server_id, randomizer);
    return out;
}

BunchWriter FoliageGatheringCodec::interrupt(int32_t original_instance_index, const std::string& foliage_name,
                                             int32_t foliage_name_number, const std::string& foliage_component_uuid,
                                             int32_t foliage_component_number) {
    BunchWriter out;
    // Every parameter written, the names in their FString form: retail's
    // pkt 191 does both, even for a name a 945 could also have sent.
    RpcParameterWriter(out)
        .int32(original_instance_index)
        .structure([&](BunchWriter& w) { w.write_fname_string(foliage_name, foliage_name_number); })
        .structure([&](BunchWriter& w) { w.write_fname_string(foliage_component_uuid, foliage_component_number); });
    return out;
}

}  // namespace aoc::protocol::emit
