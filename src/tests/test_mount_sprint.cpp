// A mount's Dash as retail answers it (net/npc/mount_sprint.h; docs/mounts.md,
// "The Dash"): the rule that picks the Cooldowns keys and items, the window it
// keeps, and -- through CooldownCodec -- the very blocks retail sent for the
// Drake of the Canopy's three Dashes and the Terror Bird's first, bit for bit.
//
// And, read out of the source, that the server sends what the rule returns:
// GameServer::handle_mount_component_rpc and settle_mount_effects
// (game_server_inventory.cpp), and that a mount's channel keeps what it is sent
// for resending (send_on_mount_channel).
//
// CHECK aborts in every build, NDEBUG or not.
#include "net/npc/mount_sprint.h"
#include "protocol/emit/cooldown_codec.h"
#include "protocol/emit/end_ability_codec.h"
#include "protocol/emit/intrepid_netguid.h"
#include "protocol/wire/ue5_primitives.h"
#include "world/game_clock.h"
#include "mount_sprint_fixtures.h"

#include <bit>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <string>

#define CHECK(condition, message)                                             \
    do {                                                                      \
        if (!(condition)) {                                                   \
            std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, message); \
            std::abort();                                                     \
        }                                                                     \
    } while (0)

namespace {

using aoc::net::MountSprint;
using aoc::protocol::emit::BunchWriter;
using aoc::protocol::emit::CooldownCodec;
using aoc::protocol::emit::FIntrepidNetworkGUID;
namespace fx = mount_sprint_fixtures;

constexpr uint64_t kSprint = 0x5429e6448d6619ddULL;   // MountAbility_Sprint
constexpr uint64_t kSwimming = 0x5429e7daf94505f4ULL; // MountAbility_Sprint_AllowSwimming

std::string bits_of(const BunchWriter& writer) {
    std::string out;
    for (size_t i = 0; i < writer.bit_pos(); ++i) out += ((writer.data()[i / 8] >> (i % 8)) & 1) ? '1' : '0';
    return out;
}

// The component's header in front of retail's field block: a custom delta on a
// subobject, its whole NetGUID, stably named, and the block's length.
std::string header(const FIntrepidNetworkGUID& component, size_t field_bits) {
    BunchWriter out;
    out.write_bit(0);
    out.write_bit(0);
    aoc::protocol::emit::write_intrepid_guid(out, component);
    out.write_bit(1);
    out.write_sip(static_cast<uint32_t>(field_bits));
    return bits_of(out);
}

void same(const char* what, const BunchWriter& built, const FIntrepidNetworkGUID& component, const std::string& retail) {
    const std::string want = header(component, retail.size()) + retail;
    const std::string mine = bits_of(built);
    if (mine == want) return;
    size_t at = 0;
    while (at < mine.size() && at < want.size() && mine[at] == want[at]) ++at;
    std::fprintf(stderr, "%s: built %zu bits, retail %zu, first difference at bit %zu\n", what, mine.size(), want.size(), at);
    CHECK(false, what);
}

// The Drake of the Canopy, three Dashes 33 s apart: the array was at key 18
// with its last item 6 when the first came.
void the_drakes_three_dashes() {
    const FIntrepidNetworkGUID component{fx::kDrakeComponent, fx::kDrakeServerId, fx::kDrakeRandomizer};
    MountSprint sprint(18, 6);
    const double starts[3] = {std::bit_cast<double>(fx::kDrakeStarts[0]), std::bit_cast<double>(fx::kDrakeStarts[1]),
                              std::bit_cast<double>(fx::kDrakeStarts[2])};
    const std::string* entries[3] = {&fx::kDrake186, &fx::kDrake2515, &fx::kDrake4853};
    const std::string* removals[2] = {&fx::kDrake2306, &fx::kDrake4668};
    const uint32_t keys[3] = {19, 22, 25}, items[3] = {7, 8, 9};
    for (int use = 0; use < 3; ++use) {
        const auto dash = sprint.trigger(kSprint, starts[use], 30.0);
        CHECK(dash && !dash->ended, "a Dash after the window is let through, with nothing standing to take out");
        CHECK(dash->key == keys[use] && dash->item == items[use], "retail's key and item");
        CHECK(dash->cooldown.ability_id == kSprint && dash->cooldown.triggered && dash->cooldown.seconds == 30.0f &&
                  dash->cooldown.charges == 0 && dash->cooldown.started == starts[use] &&
                  dash->cooldown.ends == starts[use] + 30.0,
              "MountAbility_Sprint, triggered, 30 s, no charges left");
        same("the Dash's Cooldowns entry", CooldownCodec::cooldown_at(component, dash->key, dash->item, dash->cooldown),
             component, *entries[use]);
        CHECK(sprint.cooling(starts[use] + 28.9) && !sprint.settle(starts[use] + 29.9), "the window runs 30 s");
        if (use == 2) break;
        // Retail's removals came 30.05 s and 30.01 s after the entries.
        const auto gone = sprint.settle(starts[use] + 30.05);
        CHECK(gone && gone->item == items[use] && gone->base == keys[use] && gone->key == keys[use] + 2,
              "the entry is taken out at the end of its window, two keys on");
        same("the entry taken out", CooldownCodec::cooldown_ended_at(component, gone->key, gone->base, gone->item),
             component, *removals[use]);
        CHECK(!sprint.settle(starts[use] + 31.0) && !sprint.ready_at(), "and only once");
    }
}

// The Terror Bird's first Dash: key 7, item 3, a different mount's component.
void the_terror_birds_dash() {
    const FIntrepidNetworkGUID component{fx::kTerrorBirdComponent, fx::kTerrorBirdServerId, fx::kTerrorBirdRandomizer};
    MountSprint sprint(6, 2);
    const double start = std::bit_cast<double>(fx::kTerrorBirdStart);
    const auto dash = sprint.trigger(kSprint, start, 30.0);
    CHECK(dash && dash->key == 7 && dash->item == 3, "key 7, item 3");
    same("the Terror Bird's Cooldowns entry", CooldownCodec::cooldown_at(component, dash->key, dash->item, dash->cooldown),
         component, fx::kTerrorBird87);
}

// A summoned mount's own array starts empty: key 1 base 0, item 1, and every
// later use is a new item on a key that chains.
void a_fresh_mount() {
    MountSprint sprint;
    CHECK(sprint.key() == 0 && !sprint.ready_at() && !sprint.cooling(0.0), "nothing standing");
    const auto first = sprint.trigger(kSwimming, 1000.0, 30.0);
    CHECK(first && !first->ended && first->key == 1 && first->item == 1, "key 1, item 1");
    CHECK(first->cooldown.ability_id == kSwimming && first->cooldown.ends == 1030.0, "the record it was given, 30 s");
    CHECK(sprint.ready_at() && *sprint.ready_at() == 1030.0, "ready at the end of the window");

    // Inside the window: refused, and nothing about the array changes.
    CHECK(!sprint.trigger(kSwimming, 1001.0, 30.0) && !sprint.trigger(kSwimming, 1028.9, 30.0), "refused while it runs");
    CHECK(sprint.key() == 1 && *sprint.ready_at() == 1030.0, "a refusal sends nothing and moves nothing");
    CHECK(!sprint.settle(1029.99), "not taken out before its end");

    // The end: taken out, then a Dash is a fresh entry.
    const auto gone = sprint.settle(1030.0);
    CHECK(gone && gone->key == 3 && gone->base == 1 && gone->item == 1, "key 3 on base 1, item 1");
    const auto second = sprint.trigger(kSwimming, 1040.0, 30.0);
    CHECK(second && !second->ended && second->key == 4 && second->item == 2, "key 4, item 2");

    // Within the grace before the end -- the first trigger's way in slower
    // than this one's -- the Dash is let through, and the entry still standing
    // is taken out first, as retail's order always has it.
    CHECK(MountSprint::kGraceSeconds == 1.0, "the grace is the last second");
    CHECK(sprint.cooling(1068.9) && !sprint.cooling(1069.0) && !sprint.cooling(1069.8), "the grace is the last second");
    const auto early = sprint.trigger(kSwimming, 1069.2, 30.0);
    CHECK(early && early->ended && early->ended->item == 2 && early->ended->base == 4 && early->ended->key == 6,
          "the standing entry is taken out first");
    CHECK(early->key == 7 && early->item == 3 && early->cooldown.started == 1069.2, "then the new one, key 7, item 3");
    CHECK(!sprint.settle(1070.0), "the removal it already made is not made again");
    CHECK(!sprint.settle(1099.1), "the early one's window is its own 30 s");
    const auto third_gone = sprint.settle(1100.0);
    CHECK(third_gone && third_gone->item == 3 && third_gone->base == 7 && third_gone->key == 9, "item 3, key 9 on base 7");
}

// The rider's last Dash carried onto a mount summoned inside its window (#1713): the fresh array's first entry, with
// that Dash's own start and end under the new mount's record, and the window refuses a Dash until it ends.
void a_dash_carried_onto_a_resummoned_mount() {
    MountSprint dismissed;
    const auto dash = dismissed.trigger(kSprint, 2000.0, 30.0);
    CHECK(dash, "the dismissed mount's Dash");

    MountSprint resummoned;
    const auto carried = resummoned.resume(kSwimming, dash->cooldown, 2010.0);
    CHECK(carried && !carried->ended && carried->key == 1 && carried->item == 1, "key 1, item 1 of the fresh array");
    CHECK(carried->cooldown.ability_id == kSwimming, "under the new mount's own Dash");
    CHECK(carried->cooldown.started == 2000.0 && carried->cooldown.ends == 2030.0 && carried->cooldown.seconds == 30.0f &&
              carried->cooldown.triggered && carried->cooldown.charges == 0,
          "the window of the Dash it carries, not a new one");
    CHECK(!resummoned.trigger(kSwimming, 2010.5, 30.0) && resummoned.cooling(2028.9), "a Dash is refused inside it");
    const auto gone = resummoned.settle(2030.0);
    CHECK(gone && gone->key == 3 && gone->base == 1 && gone->item == 1, "taken out at its end, key 3 on base 1");
    const auto after = resummoned.trigger(kSwimming, 2030.5, 30.0);
    CHECK(after && !after->ended && after->key == 4 && after->item == 2, "and a Dash after it is let through");

    // A window already over carries nothing: the array stays a fresh actor's.
    MountSprint late;
    CHECK(!late.resume(kSprint, dash->cooldown, 2030.0) && late.key() == 0 && !late.ready_at(), "nothing to carry");
}

// A refused Dash: retail's answer to any refused trigger is
// `ClientEndAbility(ClientInstanceId)` (HandleServerQueuedAbility), so the
// client's own predicted use is ended -- once per instance, since a repeat of
// the same id is the same press, and again after a send that failed.
void a_refusal_ends_the_clients_use_once() {
    MountSprint sprint;
    CHECK(sprint.trigger(kSprint, 500.0, 30.0), "the first Dash");
    CHECK(sprint.refusals() == 0, "nothing refused yet");
    int sent = 0;
    const auto send = [&] { ++sent; return true; };
    CHECK(!sprint.trigger(kSprint, 510.0, 30.0) && sprint.refuse(7, send) && sent == 1, "use 7 refused and ended");
    CHECK(!sprint.trigger(kSprint, 510.1, 30.0) && !sprint.refuse(7, send) && sent == 1, "its repeat is not ended twice");
    // A send that did not go out is tried again on the next repeat.
    CHECK(!sprint.refuse(8, [&] { ++sent; return false; }) && sent == 2, "use 8's end could not be sent");
    CHECK(sprint.refuse(8, send) && sent == 3, "so its repeat sends it");
    // 0 is a real id (the client counts from it), not "none".
    CHECK(sprint.refuse(0, send) && sent == 4 && !sprint.refuse(0, send) && sent == 4, "use 0 is ended once too");
    CHECK(sprint.refusals() == 6, "every refusal is counted, repeats too");
    // A refusal moves nothing of the array: the window and the keys stand.
    CHECK(sprint.key() == 1 && sprint.ready_at() && *sprint.ready_at() == 530.0, "the window stands");
}

// The refused trigger's answer on the wire: ClientEndAbility on the mount's
// own AbilityComponent, named by its whole NetGUID, field 16, the instance
// behind its presence bit -- the shape of retail's captured refusal
// (test_end_ability_codec rebuilds that one byte for byte).
void the_refusals_block() {
    const FIntrepidNetworkGUID component{fx::kDrakeComponent, fx::kDrakeServerId, fx::kDrakeRandomizer};
    const auto block = aoc::protocol::emit::EndAbilityCodec::client_end_ability_at(component, 12);
    BunchWriter fields;
    fields.write_serialize_int(aoc::protocol::emit::EndAbilityCodec::kClientEndAbilityField,
                               aoc::protocol::emit::EndAbilityCodec::kFieldMax);
    fields.write_sip(33);
    fields.write_bit(1);
    fields.write_int32(12);
    BunchWriter rpc;
    rpc.write_bit(0);
    rpc.write_bit(0);
    aoc::protocol::emit::write_intrepid_guid(rpc, component);
    rpc.write_bit(1);
    rpc.write_sip(static_cast<uint32_t>(fields.bit_pos()));
    rpc.write_bit_range(fields.data(), 0, fields.bit_pos());
    CHECK(bits_of(block) == bits_of(rpc), "ClientEndAbility(12) on the Drake's AbilityComponent, whole NetGUID");
}

// The removal's block: retail's explicit base, and nothing the codec cannot
// name or chain.
void the_removal_codec_refuses_what_it_cannot_write() {
    const FIntrepidNetworkGUID component{fx::kDrakeComponent, fx::kDrakeServerId, fx::kDrakeRandomizer};
    for (auto&& build : {+[](const FIntrepidNetworkGUID& c) { CooldownCodec::cooldown_ended_at({0, 30, 1}, 21, 19, 7); (void)c; },
                         +[](const FIntrepidNetworkGUID& c) { CooldownCodec::cooldown_ended_at(c, 0, 0, 7); },
                         +[](const FIntrepidNetworkGUID& c) { CooldownCodec::cooldown_ended_at(c, 21, 21, 7); },
                         +[](const FIntrepidNetworkGUID& c) { CooldownCodec::cooldown_ended_at(c, 21, 22, 7); },
                         +[](const FIntrepidNetworkGUID& c) { CooldownCodec::cooldown_ended_at(c, 21, 19, 0); }}) {
        bool refused = false;
        try { build(component); } catch (const std::invalid_argument&) { refused = true; }
        CHECK(refused, "a removal needs a component, a key past its base and an item");
    }
}

std::string read_source(const std::string& relative) {
    std::ifstream in(std::string(AOC_REPO_ROOT) + "/" + relative, std::ios::binary);
    CHECK(in.good(), ("the source is readable: " + relative).c_str());
    std::ostringstream text;
    text << in.rdbuf();
    return text.str();
}

std::string between(const std::string& text, const std::string& from, const std::string& to) {
    const auto start = text.find(from);
    CHECK(start != std::string::npos, ("found: " + from).c_str());
    const auto end = text.find(to, start + from.size());
    CHECK(end != std::string::npos, ("found after it: " + to).c_str());
    return text.substr(start, end - start);
}

bool has(const std::string& text, const std::string& what) { return text.find(what) != std::string::npos; }

// The server sends what the rule returns, in its order.
void the_server_sends_what_the_rule_returns() {
    const auto inventory = read_source("src/features/inventory/net/game_server_inventory.cpp");
    const auto rpc = between(inventory, "bool GameServer::handle_mount_component_rpc(", "void GameServer::settle_mount_effects(");
    CHECK(has(rpc, "record != parts.sprint_ability"), "the trigger is the mount's own Dash");
    CHECK(has(rpc, "mount.sprint.trigger(record, now,"), "the window decides");
    const auto refused = between(rpc, "if (!use) {", "return true;");
    CHECK(has(refused, "aoc::net::rpc::read_triggered_instance(data, data_len, *call, end)") &&
              has(refused, "mount.sprint.refuse(instance,") &&
              has(refused, "emit::EndAbilityCodec::client_end_ability_at(ability, instance)") &&
              has(refused, "send_on_mount_channel(cs, client_key, mount.channel,"),
          "a refused Dash ends the client's own use on the mount's AbilityComponent, once per instance");
    CHECK(!has(refused, "set_mount_speed(") && !has(refused, "CooldownCodec::"), "and gets no speed and no entry");
    CHECK(rpc.find("CooldownCodec::cooldown_ended_at(") < rpc.find("CooldownCodec::cooldown_at(") &&
              rpc.find("CooldownCodec::cooldown_at(") < rpc.find("set_mount_speed(cs, client_key, mount, mount_speed(mount))"),
          "a standing entry is taken out before the new one goes, and the speed after both");
    // The speed is composed (world/road_network.h): the Dash's share is 0.35 x the MoveSpeedMult it finds, set before
    // the speed goes, and its end takes the share away again rather than setting 1.0 over a road's bonus.
    CHECK(rpc.find("mount.sprint_bonus = aoc::world::mount_sprint_bonus(mount.road_bonus);") <
              rpc.find("set_mount_speed(cs, client_key, mount, mount_speed(mount))"),
          "the Dash's share is set before its speed is sent");
    const auto settle = between(inventory, "void GameServer::settle_mount_effects(", "aoc::protocol::emit::MountLinkCodec::Reference GameServer::mount_component_reference(");
    CHECK(has(settle, "mount.sprint.settle(synchronized_seconds())") && has(settle, "CooldownCodec::cooldown_ended_at("),
          "the heartbeat takes the entry out at the end of its window");
    CHECK(settle.find("mount.sprint.settle(") < settle.find("if (!mount.dissolving_until) return;"),
          "whether or not the mount is leaving");
    CHECK(has(settle, "mount.sprint_bonus = 0;") &&
              settle.find("mount.sprint_bonus = 0;") < settle.find("set_mount_speed(cs, client_key, mount, mount_speed(mount));") &&
              !has(settle, "set_mount_speed(cs, client_key, mount, 1.0f)"),
          "the Dash's end takes its share away and keeps the road's");
    CHECK(has(settle, "if (!mount.dissolving_until) update_mount_road(cs, client_key);"),
          "and the heartbeat judges a mount that is out on its road");

    // Every bunch on a mount's channel is kept for resending (GameServer::remember_reliable): the blocks the Dash
    // and the ride send, the open's pieces, a mule's saddle bags and the close. A lost one used to hold every later
    // bunch on that channel back for the rest of the summon -- the Dash's KnownAbilities among them -- so the button
    // stayed grey until the mount was summoned again (docs/mounts.md, "Resent").
    const std::string kept = "remember_reliable(cs, client_key, *sent, channel, bunch.data(), bunch.bit_pos());";
    const auto channel = between(inventory, "bool GameServer::send_on_mount_channel(", "void GameServer::dismount_mount(");
    CHECK(has(channel, kept), "send_on_mount_channel keeps what it sends");
    const auto summon = between(inventory, "void GameServer::summon_mount(", "void GameServer::set_mount_speed(");
    CHECK(has(summon, kept), "the open's pieces are kept");
    CHECK(has(summon, "aoc::net::next_mount_slot(cs.mounts_spawned, cs.reliable_resend)") &&
              has(summon, "cs.mounts_spawned += pick.skipped + 1;") && has(summon, "const uint32_t slot = pick.slot;"),
          "the ring steps over a channel the client has not settled (test_mount_channels pins the rule)");
    CHECK(has(settle, "send_channel_close(cs, cs.addr, client_key, channel, CloseKept::Kept)"),
          "the close is kept too, now that no summon reopens a channel before it is acknowledged");
    const auto trading = read_source("src/net/game_server/trading.cpp");
    const auto bags = between(trading, "bool GameServer::send_on_mount_channel_with_exports(", "bool GameServer::send_saddle_bags(");
    CHECK(has(bags, kept), "a mule's saddle bags are kept");
}

}  // namespace

int main() {
    // The times below are retail's, on the client's clock: an epoch of 0 sends them as they are, bit for bit.
    aoc::world::GameClock::pin_epoch_for_tests(0);
    the_drakes_three_dashes();
    the_terror_birds_dash();
    a_fresh_mount();
    a_dash_carried_onto_a_resummoned_mount();
    a_refusal_ends_the_clients_use_once();
    the_refusals_block();
    the_removal_codec_refuses_what_it_cannot_write();
    the_server_sends_what_the_rule_returns();
    std::puts("test_mount_sprint: retail's three Drake Dashes and the Terror Bird's, bit for bit; ok");
    return 0;
}
