// Ship radar tracking on UActorTrackingComponent::ActorLocations (docs/boats.md 4.16, #1929):
//   - Bit-exact retail PCAP verification for ShipMapVisuals (variant 2), combined Ship+Ground deltas,
//     ship deletions, and ARadarStation::bIsOperated (handle 80) on enter/leave.
//   - Pure ShipRadarPlanner invariants: 1000 m (100000 cm) 2D range boundary, 20-ship nearest cap,
//     own afloat ship tracking, parked-ship continuity, move/yaw deadbands with angle wrap-around,
//     unmount/despawn deletions, failed-send retry safety, and shared FastArray key/item interleaving
//     with sport fishing grounds.
//   - Source-pin guards verifying GameServer::sync_ship_radar wiring, CMake sport_track_grounds splice
//     isolation, and zero new logic in game_server.h.
#include "net/boats/boat_state.h"
#include "protocol/emit/boats/ship_open_codec.h"
#include "tests/source_pins.h"
#include "world/boats/ship_radar.h"
#include "world/fishing/sport_wire.h"
#include "world/game_clock.h"

#undef NDEBUG
#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <iomanip>
#include <limits>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <vector>

using namespace source_pins;
using aoc::protocol::emit::BunchWriter;
using aoc::protocol::emit::FIntrepidNetworkGUID;
using aoc::protocol::emit::ShipOpenCodec;
using aoc::world::boats::RadarShipCandidate;
using aoc::world::boats::ShipRadarPlanner;
using aoc::world::boats::ShipRadarState;
using aoc::world::boats::TrackingGuid;
using aoc::world::fishing::SportWire;

