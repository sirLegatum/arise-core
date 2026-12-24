// The layout these edge cases run against is cited in src/tests/test_craft_state_codec.cpp
// (docs/crafting.md). The bit counts and values asserted below are this code's own
// output at the edges, pinned so that a change shows; they are not captured
// values, and where one disagrees with a capture the capture is right.

// Edge and refusal behaviours of FCraftItemState and its carrying RPCs (299, 842).
#include "protocol/emit/craft_state_codec.h"
#include "protocol/wire/ue5_primitives.h"
#include "world/game_clock.h"

#undef NDEBUG
#include <cassert>
#include <array>
#include <bit>
#include <cstdint>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

using namespace aoc::protocol::emit;

namespace {

PlainItemWireState make_test_item(uint64_t item_id = 0x5429e9331a2c015fULL, uint32_t quantity = 1) {
    PlainItemWireState item;
    item.instance.id = "0123456789abcdef0123456789abcdef";
    item.instance.variant.item_id = item_id;
    item.quantity = quantity;
    item.quality = 1;
    item.creation_time = 0x8de68bc80850250ULL;
    return item;
}

}  // namespace

int main() {
    // 1. Processing job status names and complete() predicate across all enum values and limits.
    {
        assert(std::string(processing_job_status_name(0)) == "Reserved");
        assert(std::string(processing_job_status_name(1)) == "Pending");
        assert(std::string(processing_job_status_name(2)) == "InProgress");
        assert(std::string(processing_job_status_name(3)) == "Complete");
        assert(std::string(processing_job_status_name(4)) == "Claimed");
        assert(std::string(processing_job_status_name(5)) == "Cancelled");
        // Values just outside and beyond the 0..5 range return "unknown".
        assert(std::string(processing_job_status_name(6)) == "unknown");
        assert(std::string(processing_job_status_name(7)) == "unknown");
        assert(std::string(processing_job_status_name(255)) == "unknown");

        StationCraftItemState state;
        for (uint16_t s = 0; s <= 255; ++s) {
            state.status = static_cast<uint8_t>(s);
            if (s == 3) {
                assert(state.complete());
            } else {
                assert(!state.complete());
            }
        }
    }

    // 2. Constants defined by CraftStateCodec.
    {
        assert(CraftStateCodec::kClientUpdateCraftingStationUI == 299);
        assert(CraftStateCodec::kServerSendProcessingStationRequest == 842);
        assert(CraftStateCodec::kProfessionXpType == 0x4de5233a47b064b0ULL);
        assert(CraftStateCodec::kAdventuringXpType == 0x52923a2d78d37dafULL);
        assert(CraftStateCodec::kAdventuringXpGuid == 0x62d14d5b567aULL);
        assert(CraftStateCodec::kProfessionXpType != CraftStateCodec::kAdventuringXpType);
        assert(CraftStateCodec::kAdventuringXpGuid != 0);
    }

    // 3. FGuid 128-bit words to 32-char hex and back: limits, case insensitivity, and refusals.
    {
        // All-zero words produce 32 zero hex characters.
        const std::array<uint32_t, 4> zeros{0, 0, 0, 0};
        assert(CraftStateCodec::guid_hex(zeros) == "00000000000000000000000000000000");
        assert((CraftStateCodec::guid_words("00000000000000000000000000000000") == zeros));

        // All-ones words produce 32 'f's.
        const std::array<uint32_t, 4> all_ones{0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff};
        assert(CraftStateCodec::guid_hex(all_ones) == "ffffffffffffffffffffffffffffffff");
        assert((CraftStateCodec::guid_words("ffffffffffffffffffffffffffffffff") == all_ones));

        // Distinct nibble patterns: verify big-endian nibble shift order within each word.
        const std::array<uint32_t, 4> words{0x01234567, 0x89abcdef, 0xfedcba98, 0x76543210};
        const std::string hex = "0123456789abcdeffedcba9876543210";
        assert(CraftStateCodec::guid_hex(words) == hex);
        assert((CraftStateCodec::guid_words(hex) == words));

        // Uppercase and mixed-case hex strings parse to identical words.
        const std::string upper_hex = "0123456789ABCDEFFEDCBA9876543210";
        const std::string mixed_hex = "0123456789AbCdEfFeDcBa9876543210";
        assert((CraftStateCodec::guid_words(upper_hex) == words));
        assert((CraftStateCodec::guid_words(mixed_hex) == words));

        // Refusals on length: empty, 31 chars (just below limit), 33 chars (just above limit).
        assert(!CraftStateCodec::guid_words("").has_value());
        assert(!CraftStateCodec::guid_words(std::string(31, '0')).has_value());
        assert(!CraftStateCodec::guid_words(std::string(33, '0')).has_value());

        // Refusals on invalid characters: non-hex at first, middle, last position.
        assert(!CraftStateCodec::guid_words("g123456789abcdeffedcba9876543210").has_value());
        assert(!CraftStateCodec::guid_words("0123456789abcdefzedcba9876543210").has_value());
        assert(!CraftStateCodec::guid_words("0123456789abcdeffedcba987654321x").has_value());
        // Hyphenated UUID formatting is rejected (size 36 with '-').
        assert(!CraftStateCodec::guid_words("01234567-89ab-cdef-fedc-ba9876543210").has_value());
    }

    // 4. craft_wire::Reader boundaries: take, guid, count32 limits, and FString UTF-8 / UTF-16 decoding.
    {
        // take(n) boundary at buffer end.
        const uint8_t byte_buf = 0xAA;
        craft_wire::Reader reader_bits{&byte_buf, 1, 0, 8};
        assert(reader_bits.take(8).has_value());
        assert(!reader_bits.take(1).has_value());

        // guid(out) boundary: requires exactly 128 bits.
        const std::array<uint8_t, 16> guid_bytes{};
        craft_wire::Reader reader_guid_short{guid_bytes.data(), guid_bytes.size(), 0, 127};
        FIntrepidNetworkGUID guid_out;
        assert(!reader_guid_short.guid(guid_out));
        craft_wire::Reader reader_guid_exact{guid_bytes.data(), guid_bytes.size(), 0, 128};
        assert(reader_guid_exact.guid(guid_out));
        assert(reader_guid_exact.pos == 128);

        // count32(max) boundary: accepted at max, rejected at max + 1.
        BunchWriter bw_count;
        bw_count.write_uint32(64);
        bw_count.write_uint32(65);
        bw_count.write_uint32(1024);
        bw_count.write_uint32(1025);
        craft_wire::Reader reader_count{bw_count.data(), bw_count.byte_size(), 0, bw_count.bit_pos()};
        assert(reader_count.count32(64) == 64u);
        assert(!reader_count.count32(64).has_value());  // 65 > 64 rejected
        reader_count.pos = 64;                          // skip to 1024
        assert(reader_count.count32(1024) == 1024u);
        assert(!reader_count.count32(1024).has_value()); // 1025 > 1024 rejected

        // FString: empty string writes length 0 (32 bits alone).
        BunchWriter bw_str_empty;
        craft_wire::write_fstring(bw_str_empty, "");
        assert(bw_str_empty.bit_pos() == 32);
        craft_wire::Reader reader_str_empty{bw_str_empty.data(), bw_str_empty.byte_size(), 0, bw_str_empty.bit_pos()};
        const auto str_empty = reader_str_empty.fstring();
        assert(str_empty.has_value() && str_empty->empty());
        assert(reader_str_empty.pos == 32);

        // FString: 1-character string ("A") writes length 2 (32 bits), 'A' (8 bits), '\0' (8 bits).
        BunchWriter bw_str_one;
        craft_wire::write_fstring(bw_str_one, "A");
        assert(bw_str_one.bit_pos() == 32 + 16);
        craft_wire::Reader reader_str_one{bw_str_one.data(), bw_str_one.byte_size(), 0, bw_str_one.bit_pos()};
        const auto str_one = reader_str_one.fstring();
        assert(str_one.has_value() && *str_one == "A");
        assert(reader_str_one.pos == 48);

        // FString length limit edge: 511 chars (units = 512) is accepted.
        const std::string text_511(511, 'z');
        BunchWriter bw_511;
        craft_wire::write_fstring(bw_511, text_511);
        craft_wire::Reader reader_511{bw_511.data(), bw_511.byte_size(), 0, bw_511.bit_pos()};
        const auto read_511 = reader_511.fstring();
        assert(read_511.has_value() && *read_511 == text_511);

        // FString length limit edge: 512 chars (units = 513 > 512) is refused.
        const std::string text_512(512, 'z');
        BunchWriter bw_512;
        craft_wire::write_fstring(bw_512, text_512);
        craft_wire::Reader reader_512{bw_512.data(), bw_512.byte_size(), 0, bw_512.bit_pos()};
        assert(!reader_512.fstring().has_value());

        // FString wide string (UTF-16, negative length): 3 units decoded to low bytes.
        BunchWriter bw_wide;
        bw_wide.write_int32(-3);
        bw_wide.write_uint16('X');
        bw_wide.write_uint16('Y');
        bw_wide.write_uint16(0);  // NUL
        craft_wire::Reader reader_wide{bw_wide.data(), bw_wide.byte_size(), 0, bw_wide.bit_pos()};
        const auto read_wide = reader_wide.fstring();
        assert(read_wide.has_value() && *read_wide == "XY");
        assert(reader_wide.pos == bw_wide.bit_pos());

        // FString wide string exceeding 512 units limit (-513) is refused.
        BunchWriter bw_wide_limit;
        bw_wide_limit.write_int32(-513);
        craft_wire::Reader reader_wide_limit{bw_wide_limit.data(), bw_wide_limit.byte_size(), 0, bw_wide_limit.bit_pos()};
        assert(!reader_wide_limit.fstring().has_value());

        // FString truncated before declared units are read.
        BunchWriter bw_str_trunc;
        bw_str_trunc.write_int32(10);
        bw_str_trunc.write_uint8('h');
        bw_str_trunc.write_uint8('i');
        craft_wire::Reader reader_str_trunc{bw_str_trunc.data(), bw_str_trunc.byte_size(), 0, bw_str_trunc.bit_pos()};
        assert(!reader_str_trunc.fstring().has_value());
    }

    // 5. Resource selection permutations (0, 1, many), struct equality, and warehouse refusal (*warehouse > 1).
    {
        // Struct equality operators.
        const CraftCost cost1{1, 10, false};
        const CraftCost cost1_same{1, 10, false};
        const CraftCost cost1_diff_rarity{2, 10, false};
        const CraftCost cost1_diff_count{1, 11, false};
        const CraftCost cost1_diff_wh{1, 10, true};
        assert(cost1 == cost1_same);
        assert(cost1 != cost1_diff_rarity);
        assert(cost1 != cost1_diff_count);
        assert(cost1 != cost1_diff_wh);

        const StationCraftResourceSelection sel1{0x1000, {cost1}};
        const StationCraftResourceSelection sel1_same{0x1000, {cost1}};
        const StationCraftResourceSelection sel1_diff_item{0x2000, {cost1}};
        assert(sel1 == sel1_same);
        assert(sel1 != sel1_diff_item);

        const CraftTagSelection tag1{{sel1}, {"tag.a", "tag.b"}};
        const CraftTagSelection tag1_same{{sel1}, {"tag.a", "tag.b"}};
        const CraftTagSelection tag1_diff_tag{{sel1}, {"tag.a"}};
        assert(tag1 == tag1_same);
        assert(tag1 != tag1_diff_tag);

        const StationCraftXpRoll xp1{0x1111, CraftStateCodec::kProfessionXpType, 200};
        const StationCraftXpRoll xp1_same{0x1111, CraftStateCodec::kProfessionXpType, 200};
        const StationCraftXpRoll xp1_diff_amount{0x1111, CraftStateCodec::kProfessionXpType, 201};
        assert(xp1 == xp1_same);
        assert(xp1 != xp1_diff_amount);

        // State with zero resources everywhere.
        StationCraftItemState state_zero;
        state_zero.recipe = 0x10;
        state_zero.quantity = 1;
        BunchWriter bw_zero;
        CraftStateCodec::write_state(bw_zero, state_zero);
        craft_wire::Reader in_zero{bw_zero.data(), bw_zero.byte_size(), 0, bw_zero.bit_pos()};
        const auto read_zero = CraftStateCodec::read_state(in_zero);
        assert(read_zero.has_value());
        assert(read_zero->general.empty() && read_zero->flexible.empty() && read_zero->tags.empty());

        // State with multiple general, flexible, and tag resources.
        StationCraftItemState state_multi;
        state_multi.recipe = 0x20;
        state_multi.quantity = 5;
        state_multi.general = {
            {0x101, {{0, 2, false}, {1, 3, true}}},
            {0x102, {{2, 5, false}}},
            {0x103, {{6, 1, true}}}
        };
        state_multi.flexible = {
            {0x201, {{3, 10, false}}},
            {0x202, {{4, 20, true}}}
        };
        state_multi.tags = {
            {{{0x301, {{0, 1, false}}}, {0x302, {{1, 2, true}}}}, {"tag.one", "tag.two"}},
            {{}, {"tag.three"}}
        };
        BunchWriter bw_multi;
        CraftStateCodec::write_state(bw_multi, state_multi);
        craft_wire::Reader in_multi{bw_multi.data(), bw_multi.byte_size(), 0, bw_multi.bit_pos()};
        const auto read_multi = CraftStateCodec::read_state(in_multi);
        assert(read_multi.has_value());
        assert((read_multi->general == state_multi.general));
        assert((read_multi->flexible == state_multi.flexible));
        assert((read_multi->tags == state_multi.tags));

        // Refusal: warehouse field > 1 (*warehouse > 1 in read_selection).
        BunchWriter bw_wh_bad;
        bw_wh_bad.write_uint64(1); bw_wh_bad.write_uint64(2); bw_wh_bad.write_uint64(0);
        bw_wh_bad.write_uint32(0); bw_wh_bad.write_int32(1);
        bw_wh_bad.write_int32(1);  // general count = 1
        bw_wh_bad.write_uint64(0x100); // item
        bw_wh_bad.write_int32(1);  // costs count = 1
        bw_wh_bad.write_uint8(0);  // rarity
        bw_wh_bad.write_int32(5);  // count
        bw_wh_bad.write_uint32(2); // warehouse = 2 -> illegal!
        craft_wire::Reader in_wh_bad{bw_wh_bad.data(), bw_wh_bad.byte_size(), 0, bw_wh_bad.bit_pos()};
        assert(!CraftStateCodec::read_state(in_wh_bad).has_value());

        // Costs count > 1024 limit in read_selection.
        BunchWriter bw_costs_max;
        bw_costs_max.write_uint64(1); bw_costs_max.write_uint64(2); bw_costs_max.write_uint64(0);
        bw_costs_max.write_uint32(0); bw_costs_max.write_int32(1);
        bw_costs_max.write_int32(1);   // general count = 1
        bw_costs_max.write_uint64(0x100); // item
        bw_costs_max.write_int32(1025); // costs count = 1025 > 1024 -> illegal!
        craft_wire::Reader in_costs_max{bw_costs_max.data(), bw_costs_max.byte_size(), 0, bw_costs_max.bit_pos()};
        assert(!CraftStateCodec::read_state(in_costs_max).has_value());
    }

    // 6. Field-by-field bitstream verification with ue5 decoders, asserting at == bw.bit_pos().
    {
        StationCraftItemState state;
        state.recipe = 0x1122334455667788ULL;
        state.sub_recipe = 0x99aabbccddeeff00ULL;
        // Unix time on the server; the wire carries it on the client's clock, 123456.75 s after its epoch.
        state.start_time = static_cast<double>(aoc::world::GameClock::epoch()) + 123456.75;
        state.duration = 45.5f;
        state.quantity = 10;
        state.general = {{0x0102030405060708ULL, {{1, 5, false}, {2, 12, true}}}};
        state.flexible = {{0x0807060504030201ULL, {{4, 1, false}}}};
        state.tags = {{{{0x1111222233334444ULL, {{0, 3, false}}}}, {"Item.Resource.Raw.Wood"}}};
        state.transaction = {0x12345678, 0x9abcdef0, 0x0fedcba9, 0x87654321};
        state.craft_id = {0x11111111, 0x22222222, 0x33333333, 0x44444444};
        state.status = static_cast<uint8_t>(ProcessingJobStatus::Complete);
        state.xp_rolls = {{0xaaaabbbbccccddddULL, CraftStateCodec::kProfessionXpType, 500}};
        state.item_rolls = {make_test_item(0xfeedbeefcafebabeULL, 128)};
        state.node_xp = 150;
        state.guild_xp = 75;
        state.player_level_at_queue = 15;
        state.uses_exact_items = 1;
        state.pad_b5 = 0x5a;

        BunchWriter bw;
        CraftStateCodec::write_state(bw, state);

        const uint8_t* data = bw.data();
        const size_t len = bw.byte_size();
        size_t at = 0;

        // recipe (64 bits), sub_recipe (64 bits)
        assert(ue5::read_bits(data, len, at, 64) == state.recipe);
        assert(ue5::read_bits(data, len, at, 64) == state.sub_recipe);

        // start_time (64 bits, double bit-cast), duration (32 bits, float bit-cast)
        const uint64_t raw_start = ue5::read_bits(data, len, at, 64);
        assert(std::bit_cast<double>(raw_start) == 123456.75);
        const uint32_t raw_dur = static_cast<uint32_t>(ue5::read_bits(data, len, at, 32));
        assert(std::bit_cast<float>(raw_dur) == state.duration);

        // quantity (32 bits)
        assert(static_cast<int32_t>(ue5::read_bits(data, len, at, 32)) == state.quantity);

        // general resources: count (32 bits), then selection (item 64, count 32, costs)
        assert(ue5::read_bits(data, len, at, 32) == 1);
        assert(ue5::read_bits(data, len, at, 64) == 0x0102030405060708ULL);
        assert(ue5::read_bits(data, len, at, 32) == 2);
        assert(ue5::read_bits(data, len, at, 8) == 1);
        assert(static_cast<int32_t>(ue5::read_bits(data, len, at, 32)) == 5);
        assert(ue5::read_bits(data, len, at, 32) == 0);
        assert(ue5::read_bits(data, len, at, 8) == 2);
        assert(static_cast<int32_t>(ue5::read_bits(data, len, at, 32)) == 12);
        assert(ue5::read_bits(data, len, at, 32) == 1);

        // flexible resources
        assert(ue5::read_bits(data, len, at, 32) == 1);
        assert(ue5::read_bits(data, len, at, 64) == 0x0807060504030201ULL);
        assert(ue5::read_bits(data, len, at, 32) == 1);
        assert(ue5::read_bits(data, len, at, 8) == 4);
        assert(static_cast<int32_t>(ue5::read_bits(data, len, at, 32)) == 1);
        assert(ue5::read_bits(data, len, at, 32) == 0);

        // tag resources
        assert(ue5::read_bits(data, len, at, 32) == 1);
        assert(ue5::read_bits(data, len, at, 32) == 1);
        assert(ue5::read_bits(data, len, at, 64) == 0x1111222233334444ULL);
        assert(ue5::read_bits(data, len, at, 32) == 1);
        assert(ue5::read_bits(data, len, at, 8) == 0);
        assert(static_cast<int32_t>(ue5::read_bits(data, len, at, 32)) == 3);
        assert(ue5::read_bits(data, len, at, 32) == 0);
        assert(ue5::read_bits(data, len, at, 32) == 1);
        const std::string tag_str = "Item.Resource.Raw.Wood";
        assert(ue5::read_bits(data, len, at, 32) == tag_str.size() + 1);
        for (char c : tag_str) assert(ue5::read_bits(data, len, at, 8) == static_cast<uint8_t>(c));
        assert(ue5::read_bits(data, len, at, 8) == 0);

        // transaction and craft_id FGuids: 4 x 32 bits each
        for (uint32_t word : state.transaction) assert(ue5::read_bits(data, len, at, 32) == word);
        for (uint32_t word : state.craft_id) assert(ue5::read_bits(data, len, at, 32) == word);

        // status and fuel
        assert(ue5::read_bits(data, len, at, 8) == static_cast<uint8_t>(ProcessingJobStatus::Complete));
        assert(ue5::read_bits(data, len, at, 32) == 0);

        // Complete rolls: xp_rolls count (32 bits), xp_roll (3 x 64 bits)
        assert(ue5::read_bits(data, len, at, 32) == 1);
        assert(ue5::read_bits(data, len, at, 64) == 0xaaaabbbbccccddddULL);
        assert(ue5::read_bits(data, len, at, 64) == CraftStateCodec::kProfessionXpType);
        assert(ue5::read_bits(data, len, at, 64) == 500);

        // item_rolls count (32 bits), item roll via ItemInstance NetSerialize
        assert(ue5::read_bits(data, len, at, 32) == 1);
        assert(ue5::read_bits(data, len, at, 1) == 1);  // present bit
        assert(ue5::read_bits(data, len, at, 64) == 0xfeedbeefcafebabeULL);
        // quantity 128 requires 2 bytes in SIP (16 bits)
        assert(ue5::read_sip(data, len, at) == 128);
        assert(ue5::read_sip(data, len, at) == 1);  // quality
        assert(ue5::read_sip(data, len, at) == 0);  // enchantment
        assert(ue5::read_sip(data, len, at) == 0);  // tempering
        assert(ue5::read_bits(data, len, at, 32) == 0);  // gems
        const uint32_t item_dur = static_cast<uint32_t>(ue5::read_bits(data, len, at, 32));
        assert(std::bit_cast<float>(item_dur) == 0.0f);
        assert(ue5::read_bits(data, len, at, 32) == 0);  // bIsStolen copy 1
        assert(ue5::read_bits(data, len, at, 32) == 0x01234567);  // guid word 0
        assert(ue5::read_bits(data, len, at, 32) == 0x89abcdef);  // guid word 1
        assert(ue5::read_bits(data, len, at, 32) == 0x01234567);  // guid word 2
        assert(ue5::read_bits(data, len, at, 32) == 0x89abcdef);  // guid word 3
        assert(ue5::read_bits(data, len, at, 64) == 0x8de68bc80850250ULL);  // creation_time
        for (int i = 0; i < 4; ++i) assert(ue5::read_bits(data, len, at, 32) == 0);  // crate copy 1
        assert(ue5::read_bits(data, len, at, 1) == 0);  // bIsStolen copy 2
        assert(ue5::read_bits(data, len, at, 32) == 0x01234567);  // guid word 0 copy 2
        assert(ue5::read_bits(data, len, at, 32) == 0x89abcdef);  // guid word 1 copy 2
        assert(ue5::read_bits(data, len, at, 32) == 0x01234567);  // guid word 2 copy 2
        assert(ue5::read_bits(data, len, at, 32) == 0x89abcdef);  // guid word 3 copy 2
        assert(ue5::read_bits(data, len, at, 64) == 0x8de68bc80850250ULL);  // creation_time copy 2
        assert(ue5::read_bits(data, len, at, 64) == 0);  // node
        for (int i = 0; i < 4; ++i) assert(ue5::read_bits(data, len, at, 32) == 0);  // crate copy 2
        assert(ue5::read_bits(data, len, at, 64) == 0);  // lock expiration
        assert(ue5::read_bits(data, len, at, 6) == 0);   // stats
        assert(ue5::read_bits(data, len, at, 32) == 0);  // cooldowns
        assert(ue5::read_bits(data, len, at, 32) == 0);  // custom data
        assert(ue5::read_bits(data, len, at, 64) == 0);  // synchronized_time

        // node_xp, guild_xp, player_level_at_queue (32 bits each)
        assert(static_cast<int32_t>(ue5::read_bits(data, len, at, 32)) == 150);
        assert(static_cast<int32_t>(ue5::read_bits(data, len, at, 32)) == 75);
        assert(static_cast<int32_t>(ue5::read_bits(data, len, at, 32)) == 15);

        // uses_exact_items (32 bits) and pad_b5 (8 bits)
        assert(ue5::read_bits(data, len, at, 32) == 1);
        assert(ue5::read_bits(data, len, at, 8) == 0x5a);

        // Entire bitstream was accounted for.
        assert(at == bw.bit_pos());

        // Full round-trip read through CraftStateCodec::read_state.
        craft_wire::Reader reader{bw.data(), bw.byte_size(), 0, bw.bit_pos()};
        const auto read_state = CraftStateCodec::read_state(reader);
        assert(read_state.has_value());
        assert(read_state->recipe == state.recipe);
        assert(read_state->start_time == state.start_time);
        assert(read_state->duration == state.duration);
        assert(read_state->quantity == state.quantity);
        assert((read_state->general == state.general));
        assert((read_state->flexible == state.flexible));
        assert((read_state->tags == state.tags));
        assert(read_state->transaction == state.transaction);
        assert(read_state->craft_id == state.craft_id);
        assert(read_state->status == state.status);
        assert((read_state->xp_rolls == state.xp_rolls));
        assert(read_state->item_rolls.size() == 1);
        assert(read_state->item_rolls[0].quantity == 128);
        assert(read_state->node_xp == 150);
        assert(read_state->guild_xp == 75);
        assert(read_state->player_level_at_queue == 15);
        assert(read_state->uses_exact_items == 1);
        assert(read_state->pad_b5 == 0x5a);
    }

    // 7. Item count needing a second byte: 7-bit vs 8-bit SerializeIntPacked (127 vs 128).
    {
        const auto item1 = make_test_item(0x100, 1);
        const auto item127 = make_test_item(0x100, 127);
        const auto item128 = make_test_item(0x100, 128);
        const auto item250 = make_test_item(0x100, 250);

        const auto bw1 = ItemInstanceCodec::encode_plain(item1);
        const auto bw127 = ItemInstanceCodec::encode_plain(item127);
        const auto bw128 = ItemInstanceCodec::encode_plain(item128);
        const auto bw250 = ItemInstanceCodec::encode_plain(item250);

        // 1 and 127 both fit into 1 SIP byte (7 data bits); 128 and 250 need 2 bytes (continuation bit).
        assert(bw127.bit_pos() == bw1.bit_pos());
        assert(bw128.bit_pos() == bw1.bit_pos() + 8);
        assert(bw250.bit_pos() == bw1.bit_pos() + 8);

        // SIP reader directly demonstrates 8-bit vs 16-bit advance.
        BunchWriter sip_writer;
        sip_writer.write_sip(127);
        sip_writer.write_sip(128);
        size_t sip_at = 0;
        assert(ue5::read_sip(sip_writer.data(), sip_writer.byte_size(), sip_at) == 127);
        assert(sip_at == 8);
        assert(ue5::read_sip(sip_writer.data(), sip_writer.byte_size(), sip_at) == 128);
        assert(sip_at == 24);
    }

    // 8. Rolls present ONLY when Status is Complete (3) and absent for every other status.
    {
        StationCraftItemState state;
        state.recipe = 0x500;
        state.xp_rolls = {{0x1, CraftStateCodec::kProfessionXpType, 100}, {0x2, CraftStateCodec::kAdventuringXpType, 50}};
        state.item_rolls = {make_test_item(0x10, 1)};
        state.node_xp = 10;
        state.guild_xp = 20;
        state.player_level_at_queue = 30;

        // Status Complete (3): rolls written to stream.
        state.status = static_cast<uint8_t>(ProcessingJobStatus::Complete);
        BunchWriter bw_comp;
        CraftStateCodec::write_state(bw_comp, state);
        craft_wire::Reader reader_comp{bw_comp.data(), bw_comp.byte_size(), 0, bw_comp.bit_pos()};
        const auto read_comp = CraftStateCodec::read_state(reader_comp);
        assert(read_comp.has_value());
        assert(read_comp->xp_rolls.size() == 2);
        assert(read_comp->item_rolls.size() == 1);
        assert(read_comp->node_xp == 10 && read_comp->guild_xp == 20 && read_comp->player_level_at_queue == 30);

        // All non-Complete statuses: 0 (Reserved), 1 (Pending), 2 (InProgress), 4 (Claimed), 5 (Cancelled), 6 (out of enum).
        for (uint8_t st : {0, 1, 2, 4, 5, 6}) {
            state.status = st;
            BunchWriter bw_non_comp;
            CraftStateCodec::write_state(bw_non_comp, state);
            craft_wire::Reader reader_non_comp{bw_non_comp.data(), bw_non_comp.byte_size(), 0, bw_non_comp.bit_pos()};
            const auto read_non_comp = CraftStateCodec::read_state(reader_non_comp);
            assert(read_non_comp.has_value());
            assert(read_non_comp->status == st);
            assert(read_non_comp->xp_rolls.empty());
            assert(read_non_comp->item_rolls.empty());
            assert(read_non_comp->node_xp == 0);
            assert(read_non_comp->guild_xp == 0);
            assert(read_non_comp->player_level_at_queue == 0);

            // Wire size difference equals the omitted roll fields:
            // 32 (xp count) + 2 * 192 (xp rolls) + 32 (item count) + item_wire_bits + 3 * 32 (node, guild, level).
            const size_t item_bits = ItemInstanceCodec::encode_plain(state.item_rolls[0]).bit_pos();
            const size_t expected_roll_bits = 32 + 2 * 192 + 32 + item_bits + 96;
            assert(bw_comp.bit_pos() - bw_non_comp.bit_pos() == expected_roll_bits);
        }
    }

    // 9. Job state lifecycle progression: Pending -> InProgress -> Complete -> Claimed -> Cancelled.
    {
        StationCraftItemState job;
        job.recipe = 0x900;
        job.quantity = 1;

        // Step 1: Queued as Pending
        job.status = static_cast<uint8_t>(ProcessingJobStatus::Pending);
        BunchWriter bw1; CraftStateCodec::write_state(bw1, job);
        assert(!job.complete());
        craft_wire::Reader r1{bw1.data(), bw1.byte_size(), 0, bw1.bit_pos()};
        assert(CraftStateCodec::read_state(r1)->status == 1);

        // Step 2: Promoted to InProgress
        job.status = static_cast<uint8_t>(ProcessingJobStatus::InProgress);
        BunchWriter bw2; CraftStateCodec::write_state(bw2, job);
        assert(!job.complete());
        assert(bw2.bit_pos() == bw1.bit_pos());
        craft_wire::Reader r2{bw2.data(), bw2.byte_size(), 0, bw2.bit_pos()};
        assert(CraftStateCodec::read_state(r2)->status == 2);

        // Step 3: Finished as Complete with rolls
        job.status = static_cast<uint8_t>(ProcessingJobStatus::Complete);
        job.xp_rolls = {{0x1, CraftStateCodec::kProfessionXpType, 100}};
        job.item_rolls = {make_test_item(0x10, 1)};
        BunchWriter bw3; CraftStateCodec::write_state(bw3, job);
        assert(job.complete());
        assert(bw3.bit_pos() > bw2.bit_pos());
        craft_wire::Reader r3{bw3.data(), bw3.byte_size(), 0, bw3.bit_pos()};
        const auto read3 = CraftStateCodec::read_state(r3);
        assert(read3->status == 3 && !read3->xp_rolls.empty() && !read3->item_rolls.empty());

        // Step 4: Claimed (rolls are no longer sent on wire)
        job.status = static_cast<uint8_t>(ProcessingJobStatus::Claimed);
        BunchWriter bw4; CraftStateCodec::write_state(bw4, job);
        assert(!job.complete());
        assert(bw4.bit_pos() == bw1.bit_pos());
        craft_wire::Reader r4{bw4.data(), bw4.byte_size(), 0, bw4.bit_pos()};
        assert(CraftStateCodec::read_state(r4)->status == 4);

        // Step 5: Cancelled
        job.status = static_cast<uint8_t>(ProcessingJobStatus::Cancelled);
        BunchWriter bw5; CraftStateCodec::write_state(bw5, job);
        assert(!job.complete());
        assert(bw5.bit_pos() == bw1.bit_pos());
        craft_wire::Reader r5{bw5.data(), bw5.byte_size(), 0, bw5.bit_pos()};
        assert(CraftStateCodec::read_state(r5)->status == 5);
    }

    // 10. bUsesExactItems set and clear, and pad_b5 (+0xB5).
    {
        StationCraftItemState state;
        state.recipe = 0x300;

        // Clear (0) vs Set (1) vs non-standard value
        state.uses_exact_items = 0;
        state.pad_b5 = 0;
        BunchWriter bw_clear; CraftStateCodec::write_state(bw_clear, state);
        craft_wire::Reader r_clear{bw_clear.data(), bw_clear.byte_size(), 0, bw_clear.bit_pos()};
        assert(CraftStateCodec::read_state(r_clear)->uses_exact_items == 0);

        state.uses_exact_items = 1;
        state.pad_b5 = 0xa5;
        BunchWriter bw_set; CraftStateCodec::write_state(bw_set, state);
        craft_wire::Reader r_set{bw_set.data(), bw_set.byte_size(), 0, bw_set.bit_pos()};
        const auto read_set = CraftStateCodec::read_state(r_set);
        assert(read_set->uses_exact_items == 1);
        assert(read_set->pad_b5 == 0xa5);

        state.uses_exact_items = 42;
        state.pad_b5 = 0xff;
        BunchWriter bw_custom; CraftStateCodec::write_state(bw_custom, state);
        craft_wire::Reader r_custom{bw_custom.data(), bw_custom.byte_size(), 0, bw_custom.bit_pos()};
        const auto read_custom = CraftStateCodec::read_state(r_custom);
        assert(read_custom->uses_exact_items == 42);
        assert(read_custom->pad_b5 == 0xff);
    }

    // 11. Fuel items serialization and count limit (16).
    {
        StationCraftItemState state_fuel;
        state_fuel.recipe = 0x700;
        state_fuel.fuel = {make_test_item(0x1000, 3)};
        BunchWriter bw_fuel;
        CraftStateCodec::write_state(bw_fuel, state_fuel);
        craft_wire::Reader r_fuel{bw_fuel.data(), bw_fuel.byte_size(), 0, bw_fuel.bit_pos()};
        const auto read_fuel = CraftStateCodec::read_state(r_fuel);
        assert(read_fuel.has_value());
        assert(read_fuel->fuel.size() == 1);
        assert(read_fuel->fuel[0].instance.variant.item_id == 0x1000);
        assert(read_fuel->fuel[0].quantity == 3);

        // Fuel count > 16 rejected.
        BunchWriter bw_fuel_bad;
        bw_fuel_bad.write_uint64(1); bw_fuel_bad.write_uint64(2); bw_fuel_bad.write_uint64(0);
        bw_fuel_bad.write_uint32(0); bw_fuel_bad.write_int32(1);
        bw_fuel_bad.write_int32(0); bw_fuel_bad.write_int32(0); bw_fuel_bad.write_int32(0);
        for (int i = 0; i < 8; ++i) bw_fuel_bad.write_uint32(0);
        bw_fuel_bad.write_uint8(1);  // status Pending
        bw_fuel_bad.write_int32(17); // fuel count = 17 > 16 -> illegal!
        craft_wire::Reader r_fuel_bad{bw_fuel_bad.data(), bw_fuel_bad.byte_size(), 0, bw_fuel_bad.bit_pos()};
        assert(!CraftStateCodec::read_state(r_fuel_bad).has_value());
    }

    // 12. RPC 842 ServerSendProcessingStationRequest: 3-bit RequestType edges, presence combinations, and refusals.
    {
        // 3-bit RequestType: test 0, 1, 2, 3, 4 (Claimed), 5 (Cancelled), 6, 7 (3-bit max).
        for (uint8_t req_type = 0; req_type <= 7; ++req_type) {
            ProcessingStationRequest req;
            req.request = req_type;
            req.warehouse = (req_type % 2 == 1);
            const auto bw = CraftStateCodec::processing_request_parameters(req);
            // Wire shape: [0 station][0 state][1 request][3 bits req_type][1 bit warehouse] = 7 bits.
            assert(bw.bit_pos() == 1 + 1 + 1 + 3 + 1);

            size_t at = 3;  // skip station, state, request presence bits
            assert(ue5::read_bits(bw.data(), bw.byte_size(), at, 3) == req_type);
            assert(ue5::read_bits(bw.data(), bw.byte_size(), at, 1) == (req.warehouse ? 1 : 0));
            assert(at == 7);

            const auto decoded = CraftStateCodec::read_processing_request(bw.data(), bw.byte_size(), 0, bw.bit_pos());
            assert(decoded.has_value());
            assert(!decoded->station.has_value());
            assert(!decoded->state.has_value());
            assert(decoded->request.has_value() && *decoded->request == req_type);
            assert(decoded->warehouse == req.warehouse);
        }

        // Bare 842: no station, no state, no request, warehouse false -> 4 bits.
        ProcessingStationRequest bare_false;
        bare_false.warehouse = false;
        const auto bw_bare_f = CraftStateCodec::processing_request_parameters(bare_false);
        assert(bw_bare_f.bit_pos() == 4);
        const auto dec_bare_f = CraftStateCodec::read_processing_request(bw_bare_f.data(), bw_bare_f.byte_size(), 0, 4);
        assert(dec_bare_f.has_value() && !dec_bare_f->station && !dec_bare_f->state && !dec_bare_f->request && !dec_bare_f->warehouse);

        // Bare 842: warehouse true -> 4 bits.
        ProcessingStationRequest bare_true;
        bare_true.warehouse = true;
        const auto bw_bare_t = CraftStateCodec::processing_request_parameters(bare_true);
        assert(bw_bare_t.bit_pos() == 4);
        const auto dec_bare_t = CraftStateCodec::read_processing_request(bw_bare_t.data(), bw_bare_t.byte_size(), 0, 4);
        assert(dec_bare_t.has_value() && dec_bare_t->warehouse);

        // Station present with state and request.
        ProcessingStationRequest full;
        full.station = FIntrepidNetworkGUID{0x4444ULL, 1, 0};
        full.state = StationCraftItemState{};
        full.state->recipe = 0x888;
        full.request = static_cast<uint8_t>(ProcessingJobStatus::Claimed);
        full.warehouse = true;
        const auto bw_full = CraftStateCodec::processing_request_parameters(full);
        const auto dec_full = CraftStateCodec::read_processing_request(bw_full.data(), bw_full.byte_size(), 0, bw_full.bit_pos());
        assert(dec_full.has_value());
        assert(dec_full->station && dec_full->station->ObjectId == 0x4444ULL);
        assert(dec_full->state && dec_full->state->recipe == 0x888);
        assert(dec_full->request && *dec_full->request == 4);
        assert(dec_full->warehouse);

        // 842 Refusal: extra bit remaining (pos != end).
        BunchWriter bw_extra = bw_bare_f;
        bw_extra.write_bit(1);
        assert(!CraftStateCodec::read_processing_request(bw_extra.data(), bw_extra.byte_size(), 0, bw_extra.bit_pos()).has_value());

        // 842 Refusal: 1 bit short of expected payload.
        assert(!CraftStateCodec::read_processing_request(bw_full.data(), bw_full.byte_size(), 0, bw_full.bit_pos() - 1).has_value());

        // 842 Refusal: station presence bit 1, but truncated GUID (only 64 bits).
        BunchWriter bw_short_station;
        bw_short_station.write_bit(1);
        bw_short_station.write_uint64(0x123);
        assert(!CraftStateCodec::read_processing_request(bw_short_station.data(), bw_short_station.byte_size(), 0, bw_short_station.bit_pos()).has_value());

        // 842 Refusal: request presence bit 1, but fewer than 3 bits provided.
        BunchWriter bw_short_req;
        bw_short_req.write_bit(0);  // no station
        bw_short_req.write_bit(0);  // no state
        bw_short_req.write_bit(1);  // request present
        bw_short_req.write_bits(1, 2);  // only 2 bits instead of 3
        assert(!CraftStateCodec::read_processing_request(bw_short_req.data(), bw_short_req.byte_size(), 0, bw_short_req.bit_pos()).has_value());
    }

    // 13. RPC 299 ClientUpdateCraftingStationUI: write_states throw at limit, read_states bounds, and refusals.
    {
        // write_states throws std::invalid_argument when states.size() > 0xFFFF (65535).
        std::vector<StationCraftItemState> too_many(0x10000);
        bool threw = false;
        try {
            BunchWriter out;
            CraftStateCodec::write_states(out, too_many);
        } catch (const std::invalid_argument&) {
            threw = true;
        }
        assert(threw);
        too_many.clear();
        too_many.shrink_to_fit();

        // Exact limit boundary: states.size() == 0xFFFF (65535) does not throw.
        std::vector<StationCraftItemState> at_limit(0xFFFF);
        bool threw_limit = false;
        try {
            BunchWriter out;
            CraftStateCodec::write_states(out, at_limit);
        } catch (const std::invalid_argument&) {
            threw_limit = true;
        }
        assert(!threw_limit);
        at_limit.clear();
        at_limit.shrink_to_fit();

        // read_states count limit: count 257 (> 256) is refused.
        BunchWriter bw_states_bad;
        bw_states_bad.write_bit(1);
        bw_states_bad.write_uint16(257);
        craft_wire::Reader r_states_bad{bw_states_bad.data(), bw_states_bad.byte_size(), 0, bw_states_bad.bit_pos()};
        assert(!CraftStateCodec::read_states(r_states_bad).has_value());

        // read_states empty cases: presence bit 0 returns empty vector (1 bit consumed).
        BunchWriter bw_empty_states;
        bw_empty_states.write_bit(0);
        craft_wire::Reader r_empty_states{bw_empty_states.data(), bw_empty_states.byte_size(), 0, bw_empty_states.bit_pos()};
        const auto res_empty = CraftStateCodec::read_states(r_empty_states);
        assert(res_empty.has_value() && res_empty->empty());
        assert(r_empty_states.pos == 1);

        // read_states: presence bit 1, count 0 returns empty vector (17 bits consumed).
        BunchWriter bw_zero_count;
        bw_zero_count.write_bit(1);
        bw_zero_count.write_uint16(0);
        craft_wire::Reader r_zero_count{bw_zero_count.data(), bw_zero_count.byte_size(), 0, bw_zero_count.bit_pos()};
        const auto res_zero = CraftStateCodec::read_states(r_zero_count);
        assert(res_zero.has_value() && res_zero->empty());
        assert(r_zero_count.pos == 17);

        // Multiple states in RPC 299: verifies ordering is preserved.
        StationCraftItemState s1; s1.recipe = 101; s1.status = 2; // InProgress
        StationCraftItemState s2; s2.recipe = 102; s2.status = 1; // Pending
        StationCraftItemState s3; s3.recipe = 103; s3.status = 3; // Complete
        const FIntrepidNetworkGUID station{0x9999ULL, 2, 1};
        const auto bw_299 = CraftStateCodec::update_station_ui_parameters(station, std::vector<StationCraftItemState>{s1, s2, s3});
        const auto read_299 = CraftStateCodec::read_update_station_ui(bw_299.data(), bw_299.byte_size(), 0, bw_299.bit_pos());
        assert(read_299.has_value() && read_299->station);
        assert(read_299->station->ObjectId == 0x9999ULL && read_299->station->ServerId == 2 && read_299->station->Randomizer == 1);
        assert(read_299->states.size() == 3);
        assert(read_299->states[0].recipe == 101 && read_299->states[0].status == 2);
        assert(read_299->states[1].recipe == 102 && read_299->states[1].status == 1);
        assert(read_299->states[2].recipe == 103 && read_299->states[2].status == 3);

        // 299 Station absent (station presence bit 0): returns UpdateStationUi with !station.has_value().
        BunchWriter bw_no_station;
        bw_no_station.write_bit(0);  // station absent
        CraftStateCodec::write_states(bw_no_station, std::vector<StationCraftItemState>{s1});
        const auto read_no_station = CraftStateCodec::read_update_station_ui(bw_no_station.data(), bw_no_station.byte_size(), 0, bw_no_station.bit_pos());
        assert(read_no_station.has_value() && !read_no_station->station.has_value());
        assert(read_no_station->states.size() == 1 && read_no_station->states[0].recipe == 101);

        // 299 Refusal: trailing bits.
        BunchWriter bw_299_extra = bw_299;
        bw_299_extra.write_bit(1);
        assert(!CraftStateCodec::read_update_station_ui(bw_299_extra.data(), bw_299_extra.byte_size(), 0, bw_299_extra.bit_pos()).has_value());

        // 299 Refusal: truncated station GUID.
        BunchWriter bw_short_299;
        bw_short_299.write_bit(1);
        bw_short_299.write_uint64(0x123);  // 64 bits instead of 128
        assert(!CraftStateCodec::read_update_station_ui(bw_short_299.data(), bw_short_299.byte_size(), 0, bw_short_299.bit_pos()).has_value());
    }

    // 14. Collection count limits in read_state: general, flexible, tags, tag.resources, tag.tags, xp_rolls, item_rolls.
    {
        // Helper lambda to write standard header up to quantity.
        auto write_header = [](BunchWriter& bw) {
            bw.write_uint64(1); bw.write_uint64(2); bw.write_uint64(0);
            bw.write_uint32(0); bw.write_int32(1);
        };

        // General count 65 (> 64) rejected.
        BunchWriter bw_gen_limit;
        write_header(bw_gen_limit);
        bw_gen_limit.write_int32(65);
        craft_wire::Reader r_gen{bw_gen_limit.data(), bw_gen_limit.byte_size(), 0, bw_gen_limit.bit_pos()};
        assert(!CraftStateCodec::read_state(r_gen).has_value());

        // Flexible count 65 (> 64) rejected.
        BunchWriter bw_flex_limit;
        write_header(bw_flex_limit);
        bw_flex_limit.write_int32(0);  // general = 0
        bw_flex_limit.write_int32(65); // flexible = 65
        craft_wire::Reader r_flex{bw_flex_limit.data(), bw_flex_limit.byte_size(), 0, bw_flex_limit.bit_pos()};
        assert(!CraftStateCodec::read_state(r_flex).has_value());

        // Tags count 65 (> 64) rejected.
        BunchWriter bw_tags_limit;
        write_header(bw_tags_limit);
        bw_tags_limit.write_int32(0);  // general = 0
        bw_tags_limit.write_int32(0);  // flexible = 0
        bw_tags_limit.write_int32(65); // tags = 65
        craft_wire::Reader r_tags{bw_tags_limit.data(), bw_tags_limit.byte_size(), 0, bw_tags_limit.bit_pos()};
        assert(!CraftStateCodec::read_state(r_tags).has_value());

        // Inside tag: resources count 65 (> 64) rejected.
        BunchWriter bw_tag_res_limit;
        write_header(bw_tag_res_limit);
        bw_tag_res_limit.write_int32(0);  // general = 0
        bw_tag_res_limit.write_int32(0);  // flexible = 0
        bw_tag_res_limit.write_int32(1);  // tags = 1
        bw_tag_res_limit.write_int32(65); // tag.resources = 65
        craft_wire::Reader r_tag_res{bw_tag_res_limit.data(), bw_tag_res_limit.byte_size(), 0, bw_tag_res_limit.bit_pos()};
        assert(!CraftStateCodec::read_state(r_tag_res).has_value());

        // Inside tag: texts count 65 (> 64) rejected.
        BunchWriter bw_tag_txt_limit;
        write_header(bw_tag_txt_limit);
        bw_tag_txt_limit.write_int32(0);  // general = 0
        bw_tag_txt_limit.write_int32(0);  // flexible = 0
        bw_tag_txt_limit.write_int32(1);  // tags = 1
        bw_tag_txt_limit.write_int32(0);  // tag.resources = 0
        bw_tag_txt_limit.write_int32(65); // tag.tags = 65
        craft_wire::Reader r_tag_txt{bw_tag_txt_limit.data(), bw_tag_txt_limit.byte_size(), 0, bw_tag_txt_limit.bit_pos()};
        assert(!CraftStateCodec::read_state(r_tag_txt).has_value());

        // Complete: xp_rolls count 17 (> 16) rejected.
        BunchWriter bw_xp_limit;
        write_header(bw_xp_limit);
        bw_xp_limit.write_int32(0); bw_xp_limit.write_int32(0); bw_xp_limit.write_int32(0);
        for (int i = 0; i < 8; ++i) bw_xp_limit.write_uint32(0); // transaction + craft_id
        bw_xp_limit.write_uint8(3); // status Complete
        bw_xp_limit.write_int32(0); // fuel = 0
        bw_xp_limit.write_int32(17); // xp_rolls = 17 > 16
        craft_wire::Reader r_xp{bw_xp_limit.data(), bw_xp_limit.byte_size(), 0, bw_xp_limit.bit_pos()};
        assert(!CraftStateCodec::read_state(r_xp).has_value());

        // Complete: item_rolls count 257 (> 256) rejected.
        BunchWriter bw_items_limit;
        write_header(bw_items_limit);
        bw_items_limit.write_int32(0); bw_items_limit.write_int32(0); bw_items_limit.write_int32(0);
        for (int i = 0; i < 8; ++i) bw_items_limit.write_uint32(0);
        bw_items_limit.write_uint8(3); // status Complete
        bw_items_limit.write_int32(0); // fuel = 0
        bw_items_limit.write_int32(0); // xp_rolls = 0
        bw_items_limit.write_int32(257); // item_rolls = 257 > 256
        craft_wire::Reader r_items{bw_items_limit.data(), bw_items_limit.byte_size(), 0, bw_items_limit.bit_pos()};
        assert(!CraftStateCodec::read_state(r_items).has_value());
    }

    // 15. Truncation refusals across every single field of read_state.
    {
        StationCraftItemState base_state;
        base_state.recipe = 0xabcdefULL;
        base_state.sub_recipe = 0x123456ULL;
        base_state.start_time = 100.0;
        base_state.duration = 20.0f;
        base_state.quantity = 1;
        base_state.status = static_cast<uint8_t>(ProcessingJobStatus::InProgress);
        BunchWriter bw_full;
        CraftStateCodec::write_state(bw_full, base_state);
        const size_t total_bits = bw_full.bit_pos();

        // Truncate at:
        // - inside recipe (63 bits)
        // - inside sub_recipe (127 bits)
        // - inside start_time (191 bits)
        // - inside duration (223 bits)
        // - inside quantity (255 bits)
        // - inside transaction (287 bits)
        // - before pad_b5 (total_bits - 8)
        // - inside pad_b5 (total_bits - 1)
        for (size_t cut : {size_t{0}, size_t{63}, size_t{127}, size_t{191}, size_t{223}, size_t{255}, size_t{287},
                           total_bits - 8, total_bits - 1}) {
            craft_wire::Reader r_trunc{bw_full.data(), bw_full.byte_size(), 0, cut};
            assert(!CraftStateCodec::read_state(r_trunc).has_value());
        }

        // Complete state: truncate at node_xp, guild_xp, player_level_at_queue.
        base_state.status = static_cast<uint8_t>(ProcessingJobStatus::Complete);
        BunchWriter bw_comp_full;
        CraftStateCodec::write_state(bw_comp_full, base_state);
        const size_t comp_bits = bw_comp_full.bit_pos();
        // pad_b5 is 8 bits, uses_exact_items is 32 bits, level is 32 bits, guild is 32 bits, node is 32 bits.
        for (size_t offset : {8 + 32 + 1, 8 + 32 + 32 + 1, 8 + 32 + 32 + 32 + 1}) {
            craft_wire::Reader r_comp_trunc{bw_comp_full.data(), bw_comp_full.byte_size(), 0, comp_bits - offset};
            assert(!CraftStateCodec::read_state(r_comp_trunc).has_value());
        }
    }

    std::cout << "test_craft_state_codec_edges: ok\n";
    return 0;
}