namespace {

std::string bits_of(const BunchWriter& writer) {
    std::string out;
    out.reserve(writer.bit_pos());
    for (size_t i = 0; i < writer.bit_pos(); ++i)
        out.push_back(((writer.data()[i >> 3] >> (i & 7)) & 1) ? '1' : '0');
    return out;
}

// Self-contained RFC 3174 SHA-1 for verifying bit-exact bitstring hashes against retail PCAPs.
std::string sha1_prefix12(const std::string& input) {
    auto rotl = [](uint32_t v, int bits) -> uint32_t { return (v << bits) | (v >> (32 - bits)); };
    std::vector<uint8_t> msg(input.begin(), input.end());
    const uint64_t bit_len = static_cast<uint64_t>(msg.size()) * 8ULL;
    msg.push_back(0x80u);
    while ((msg.size() % 64) != 56) msg.push_back(0u);
    for (int i = 7; i >= 0; --i) msg.push_back(static_cast<uint8_t>((bit_len >> (i * 8)) & 0xFFu));

    uint32_t h0 = 0x67452301u, h1 = 0xEFCDAB89u, h2 = 0x98BADCFEu, h3 = 0x10325476u, h4 = 0xC3D2E1F0u;
    for (size_t chunk = 0; chunk < msg.size(); chunk += 64) {
        uint32_t w[80]{};
        for (int i = 0; i < 16; ++i) {
            w[i] = (static_cast<uint32_t>(msg[chunk + i * 4]) << 24) |
                   (static_cast<uint32_t>(msg[chunk + i * 4 + 1]) << 16) |
                   (static_cast<uint32_t>(msg[chunk + i * 4 + 2]) << 8) |
                   static_cast<uint32_t>(msg[chunk + i * 4 + 3]);
        }
        for (int i = 16; i < 80; ++i) w[i] = rotl(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
        uint32_t a = h0, b = h1, c = h2, d = h3, e = h4;
        for (int i = 0; i < 80; ++i) {
            uint32_t f = 0, k = 0;
            if (i < 20) { f = (b & c) | ((~b) & d); k = 0x5A827999u; }
            else if (i < 40) { f = b ^ c ^ d; k = 0x6ED9EBA1u; }
            else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDCu; }
            else { f = b ^ c ^ d; k = 0xCA62C1D6u; }
            const uint32_t temp = rotl(a, 5) + f + e + k + w[i];
            e = d; d = c; c = rotl(b, 30); b = a; a = temp;
        }
        h0 += a; h1 += b; h2 += c; h3 += d; h4 += e;
    }
    std::ostringstream hex;
    hex << std::hex << std::setfill('0') << std::setw(8) << h0 << std::setw(8) << h1 << std::setw(8) << h2
        << std::setw(8) << h3 << std::setw(8) << h4;
    return hex.str().substr(0, 12);
}

TrackingGuid make_guid(uint32_t id) { return {id, 0x1000u + id, 0x2000u + id, 0x3000u + id}; }

RadarShipCandidate make_ship(uint32_t id, double x, double y, double z = 4000.0, float yaw = 0.0f,
                             const std::string& owner = "Captain", float hp = 300000.0f, bool is_own = false) {
    RadarShipCandidate c;
    c.guid = make_guid(id);
    c.where = {x, y, z};
    c.yaw_deg = yaw;
    c.owner_name = owner;
    c.max_health = hp;
    c.is_own = is_own;
    return c;
}

void retail_wire_proofs() {
    const TrackingGuid kChadnarShip{0xb897e4e9u, 0xd1d44219u, 0xab145a2au, 0x1005f28fu};

    // 1. summoning_corsair_ship_in_dock.pcap pkt2675: own Corsair added on ActorLocations (795b, sha1 cc0f97d6cf6f).
    {
        SportWire::TrackedShip ship;
        ship.tracking_guid = kChadnarShip;
        ship.x = -1978273.1530448357;
        ship.y = 24341.822420521614;
        ship.z = 3993.5069057391215;
        ship.yaw_deg = 0.0f;
        ship.owner_name = "Chadnar";
        ship.max_health = 300000.0f;

        SportWire::Delta delta;
        delta.key = 129;
        delta.base = 128;
        delta.changed.emplace_back(12u, SportWire::tracking_item(ship));
        const auto fields = SportWire::tracking_fields(delta);
        assert(fields.bit_pos() == 795u);
        assert(sha1_prefix12(bits_of(fields)) == "cc0f97d6cf6f");
    }

    // 2. corsair_ship_movement.pcap pkt205: moving Corsair updated on ActorLocations (795b, sha1 b7c1e0a507e8).
    {
        SportWire::TrackedShip ship;
        ship.tracking_guid = kChadnarShip;
        ship.x = -1893903.1;
        ship.y = -287918.0;
        ship.z = 4222.16;
        ship.yaw_deg = 162.8172607421875f;
        ship.owner_name = "Chadnar";
        ship.max_health = 300000.0f;

        SportWire::Delta delta;
        delta.key = 18;
        delta.base = 17;
        delta.changed.emplace_back(2u, SportWire::tracking_item(ship));
        const auto fields = SportWire::tracking_fields(delta);
        assert(fields.bit_pos() == 795u);
        assert(sha1_prefix12(bits_of(fields)) == "b7c1e0a507e8");
    }

    // 3. corsair_ship_movement.pcap pkt7870: combined Ship (variant 2) + FishingGround (variant 3) (1347b, sha1 11e5b51a21cb).
    {
        SportWire::TrackedShip ship;
        ship.tracking_guid = kChadnarShip;
        ship.x = -1974015.28;
        ship.y = -224799.19;
        ship.z = 4222.16;
        ship.yaw_deg = 117.9735107421875f;
        ship.owner_name = "Chadnar";
        ship.max_health = 300000.0f;

        SportWire::TrackedGround ground;
        ground.tracking_guid = {0xc3bf05ddu, 0x3c9d4b99u, 0x907f7854u, 0x6343ece3u};
        ground.x = -1984676.75;
        ground.y = -75911.84375;
        ground.z = 3900.0;
        ground.chum_expiration = 13796195.66855245;

        SportWire::Delta delta;
        delta.key = 151;
        delta.base = 148;
        delta.changed.emplace_back(2u, SportWire::tracking_item(ship));
        delta.changed.emplace_back(3u, SportWire::tracking_item(ground));
        const auto fields = SportWire::tracking_fields(delta);
        assert(fields.bit_pos() == 1347u);
        assert(sha1_prefix12(bits_of(fields)) == "11e5b51a21cb");
    }

    // 4. corsair_docking.pcap pkt1002: docked Corsair deleted from ActorLocations (179b, sha1 5354b35db278).
    {
        SportWire::Delta delta;
        delta.key = 126;
        delta.base = 124;
        delta.deleted = {2u};
        const auto fields = SportWire::tracking_fields(delta);
        assert(fields.bit_pos() == 179u);
        assert(sha1_prefix12(bits_of(fields)) == "5354b35db278");
    }

    // 5. corsair_ship_entering_radar.pcap pkt295 (enter) and pkt1609 (leave): ARadarStation::bIsOperated handle 80.
    {
        assert(ShipOpenCodec::kRadarOperated == 80u);
        const FIntrepidNetworkGUID kController{641540u, 21u, 777886057u};
        const FIntrepidNetworkGUID kPlayerState{641538u, 21u, 777886057u};
        const auto enter = ShipOpenCodec::driven_by(2, kController, kPlayerState, true);
        assert(enter.bit_pos() == 495u);
        assert(sha1_prefix12(bits_of(enter)) == "57c5d0521c17");

        const auto leave = ShipOpenCodec::driven_by(1, {}, {}, false);
        assert(leave.bit_pos() == 495u);
        assert(sha1_prefix12(bits_of(leave)) == "1628968d7675");
    }

    // 6. Empty owner_name encodes UE5's 32-bit zero length; non-ASCII UTF-8 encodes negative UTF-16 length.
    {
        SportWire::TrackedShip empty_owner;
        empty_owner.tracking_guid = kChadnarShip;
        empty_owner.owner_name = "";
        // 128 guid + 192 xyz + 8 var + 128 icon/type + 32 yaw + 32 empty FString + 32 max_health = 552 bits.
        assert(SportWire::tracking_item(empty_owner).bit_pos() == 552u);

        SportWire::TrackedShip wide_owner;
        wide_owner.tracking_guid = kChadnarShip;
        wide_owner.owner_name = "\xC3\x84\xC3\x96";  // 2 BMP code units + NUL = 3 * 16 = 48 bits + 32 length = 80 bits.
        assert(SportWire::tracking_item(wide_owner).bit_pos() == 520u + 80u);
    }

    std::puts("  [ok] retail PCAP wire proofs (pkt2675/pkt205/pkt7870/pkt1002 + bIsOperated pkt295/pkt1609)");
}

void range_and_cap_rules() {
    const std::array<double, 3> origin{0.0, 0.0, 0.0};

    // Exact 2D range boundary: 100000 cm included even with large Z offset; 100001 cm excluded.
    {
        const std::vector<RadarShipCandidate> candidates = {
            make_ship(1, 100000.0, 0.0, 50000.0),
            make_ship(2, 100001.0, 0.0, 0.0),
            make_ship(3, 60000.0, 80000.0, -25000.0),   // hypot(60000, 80000) == 100000.0 exactly
            make_ship(4, 60001.0, 80000.0, 0.0),        // slightly past 100000.0
        };
        const auto plan = ShipRadarPlanner::plan({}, 1u, origin, candidates);
        assert(plan.deleted.empty());
        assert(plan.changed.size() == 2u);
        assert(plan.next_tracked.count(make_guid(1)) == 1u);
        assert(plan.next_tracked.count(make_guid(3)) == 1u);
        assert(plan.next_tracked.count(make_guid(2)) == 0u);
        assert(plan.next_tracked.count(make_guid(4)) == 0u);
        assert(plan.next_item_id == 3u);
    }

    // 20-ship nearest cap: 25 non-own ships within 1000 m -> exact 20 nearest retained.
    {
        std::vector<RadarShipCandidate> candidates;
        for (uint32_t i = 1; i <= 25; ++i) {
            // Deliberately insert farthest-first to verify distance sorting.
            const uint32_t rank = 26u - i;
            candidates.push_back(make_ship(rank, static_cast<double>(rank) * 3000.0, 0.0));
        }
        const auto plan = ShipRadarPlanner::plan({}, 10u, origin, candidates);
        assert(plan.changed.size() == ShipRadarPlanner::kMaxRadarShips);
        assert(plan.next_tracked.size() == 20u);
        for (uint32_t rank = 1; rank <= 20; ++rank) assert(plan.next_tracked.count(make_guid(rank)) == 1u);
        for (uint32_t rank = 21; rank <= 25; ++rank) assert(plan.next_tracked.count(make_guid(rank)) == 0u);
        assert(plan.next_item_id == 30u);
    }

    // Own afloat ship is always tracked regardless of distance or radar mount, and never crowded out by 25 other ships.
    {
        std::vector<RadarShipCandidate> candidates;
        candidates.push_back(make_ship(999, 500000.0, 500000.0, 4000.0, 45.0f, "Owner", 300000.0f, true));
        for (uint32_t i = 1; i <= 25; ++i) candidates.push_back(make_ship(i, static_cast<double>(i) * 1000.0, 0.0));

        // Not manning radar: only own ship is tracked.
        const auto unmounted = ShipRadarPlanner::plan({}, 1u, std::nullopt, candidates);
        assert(unmounted.changed.size() == 1u);
        assert(unmounted.next_tracked.size() == 1u);
        assert(unmounted.next_tracked.count(make_guid(999)) == 1u);

        // Manning radar: own ship + 20 nearest others (21 total), keeping own ship's existing item_id.
        const auto mounted = ShipRadarPlanner::plan(unmounted.next_tracked, unmounted.next_item_id, origin, candidates);
        assert(mounted.deleted.empty());
        assert(mounted.changed.size() == 20u);
        assert(mounted.next_tracked.size() == 21u);
        assert(mounted.next_tracked.at(make_guid(999)).item_id == unmounted.next_tracked.at(make_guid(999)).item_id);
    }

    // Invalid candidates (zero guid or non-finite coordinates) are skipped cleanly.
    {
        RadarShipCandidate zero_guid = make_ship(1, 1000.0, 0.0);
        zero_guid.guid = {};
        RadarShipCandidate nan_pos = make_ship(2, std::numeric_limits<double>::quiet_NaN(), 0.0);
        RadarShipCandidate inf_yaw = make_ship(3, 1000.0, 0.0, 0.0, std::numeric_limits<float>::infinity());
        const auto plan = ShipRadarPlanner::plan({}, 1u, origin, {zero_guid, nan_pos, inf_yaw});
        assert(plan.empty());
        assert(plan.next_item_id == 1u);
    }

    std::puts("  [ok] 1000 m 2D range boundary, 20-ship nearest cap, own-ship retention, invalid filtering");
}

void deadband_and_lifecycle_rules() {
    const std::array<double, 3> origin{0.0, 0.0, 0.0};
    auto tracked = ShipRadarPlanner::plan({}, 1u, origin, {make_ship(1, 5000.0, 0.0, 4000.0, 359.6f, "Alice", 300000.0f)});
    assert(tracked.changed.size() == 1u);
    const uint32_t alice_id = tracked.changed[0].item_id;
    assert(alice_id == 1u);

    // Sub-deadband move (60 cm) and yaw wrap (359.6 -> 0.2 = 0.6 deg): suppressed, last-sent snapshot preserved.
    auto small_step = ShipRadarPlanner::plan(tracked.next_tracked, tracked.next_item_id, origin,
                                             {make_ship(1, 5060.0, 0.0, 4000.0, 0.2f, "Alice", 300000.0f)});
    assert(small_step.empty());
    assert(small_step.next_tracked.at(make_guid(1)).where == (std::array<double, 3>{5000.0, 0.0, 4000.0}));
    assert(small_step.next_tracked.at(make_guid(1)).yaw_deg == 359.6f);

    // Second 60 cm step (total 120 cm from last sent): crosses 100 cm deadband and emits update with same item_id.
    auto drift_crossed = ShipRadarPlanner::plan(small_step.next_tracked, small_step.next_item_id, origin,
                                                {make_ship(1, 5120.0, 0.0, 4000.0, 0.2f, "Alice", 300000.0f)});
    assert(drift_crossed.deleted.empty() && drift_crossed.changed.size() == 1u);
    assert(drift_crossed.changed[0].item_id == alice_id);
    assert(drift_crossed.changed[0].where == (std::array<double, 3>{5120.0, 0.0, 4000.0}));

    // Negative/positive yaw wrap (-179.6 -> +179.8 = 0.6 deg) suppressed; >= 1.0 deg emitted.
    auto wrap_seed = ShipRadarPlanner::plan({}, 1u, origin, {make_ship(2, 5000.0, 0.0, 4000.0, -179.6f, "Bob", 300000.0f)});
    auto wrap_sub = ShipRadarPlanner::plan(wrap_seed.next_tracked, wrap_seed.next_item_id, origin,
                                           {make_ship(2, 5000.0, 0.0, 4000.0, 179.8f, "Bob", 300000.0f)});
    assert(wrap_sub.empty());
    auto wrap_hit = ShipRadarPlanner::plan(wrap_sub.next_tracked, wrap_sub.next_item_id, origin,
                                           {make_ship(2, 5000.0, 0.0, 4000.0, 179.0f, "Bob", 300000.0f)});
    assert(wrap_hit.changed.size() == 1u && wrap_hit.changed[0].item_id == 1u);

    // Owner name or max_health change triggers update even without movement.
    auto hp_change = ShipRadarPlanner::plan(wrap_hit.next_tracked, wrap_hit.next_item_id, origin,
                                            {make_ship(2, 5000.0, 0.0, 4000.0, 179.0f, "Bob", 500000.0f)});
    assert(hp_change.changed.size() == 1u && hp_change.changed[0].max_health == 500000.0f);

    // Parked-ship continuity: ship keeps identical character_guid when moving from clients_ to parked_ships_ -> no flicker.
    auto parked_same = ShipRadarPlanner::plan(hp_change.next_tracked, hp_change.next_item_id, origin,
                                              {make_ship(2, 5000.0, 0.0, 4000.0, 179.0f, "Bob", 500000.0f)});
    assert(parked_same.empty());

    // ActiveBoat::forget_actors preserves owner_name across recovery / parked reclaim.
    aoc::net::ActiveBoat boat;
    boat.name = "Chadnar's Corsair";
    boat.owner_name = "Chadnar";
    boat.forget_actors();
    assert(boat.owner_name == "Chadnar");

    // Unmount radar deletes other ships while retaining own afloat ship; own ship dock/despawn deletes own ship.
    const auto own = make_ship(10, 0.0, 0.0, 4000.0, 0.0f, "Me", 300000.0f, true);
    const auto enemy = make_ship(20, 20000.0, 0.0, 4000.0, 90.0f, "Enemy", 500000.0f, false);
    auto both = ShipRadarPlanner::plan({}, 1u, origin, {own, enemy});
    assert(both.changed.size() == 2u);
    const uint32_t own_id = both.next_tracked.at(own.guid).item_id;
    const uint32_t enemy_id = both.next_tracked.at(enemy.guid).item_id;

    auto unmounted = ShipRadarPlanner::plan(both.next_tracked, both.next_item_id, std::nullopt, {own, enemy});
    assert(unmounted.changed.empty());
    assert(unmounted.deleted == (std::vector<uint32_t>{enemy_id}));
    assert(unmounted.next_tracked.size() == 1u && unmounted.next_tracked.count(own.guid) == 1u);

    auto docked = ShipRadarPlanner::plan(unmounted.next_tracked, unmounted.next_item_id, std::nullopt, {});
    assert(docked.changed.empty());
    assert(docked.deleted == (std::vector<uint32_t>{own_id}));
    assert(docked.next_tracked.empty());

    std::puts("  [ok] move/yaw deadbands, yaw wrap, parked continuity, unmount and despawn deletes");
}

void retry_and_shared_fastarray_interleaving() {
    const std::array<double, 3> origin{0.0, 0.0, 0.0};
    uint32_t tracking_key = 0;
    uint32_t next_tracking_item = 1;
    ShipRadarState radar;
    std::set<uint32_t> ground_items;

    // Step 1: Fishing ground added on shared ActorLocations (item 1, key 1 base 0).
    {
        const uint32_t ground_id = next_tracking_item++;
        ground_items.insert(ground_id);
        SportWire::Delta d;
        d.key = ++tracking_key;
        d.base = 0;
        SportWire::TrackedGround g;
        g.tracking_guid = make_guid(100);
        d.changed.emplace_back(ground_id, SportWire::tracking_item(g));
        assert(SportWire::tracking_fields(d).bit_pos() > 0);
        assert(ground_id == 1u && tracking_key == 1u && next_tracking_item == 2u);
    }

    // Step 2: Two ships enter radar, but send_pawn_blocks FAILS -> neither radar.tracked nor tracking_key commits.
    const auto s1 = make_ship(1, 10000.0, 0.0, 4000.0, 0.0f, "Alpha");
    const auto s2 = make_ship(2, 20000.0, 0.0, 4000.0, 90.0f, "Beta");
    const auto failed_add = ShipRadarPlanner::plan(radar.tracked, next_tracking_item, origin, {s1, s2});
    assert(failed_add.changed.size() == 2u);
    // Simulate send failure: do not commit.
    assert(radar.tracked.empty() && tracking_key == 1u && next_tracking_item == 2u);

    // Step 3: Transport recovers -> retry produces identical ship delta on key 2 base 1, items 2 & 3 (disjoint from ground 1).
    const auto retry_add = ShipRadarPlanner::plan(radar.tracked, next_tracking_item, origin, {s1, s2});
    assert(retry_add.changed.size() == 2u);
    assert(retry_add.changed[0].item_id == 2u && retry_add.changed[1].item_id == 3u);
    assert(!ground_items.count(2u) && !ground_items.count(3u));
    // Commit on simulated send success.
    radar.tracked = retry_add.next_tracked;
    tracking_key += 1;
    next_tracking_item = retry_add.next_item_id;
    assert(tracking_key == 2u && next_tracking_item == 4u);

    // Step 4: Second fishing ground added (item 4, key 3 base 2).
    const uint32_t ground2_id = next_tracking_item++;
    ground_items.insert(ground2_id);
    tracking_key += 1;
    assert(ground2_id == 4u && tracking_key == 3u && next_tracking_item == 5u);

    // Step 5: Unmount radar, but deletion send FAILS -> ships remain in radar.tracked for retry.
    const auto failed_del = ShipRadarPlanner::plan(radar.tracked, next_tracking_item, std::nullopt, {s1, s2});
    assert(failed_del.deleted == (std::vector<uint32_t>{2u, 3u}));
    // Simulate send failure: do not commit.
    assert(radar.tracked.size() == 2u && tracking_key == 3u);

    // Step 6: Retry deletion succeeds on key 4 base 3; fishing grounds (1, 4) are untouched.
    const auto retry_del = ShipRadarPlanner::plan(radar.tracked, next_tracking_item, std::nullopt, {s1, s2});
    assert(retry_del.deleted == (std::vector<uint32_t>{2u, 3u}));
    assert(retry_del.changed.empty());
    radar.tracked = retry_del.next_tracked;
    tracking_key += 1;
    next_tracking_item = retry_del.next_item_id;
    assert(radar.tracked.empty() && tracking_key == 4u && next_tracking_item == 5u);
    assert(ground_items == (std::set<uint32_t>{1u, 4u}));

    // Step 7: Session reset clears ShipRadarState cleanly.
    radar.next_at = 1234.5;
    radar.reset();
    assert(radar.tracked.empty() && radar.next_at == 0.0);

    std::puts("  [ok] failed-send retry and shared ActorLocations interleaving with fishing grounds");
}

void source_pin_checks(const std::filesystem::path& root) {
    // 1. Zero new logic in game_server.h: sync_ship_radar lives in boats.inl + ship_weapons.cpp.
    const auto gs_h = squash(without_comments(read_source(root / "src/net/game_server/game_server.h")));
    pin(!has(gs_h, "sync_ship_radar") && !has(gs_h, "ShipRadarPlanner"),
        "game_server.h contains zero ship radar logic");

    const auto boats_inl = squash(without_comments(read_source(root / "src/net/game_server/boats.inl")));
    pin(has(boats_inl, "void sync_ship_radar(ClientState& cs, const std::string& client_key);"),
        "boats.inl declares sync_ship_radar");

    // 2. CMake splice guard: sport_track_grounds must remain untouched and free of boat dependencies.
    const auto sf_raw = read_source(root / "src/net/game_server/sport_fishing.cpp");
    const auto track_grounds = between(sf_raw, "void GameServer::sport_track_grounds(",
                                       "aoc::world::fishing::SportNetRef GameServer::sport_ground_actor(",
                                       "sport_track_grounds");
    pin(!has(track_grounds, "ship_radar") && !has(track_grounds, "ActiveBoat") && !has(track_grounds, "TrackedShip"),
        "sport_track_grounds stays isolated for test_sport_fishing_ground_expiry CMake splice");

    // 3. ship_weapons.cpp: bIsOperated handle 80 on radar mount/unmount only (unset on PotionLauncher),
    // immediate radar flush, and commit-after-send.
    const auto sw_raw = without_comments(read_source(root / "src/net/game_server/ship_weapons.cpp"));
    const auto sw = squash(sw_raw);
    const auto man = between(sw, "void GameServer::man_ship_weapon(", "void GameServer::leave_ship_weapon(", "man");
    pin(has(man, "const bool is_radar = weapon->kind == aoc::world::boats::BoatAttachment::Kind::Radar;") &&
            has(man, "const std::optional<bool> radar_operated = is_radar ? std::optional<bool>{true} : std::nullopt;") &&
            has(man, "ShipOpenCodec::driven_by(2, {controller.object_id, controller.server_id, controller.randomizer}, "
                     "{player_state.object_id, player_state.server_id, player_state.randomizer}, radar_operated)") &&
            in_order(man, "cs.ship_radar.next_at = 0.0;", "sync_ship_radar(cs, client_key);"),
        "man_ship_weapon sets bIsOperated=true only for Radar (nullopt for PotionLauncher) and flushes ship radar immediately");

    const auto leave = between(sw, "void GameServer::leave_ship_weapon(", "void GameServer::release_ship_gunner(", "leave");
    pin(has(leave, "const bool is_radar = weapon && weapon->kind == aoc::world::boats::BoatAttachment::Kind::Radar;") &&
            has(leave, "const std::optional<bool> radar_operated = is_radar ? std::optional<bool>{false} : std::nullopt;") &&
            has(leave, "ShipOpenCodec::driven_by(1, {}, {}, radar_operated)") &&
            in_order(leave, "cs.ship_radar.next_at = 0.0;", "sync_ship_radar(cs, client_key);"),
        "leave_ship_weapon clears bIsOperated=false only for Radar (nullopt for PotionLauncher) and flushes ship radar immediately");

    const auto sync = squash(between(sw_raw, "void GameServer::sync_ship_radar(", "\n}", "sync"));
    pin(has(sync, "weapon->kind == aoc::world::boats::BoatAttachment::Kind::Radar") &&
            has(sync, "ship_weapon_at(*owner_cs->active_boat, *weapon)") &&
            has(sync, "boat.kind == aoc::net::BoatKind::Ship") &&
            has(sync, "boat.phase == aoc::net::BoatPhase::Afloat") &&
            has(sync, "!boat.docked") &&
            has(sync, "boat.ship.has_value()") &&
            has(sync, "!(boat.hull_body && boat.hull_health <= 0.0f)") &&
            has(sync, "parked_ships_.all()") &&
            has(sync, "boat.owner_name") &&
            in_order(sync, "if (!send_pawn_blocks(", "cs.ship_radar.tracked = std::move(plan.next_tracked);") &&
            in_order(sync, "if (!send_pawn_blocks(", "tracking.tracking_key = delta.key;") &&
            in_order(sync, "if (!send_pawn_blocks(", "tracking.next_tracking_item = plan.next_item_id;"),
        "sync_ship_radar activates only on Radar stations, filters afloat ships, includes parked ships, uses owner_name, and commits only on send success");

    // 4. boats.cpp: owner_name populated, settle_boats calls sync_ship_radar before active_boat early return.
    const auto boats_raw = without_comments(read_source(root / "src/net/game_server/boats.cpp"));
    const auto body = [&](std::string_view head, const char* what) {
        return squash(between(boats_raw, head, "\n}", what));
    };
    pin(has(body("void GameServer::boat_place(", "boat_place"), "boat.owner_name = state.identity.name;"),
        "boat_place stores raw owner_name on ActiveBoat");
    pin(has(body("void GameServer::raise_boat(", "raise_boat"), "boat.owner_name = state->identity.name;"),
        "raise_boat refreshes raw owner_name on ActiveBoat");
    pin(in_order(body("void GameServer::settle_boats(", "settle_boats"),
                 "settle_parked_ships(cs, client_key);", "sync_ship_radar(cs, client_key);") &&
            in_order(body("void GameServer::settle_boats(", "settle_boats"),
                     "sync_ship_radar(cs, client_key);", "if (!cs.active_boat) return;"),
        "settle_boats runs sync_ship_radar for every connection, even without an own boat");

    // 5. client_state.h resets ship_radar on session init.
    const auto cs_h = squash(without_comments(read_source(root / "src/net/connection/client_state.h")));
    pin(in_order(cs_h, "sport_fishing.reset();", "ship_radar.reset();"),
        "ClientState::init_sequences resets ship_radar alongside sport_fishing");

    std::puts("  [ok] source pins (game_server.h clean, CMake splice safe, commit-after-send, owner_name, reset)");
}

}  // namespace

int main(int argc, char** argv) {
    const std::filesystem::path root = argc > 1 ? argv[1] : AOC_REPO_ROOT;
    // The times below are retail's, on the client's clock: an epoch of 0 sends them as they are, bit for bit.
    aoc::world::GameClock::pin_epoch_for_tests(0);
    retail_wire_proofs();
    range_and_cap_rules();
    deadband_and_lifecycle_rules();
    retry_and_shared_fastarray_interleaving();
    source_pin_checks(root);
    std::puts("test_ship_radar: all passed");
    return 0;
}
