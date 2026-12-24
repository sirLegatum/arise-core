// ============================================================================
//  features/caravans/net/caravan_deploy.cpp -- see caravan_deploy.h and docs/caravans.md (M7.4 slice 4 "as built").
// ============================================================================
#include "features/caravans/net/caravan_deploy.h"
#include "features/caravans/net/caravan_util.h"
#include "features/caravans/wire/caravan_unstuck_codec.h"
#include "net/character/character_position.h"
#include "net/npc/npc_emitter.h"
#include "protocol/emit/boats/deployable_codec.h"
#include "protocol/emit/boats/stabled_vehicle_codec.h"
#include "protocol/emit/character_guid_codec.h"
#include "protocol/emit/guid_hex.h"
#include "protocol/emit/item_instance_codec.h"
#include "protocol/emit/rpc_parameters.h"
#include "protocol/emit/stabled_vehicle_window_codec.h"
#include "world/game_clock.h"
#include "world/monster_population.h"

#include <fmt/format.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <exception>
#include <utility>

namespace aoc::net {

// The launch grants the item, the use answers it: one record, two names (CaravanMaster::kDeployItem, CaravanDeployCodec::kItem).
static_assert(CaravanDeploy::kItem == CaravanMaster::kDeployItem, "the item the launch grants is the item whose use places the vehicle");

using aoc::protocol::emit::BunchWriter;
using aoc::protocol::emit::CaravanConversionCodec;
using aoc::protocol::emit::CaravanDeployableFx;
using aoc::protocol::emit::CaravanDeployCodec;
using aoc::protocol::emit::CaravanPile;
using aoc::protocol::emit::CharacterGuidCodec;
using aoc::protocol::emit::DeployableCodec;
using aoc::protocol::emit::DeployStateChange;
using aoc::protocol::emit::FIntrepidNetworkGUID;
using aoc::protocol::emit::GuidHex;
using aoc::protocol::emit::ItemInstanceCodec;
using aoc::protocol::emit::RpcParameterWriter;
using aoc::protocol::emit::StabledVehicleCodec;
using aoc::protocol::emit::StabledVehicleWindowCodec;
using aoc::protocol::emit::VehicleMode;
using caravan_util::wrapped_degrees;

namespace {

// What a vehicle is, for the line that says why an item does nothing.
std::string describe(const StabledVehicle& vehicle) {
    switch (vehicle.state) {
        case StabledVehicle::kStabled:
            return fmt::format("vehicle {} is stabled at node {:#x}", vehicle.guid, vehicle.stabled_node);
        case StabledVehicle::kWaitingDeploy:
            if (vehicle.placed)
                return fmt::format("vehicle {} is placed: its deployable stands and its wagon is due", vehicle.guid);
            return fmt::format("vehicle {} waits for the item {}", vehicle.guid, vehicle.deploy_item.empty() ? std::string("(none)") : vehicle.deploy_item);
        case StabledVehicle::kActive:
            return fmt::format("vehicle {} is active", vehicle.guid);
        default:
            return fmt::format("vehicle {} is in state {}", vehicle.guid, static_cast<int>(vehicle.state));
    }
}

std::string describe(const std::vector<StabledVehicle>& vehicles) {
    if (vehicles.empty()) return "it has no vehicle";
    std::string out;
    for (const auto& vehicle : vehicles) {
        if (!out.empty()) out += "; ";
        out += describe(vehicle);
    }
    return out;
}

bool any_active_or_placed(const std::vector<StabledVehicle>& vehicles) {
    return std::any_of(vehicles.begin(), vehicles.end(), [](const StabledVehicle& vehicle) {
        return vehicle.type == StabledVehicle::kCaravan &&
               (vehicle.state == StabledVehicle::kActive || (vehicle.state == StabledVehicle::kWaitingDeploy && vehicle.placed.has_value()));
    });
}

StabledVehicleCodec::Vehicle summon_wire_of(const StabledVehicle& vehicle) {
    const auto guid = CharacterGuidCodec::parse(vehicle.guid);
    if (!guid) throw std::invalid_argument("A stabled vehicle's guid is an FGuid: " + vehicle.guid);
    StabledVehicleCodec::Vehicle out;
    out.guid = *guid;
    for (const auto& part : vehicle.parts) out.components.push_back({part.slot, ItemInstanceCodec::from_owned(part.item), part.base});
    out.stabled_node = vehicle.stabled_node;
    out.base_record = vehicle.template_id;
    out.state = vehicle.state;
    out.type = vehicle.type;
    out.empty = vehicle.crates.held() == 0;
    return out;
}

}  // namespace

// ---- the use ---------------------------------------------------------------------------------------------------------------------------------

void CaravanDeploy::use(ClientState& cs, const std::string& client_key, const std::string& item_instance_id) {
    const auto player = sink_.player(client_key);
    if (!player) {
        spdlog::info("[Caravan] {} uses the Caravan item {}, and plays no character with a guid: nothing is shown", client_key, item_instance_id);
        return;
    }
    // A rider is shown no placement preview: the character is seated on a wagon (the service's own question, which the mount's boarding asks of the same player), and the 735 that would
    // follow goes to the wagon's Unstuck first. It gets off first; the item's use then shows the preview as always.
    if (sink_.drives_a_wagon(client_key)) {
        spdlog::info("[Caravan] {} uses the Caravan item {} while it drives a wagon: nothing is shown (it gets off first)", player->name, item_instance_id);
        return;
    }
    const auto vehicles = sink_.vehicles(client_key);
    if (!vehicles) {
        spdlog::info("[Caravan] {} uses the Caravan item {}, and its vehicles were not read this session: nothing is shown", player->name, item_instance_id);
        return;
    }
    const StabledVehicle* waiting = nullptr;
    for (const auto& vehicle : *vehicles)
        if (vehicle.awaits_placement() && vehicle.deploy_item == item_instance_id) waiting = &vehicle;
    if (!waiting) {
        spdlog::info("[Caravan] {} uses the Caravan item {}, and no vehicle of its own waits for that item ({}): nothing is shown", player->name, item_instance_id,
                     describe(*vehicles));
        return;
    }
    if (!cs.position_current) {
        spdlog::info("[Caravan] {} uses the Caravan item {} for vehicle {}, and the server does not know where it stands yet: nothing is shown", player->name, item_instance_id,
                     waiting->guid);
        return;
    }
    const auto item = CharacterGuidCodec::parse(item_instance_id);
    if (!item) {
        spdlog::warn("[Caravan] {} uses the Caravan item {}, which is no FGuid: nothing is shown", player->name, item_instance_id);
        return;
    }
    // A preview still up is a stale one -- the client sends nothing the server has seen when it cancels (the pawn's 151 is never captured) -- and is cleaned up, then shown again.
    if (const auto stale = previews_.find(client_key); stale != previews_.end()) {
        spdlog::info("[Caravan] {} uses the Caravan item again while its preview for vehicle {} is up: the stale one is cleaned up (136) and shown again", player->name,
                     stale->second.vehicle_guid);
        answer(client_key, player->name, DeployableCodec::kSuccess);
        previews_.erase(stale);
    }
    beacons_.erase(client_key);
    const auto at = *cs.position_current;
    BunchWriter preview;
    try {
        preview = CaravanDeployCodec::preview(at, cs.facing_deg, *item);
    } catch (const std::exception& error) {
        spdlog::warn("[Caravan] The placement preview of {} cannot be written: {}", player->name, error.what());
        return;
    }
    // The controller's CaravanLaunchNode is the node of THAT vehicle before its preview is shown: the client's own check of the placement ("Too far from deploy radius!") reads it, and the node the connection holds
    // may be another waiting vehicle's -- the login's sync sends the first one's, a placement the next one's --, which would measure the preview from the wrong node (the reviewer review CR4a, finding 2).
    if (cs.caravan_views.launch_node != waiting->stabled_node) {
        if (!sink_.controller_block(client_key, StabledVehicleCodec::launch_node_block(waiting->stabled_node))) {
            spdlog::warn("[Caravan] CaravanLaunchNode {:#x} could not be sent to {}: the placement preview is not shown", waiting->stabled_node, player->name);
            return;
        }
        cs.caravan_views.launch_node = waiting->stabled_node;
    }
    if (!sink_.controller_rpc(client_key, DeployableCodec::kClientSpawnDeployableActor, preview)) {
        spdlog::warn("[Caravan] The placement preview (286) could not be sent to {}", player->name);
        return;
    }
    previews_[client_key] = Preview{waiting->guid, item_instance_id};
    const auto reach = sink_.deploy_reach(waiting->stabled_node);
    spdlog::info("[Caravan] {} uses the Caravan item {}: vehicle {} (launched at node {:#x}) is placed with it; the preview (286, {} bits) stands at the player's own pose ({:.0f}, {:.0f}, "
                 "{:.0f}) facing {:.1f} deg and the client moves it; the 735 will be held to the node's deploy radius ({})",
                 player->name, item_instance_id, waiting->guid, waiting->stabled_node, preview.bit_pos(), at[0], at[1], at[2], cs.facing_deg,
                 reach ? fmt::format("{:.0f} cm around ({:.0f}, {:.0f}) and {:.0f} more", reach->radius_cm, reach->centre[0], reach->centre[1], kNodeSlackCm)
                       : std::string("the node is in no catalog this server has: every placement is refused"));
}

void CaravanDeploy::answer(const std::string& client_key, const std::string& who, uint8_t status) {
    if (!sink_.controller_rpc(client_key, DeployableCodec::kClientCleanUpClientDeployPreview, DeployableCodec::cleanup_preview(status)))
        spdlog::warn("[Caravan] The preview's clean-up (136, status {}) could not be sent to {}", static_cast<int>(status), who);
}

void CaravanDeploy::refuse(const std::string& client_key, const std::string& who, uint8_t status, const std::string& why) {
    spdlog::info("[Caravan] {}'s placement of the Caravan item is refused: {}; the 136 says {} and the preview stays", who, why, static_cast<int>(status));
    answer(client_key, who, status);
}

bool CaravanDeploy::cancel(ClientState&, const std::string& client_key) {
    const auto found = previews_.find(client_key);
    if (found == previews_.end()) return false;
    const auto player = sink_.player(client_key);
    const std::string who = player ? player->name : client_key;
    spdlog::info("[Caravan] {} cancels the preview of vehicle {} (the pawn's 151, never captured: answered as a cancel with the 136's Success, the preview forgotten)", who,
                 found->second.vehicle_guid);
    previews_.erase(found);
    answer(client_key, who, DeployableCodec::kSuccess);
    return true;
}

void CaravanDeploy::cancel_from_wire(ClientState& cs, const std::string& client_key, const uint8_t* data, size_t end, size_t pos) {
    const auto action = DeployableCodec::read_cancel_exact(data, end, pos);
    if (!action) {
        // What a cancel is -- a parameter that read AND needed every bit of the payload -- is the codec's (read_cancel_exact); the plain reader is asked again only to word the line:
        // a payload that does not read at all, or one that reads with bits to spare.
        spdlog::warn("[Caravan] {} sent ServerCancelDeployFromItem (pawn 151) with {} parameter bits that {}: not a cancel, the preview stays", client_key, end > pos ? end - pos : size_t{0},
                     DeployableCodec::read_cancel(data, end, pos) ? "read with bits to spare" : "do not read");
        return;
    }
    if (!cancel(cs, client_key))
        spdlog::info("[Caravan] {} sent ServerCancelDeployFromItem (pawn 151, action {}) with no placement preview up: ignored", client_key, static_cast<int>(*action));
}

void CaravanDeploy::forget(const std::string& client_key) {
    beacons_.erase(client_key);
    previews_.erase(client_key);
}

BunchWriter CaravanDeploy::summon_vehicle_list(const std::vector<StabledVehicle>& vehicles, bool has_active) {
    if (vehicles.empty()) {
        BunchWriter out;
        RpcParameterWriter(out).skipped().boolean(has_active);
        return out;
    }
    std::vector<StabledVehicleCodec::Vehicle> wire;
    wire.reserve(vehicles.size());
    for (const auto& vehicle : vehicles) wire.push_back(summon_wire_of(vehicle));
    return StabledVehicleCodec::vehicle_list(wire, has_active);
}

void CaravanDeploy::use_beacon(ClientState& cs, const std::string& client_key, const std::string& item_instance_id) {
    const auto player = sink_.player(client_key);
    if (!player) {
        spdlog::info("[Caravan] {} uses Caravan Request Beacon {}, and plays no character with a guid: nothing is shown", client_key, item_instance_id);
        return;
    }
    if (sink_.drives_a_wagon(client_key)) {
        sink_.callout(client_key, "Dismount your caravan first.");
        spdlog::info("[Caravan] {} uses Caravan Request Beacon {} while driving a wagon: refused", player->name, item_instance_id);
        return;
    }
    const auto vehicles = sink_.vehicles(client_key);
    if (!vehicles) {
        sink_.callout(client_key, "Your caravans could not be read.");
        spdlog::info("[Caravan] {} uses Caravan Request Beacon {}, and its vehicles were not read this session: refused", player->name, item_instance_id);
        return;
    }
    if (!cs.position_current) {
        spdlog::info("[Caravan] {} uses Caravan Request Beacon {}, and the server does not know where it stands yet: nothing is shown", player->name, item_instance_id);
        return;
    }
    if (!CharacterGuidCodec::parse(item_instance_id)) {
        spdlog::warn("[Caravan] {} uses Caravan Request Beacon {}, which is no FGuid: nothing is shown", player->name, item_instance_id);
        return;
    }
    if (const auto stale = previews_.find(client_key); stale != previews_.end()) {
        answer(client_key, player->name, DeployableCodec::kSuccess);
        previews_.erase(stale);
    }
    beacons_[client_key] = item_instance_id;
    if (!sink_.pawn_rpc(client_key, CaravanDeployCodec::kClientOpenSummonStabledVehiclePanel, CaravanDeployCodec::open_summon_panel(StabledVehicleWindowCodec::kCaravan))) {
        beacons_.erase(client_key);
        spdlog::warn("[Caravan] ClientOpenSummonStabledVehiclePanel (pawn 100) could not be sent to {}", player->name);
        return;
    }
    spdlog::info("[Caravan] {} uses Caravan Request Beacon {}: summon panel opened (pawn 100)", player->name, item_instance_id);
}

bool CaravanDeploy::fetch_for_summon(const ClientState& cs, const std::string& client_key, const CaravanDeployCodec::FetchByTypeWithRange& request) {
    if (request.type != StabledVehicleWindowCodec::kCaravan) return false;
    const auto held = sink_.vehicles(client_key);
    if (!held) spdlog::warn("[Caravan] The caravans of {} were not read this session: its summon list (511) is empty", client_key);
    std::vector<StabledVehicle> matching;
    if (held) {
        for (const auto& vehicle : *held) {
            if (vehicle.type != StabledVehicle::kCaravan || vehicle.state != StabledVehicle::kStabled || !vehicle.deploy_item.empty() || vehicle.placed.has_value()) continue;
            if (request.only_empty && vehicle.crates.held() != 0) continue;
            // FetchRange in USummonCaravanMenu (511, FetchRange=2) is a node-graph hop budget, not a
            // centimetre radius; wilderness relic sites like Wildport have no stable of their own and
            // summon empty stabled caravans across nodes.
            matching.push_back(vehicle);
        }
    }
    const bool has_active = held && any_active_or_placed(*held);
    BunchWriter list;
    try {
        list = summon_vehicle_list(matching, has_active);
    } catch (const std::exception& error) {
        spdlog::warn("[Caravan] The summon caravan list of {} cannot be written: {}; sending empty list", client_key, error.what());
        list = summon_vehicle_list({}, has_active);
    }
    if (!sink_.controller_rpc(client_key, StabledVehicleCodec::kClientReceiveStabledVehiclesFromFetch, list))
        spdlog::warn("[Caravan] ClientReceiveStabledVehiclesFromFetch (235) for summon panel could not be sent to {}", client_key);
    else
        spdlog::info("[Caravan] {} fetches stabled caravans for summon (511, only_empty={}, range={}): {} listed, has_active={}", client_key, request.only_empty,
                     request.fetch_range, matching.size(), has_active);
    return true;
}

bool CaravanDeploy::summon_empty(ClientState& cs, const std::string& client_key, const aoc::protocol::emit::CaravanGuid& vehicle_guid) {
    const std::string vehicle_id = GuidHex::format(vehicle_guid);
    const auto player = sink_.player(client_key);
    const auto held = sink_.vehicles(client_key);
    const auto armed = beacons_.find(client_key);
    const bool owns_caravan = held && std::any_of(held->begin(), held->end(), [&](const StabledVehicle& v) {
        return v.type == StabledVehicle::kCaravan && v.guid == vehicle_id;
    });
    if (armed == beacons_.end() && !owns_caravan) return false;
    const std::string who = player ? player->name : client_key;
    if (!player) {
        spdlog::info("[Caravan] {} summons caravan {} (953) and plays no character with a guid; ignored", client_key, vehicle_id);
        return true;
    }
    if (armed == beacons_.end()) {
        sink_.callout(client_key, "Use a Caravan Request Beacon from your backpack first.");
        spdlog::info("[Caravan] {} summons caravan {} (953) without an armed Caravan Request Beacon; refused", who, vehicle_id);
        return true;
    }
    const std::string beacon_id = armed->second;
    if (sink_.drives_a_wagon(client_key)) {
        sink_.callout(client_key, "Dismount your caravan first.");
        spdlog::info("[Caravan] {} summons caravan {} (953) while driving a wagon; refused", who, vehicle_id);
        return true;
    }
    if (!held) {
        sink_.callout(client_key, "Your caravans could not be read.");
        spdlog::info("[Caravan] {} summons caravan {} (953) and its vehicles were not read this session; refused", who, vehicle_id);
        return true;
    }
    if (!sink_.has_beacon_item(client_key, beacon_id)) {
        beacons_.erase(armed);
        sink_.callout(client_key, "You no longer carry that Caravan Request Beacon.");
        spdlog::info("[Caravan] {} summons caravan {} (953) without beacon {} in the backpack; refused", who, vehicle_id, beacon_id);
        return true;
    }
    if (!cs.position_current) {
        spdlog::info("[Caravan] {} summons caravan {} (953) and the server does not know where it stands yet; refused", who, vehicle_id);
        return true;
    }
    const auto item_guid = CharacterGuidCodec::parse(beacon_id);
    if (!item_guid) {
        beacons_.erase(armed);
        spdlog::warn("[Caravan] {} summons caravan {} (953) with malformed beacon id {}; refused", who, vehicle_id, beacon_id);
        return true;
    }
    if (any_active_or_placed(*held)) {
        sink_.callout(client_key, "You already have an active caravan in the world.");
        spdlog::info("[Caravan] {} summons caravan {} (953) while another caravan is already active or deploying; refused", who, vehicle_id);
        return true;
    }
    const auto found = std::find_if(held->begin(), held->end(), [&](const StabledVehicle& v) {
        return v.type == StabledVehicle::kCaravan && v.guid == vehicle_id;
    });
    if (found == held->end()) {
        sink_.callout(client_key, "That caravan could not be found.");
        spdlog::info("[Caravan] {} summons vehicle {} (953), which is not one of its caravans; refused", who, vehicle_id);
        return true;
    }
    if (found->state != StabledVehicle::kStabled || !found->deploy_item.empty() || found->placed.has_value()) {
        sink_.callout(client_key, "That caravan is not in a stable.");
        spdlog::info("[Caravan] {} summons caravan {} (953), which is not Stabled ({}); refused", who, vehicle_id, describe(*found));
        return true;
    }
    if (found->crates.held() != 0) {
        sink_.callout(client_key, "Only an empty caravan can be summoned.");
        spdlog::info("[Caravan] {} summons caravan {} (953), which holds {} crate(s); refused", who, vehicle_id, found->crates.held());
        return true;
    }
    if (const auto stale = previews_.find(client_key); stale != previews_.end()) {
        answer(client_key, who, DeployableCodec::kSuccess);
        previews_.erase(stale);
    }
    if (cs.caravan_views.launch_node != 0) {
        if (sink_.controller_block(client_key, StabledVehicleCodec::launch_node_block(0)))
            cs.caravan_views.launch_node = 0;
    }
    const auto at = *cs.position_current;
    BunchWriter preview;
    try {
        preview = CaravanDeployCodec::preview(CaravanDeployCodec::kEmptyDeployable, at, cs.facing_deg, *item_guid);
    } catch (const std::exception& error) {
        spdlog::warn("[Caravan] The beacon placement preview of {} cannot be written: {}", who, error.what());
        return true;
    }
    if (!sink_.controller_rpc(client_key, DeployableCodec::kClientSpawnDeployableActor, preview)) {
        spdlog::warn("[Caravan] The beacon placement preview (286) could not be sent to {}", who);
        return true;
    }
    beacons_.erase(armed);
    previews_[client_key] = Preview{found->guid, beacon_id, true};
    spdlog::info("[Caravan] {} summons empty caravan {} (stabled at node {:#x}) with Caravan Request Beacon {}: preview (286, {} bits) sent at ({:.0f}, {:.0f}, {:.0f}) facing {:.1f} deg",
                 who, found->guid, found->stabled_node, beacon_id, preview.bit_pos(), at[0], at[1], at[2], cs.facing_deg);
    return true;
}

bool CaravanDeploy::drop(::ClientTable& clients, const std::string& vehicle_guid) {
    bool dropped = false;
    // A preview a connection holds for the vehicle is cleaned up on its client and forgotten: the player would place a deployable nothing waits for any more.
    for (auto it = previews_.begin(); it != previews_.end();) {
        if (it->second.vehicle_guid != vehicle_guid) {
            ++it;
            continue;
        }
        const auto player = sink_.player(it->first);
        const std::string who = player ? player->name : it->first;
        spdlog::info("[Caravan] {}'s placement preview for vehicle {} is cleaned up (136): the vehicle was deleted", who, vehicle_guid);
        answer(it->first, who, DeployableCodec::kSuccess);
        it = previews_.erase(it);
        dropped = true;
    }
    // A pile that stands for it is over without a wagon: it is never born, its views close as a born pile's do, and its block goes back once nobody has one (`tick`).
    for (auto& [actor, pile] : piles_) {
        if (pile.over() || pile.vehicle.guid != vehicle_guid) continue;
        pile.dropped = true;
        close_views(clients, actor, "its vehicle was deleted");
        spdlog::info("[Caravan] {}'s construction pile actor={:#x} of vehicle {} is dropped: the vehicle was deleted, so no wagon is born", pile.owner_name, actor, vehicle_guid);
        dropped = true;
    }
    return dropped;
}

// ---- the placement ---------------------------------------------------------------------------------------------------------------------------

bool CaravanDeploy::placed(ClientState& cs, const std::string& client_key, const std::optional<DeployStateChange>& placement, uint64_t payload_bits) {
    const auto preview = previews_.find(client_key);
    if (preview == previews_.end()) return false;   // not an item's placement this connection asked for
    const auto player = sink_.player(client_key);
    const std::string who = player ? player->name : client_key;
    constexpr uint8_t kFailed = DeployableCodec::kFailedToDeploy;
    if (!player) {
        refuse(client_key, who, kFailed, "its connection plays no character with a guid");
        return true;
    }
    if (!placement) {
        refuse(client_key, who, kFailed, fmt::format("it does not read to its last bit ({} parameter bits; the item's placement is 4265, docs/caravans-rpcs.md 3.8)", payload_bits));
        return true;
    }
    // The vehicle the preview was shown for still waits for that very item (or, for a Caravan Request Beacon, is still an empty Stabled caravan with the beacon in the backpack).
    const bool is_beacon = preview->second.beacon;
    const uint64_t expected_record = is_beacon ? CaravanDeployCodec::kEmptyDeployable : CaravanDeployCodec::kDeployable;
    const auto vehicles = sink_.vehicles(client_key);
    const StabledVehicle* vehicle = nullptr;
    if (is_beacon) {
        if (sink_.drives_a_wagon(client_key)) {
            refuse(client_key, who, kFailed, "it is seated on a wagon");
            return true;
        }
        if (!vehicles || any_active_or_placed(*vehicles)) {
            refuse(client_key, who, kFailed, "another caravan of the character is already active or placed");
            return true;
        }
        if (!sink_.has_beacon_item(client_key, preview->second.item_id)) {
            refuse(client_key, who, kFailed, fmt::format("beacon {} is no longer in the backpack", preview->second.item_id));
            return true;
        }
        for (const auto& candidate : *vehicles) {
            if (candidate.type == StabledVehicle::kCaravan && candidate.guid == preview->second.vehicle_guid && candidate.state == StabledVehicle::kStabled &&
                candidate.deploy_item.empty() && !candidate.placed.has_value() && candidate.crates.held() == 0)
                vehicle = &candidate;
        }
        if (!vehicle) {
            refuse(client_key, who, kFailed, fmt::format("vehicle {} is no longer an empty stabled caravan", preview->second.vehicle_guid));
            return true;
        }
    } else {
        if (vehicles)
            for (const auto& candidate : *vehicles)
                if (candidate.guid == preview->second.vehicle_guid && candidate.awaits_placement() && candidate.deploy_item == preview->second.item_id) vehicle = &candidate;
        if (!vehicle) {
            refuse(client_key, who, kFailed, fmt::format("vehicle {} no longer waits for the item {}", preview->second.vehicle_guid, preview->second.item_id));
            return true;
        }
    }
    if (placement->record != expected_record || placement->type != CaravanDeployCodec::kDeployableType) {
        refuse(client_key, who, kFailed,
               fmt::format("it names the deployable {:#x} of type {}, and the item's is {:#x} of type {}", placement->record, static_cast<int>(placement->type),
                           expected_record, static_cast<int>(CaravanDeployCodec::kDeployableType)));
        return true;
    }
    const auto& target = placement->target.translation;
    const double yaw = placement->target.yaw_deg();
    if (!std::isfinite(target[0]) || !std::isfinite(target[1]) || !std::isfinite(target[2]) || !std::isfinite(yaw) || !valid_character_position(target)) {
        refuse(client_key, who, kFailed, "its TargetTransform is no number or lies outside the world");
        return true;
    }
    // The node the vehicle was launched at decides how far the deployable may stand (VehicleDeployRadii, slice 0): measured from the node's own place, across the ground -- the client's
    // own check ("Too far from deploy radius!") is the strict one; this is the server's net behind it, never stricter than a client that measures in space. A Caravan Request Beacon
    // (`kEmptyDeployable`, DeployablePlacementRestrictionType::None) summons to the player's location without a node deploy-radius gate: it is held to the placement cylinder around
    // the player instead (kBeaconReachCm), measured from where the server last saw the pawn -- a player whose place the server does not know cannot be checked, and is refused.
    std::optional<ICaravanDeploySink::NodeReach> reach;
    double apart = 0.0;
    if (is_beacon) {
        if (!cs.position_current) {
            refuse(client_key, who, DeployableCodec::kNotInBoundRadius, "the server does not know where the player stands, so the beacon's reach cannot be measured");
            return true;
        }
        const auto& pawn = *cs.position_current;
        apart = std::hypot(target[0] - pawn[0], target[1] - pawn[1]);
        const double rise = std::fabs(target[2] - pawn[2]);
        // Written as "passes only if", with the client's own arithmetic (the floor of the distance across the ground, FreeholdPlantRules::judge).
        if (!(std::floor(apart) <= kBeaconReachCm + kBeaconReachSlackCm) || !(rise <= kBeaconHalfHeightCm)) {
            refuse(client_key, who, DeployableCodec::kNotInBoundRadius,
                   fmt::format("it stands {:.0f} cm from the player across the ground and {:.0f} cm above or below, past the beacon's reach of {:.0f} (and {:.0f}) cm across and {:.0f} cm "
                               "up or down",
                               apart, rise, kBeaconReachCm, kBeaconReachSlackCm, kBeaconHalfHeightCm));
            return true;
        }
    } else {
        reach = sink_.deploy_reach(vehicle->stabled_node);
        if (!reach) {
            refuse(client_key, who, kFailed, fmt::format("the node {:#x} the vehicle was launched at is in no catalog this server has", vehicle->stabled_node));
            return true;
        }
        apart = std::hypot(target[0] - reach->centre[0], target[1] - reach->centre[1]);
        if (apart > reach->radius_cm + kNodeSlackCm) {
            refuse(client_key, who, DeployableCodec::kTooFarError,
                   fmt::format("it stands {:.0f} cm from the centre of node {:#x} across the ground, past the node's deploy radius of {:.0f} cm and the {:.0f} more that are allowed", apart,
                               vehicle->stabled_node, reach->radius_cm, kNodeSlackCm));
            return true;
        }
    }

    // Accepted. The pile is raised first -- its block, and a check that this wire can say it -- so that nothing is stored for a deployable that cannot stand; then ONE transaction takes
    // the item out of the backpack and writes the place and the due time into the row; and only after it has committed does the client hear of it.
    DeployedAt at;
    at.x_cm = target[0];
    at.y_cm = target[1];
    at.z_cm = target[2];
    at.yaw_deg = wrapped_degrees(yaw);
    at.due_at = sink_.synchronized_seconds() + CaravanDeployCodec::kBirthDelaySeconds;
    StabledVehicle placed_vehicle = *vehicle;
    placed_vehicle.state = StabledVehicle::kWaitingDeploy;
    placed_vehicle.deploy_item.clear();
    placed_vehicle.placed = at;
    std::string why;
    const uint64_t actor = raise(placed_vehicle, player->id, player->guid, player->name, why);
    if (!actor) {
        refuse(client_key, who, kFailed, "the deployable cannot stand: " + why);
        return true;
    }
    const std::string item_id = preview->second.item_id;
    const std::string placed_guid = vehicle->guid;
    const uint64_t placed_node = vehicle->stabled_node;
    const auto done = is_beacon ? sink_.summon_place(client_key, placed_guid, item_id, at) : sink_.place(client_key, placed_guid, item_id, at);
    if (!done.done) {
        const auto raised = piles_.find(actor);
        sink_.release_block(raised->second.block_key);
        piles_.erase(raised);
        refuse(client_key, who, kFailed, "the placement could not be stored (the log says why): nothing changed");
        return true;
    }
    previews_.erase(preview);
    if (is_beacon) sink_.evict_stabled_container(client_key, placed_guid);

    const Pile& pile = piles_.at(actor);
    // retail's pkt187, in its order: the preview's clean-up, the item's Remove, the controller's launch node, the pawn's DeployableFX.
    answer(client_key, who, DeployableCodec::kSuccess);
    if (!sink_.item_removed(client_key, done.before, done.after))
        spdlog::warn("[Caravan] The removal of the Caravan item (236) could not be sent to {}: the containers are sent again with the next heartbeat", who);
    // The controller's CaravanLaunchNode := 0, or the node of another vehicle of the character that still waits to be placed: the client's check reads it.
    const auto remaining = sink_.vehicles(client_key);
    const uint64_t next_node = remaining ? launch_node_of(*remaining) : 0;
    if (sink_.controller_block(client_key, StabledVehicleCodec::launch_node_block(next_node)))
        cs.caravan_views.launch_node = next_node;
    else
        spdlog::warn("[Caravan] CaravanLaunchNode {:#x} could not be sent to {}", next_node, who);
    CaravanDeployableFx fx;
    fx.deployable = expected_record;
    fx.location = target;
    fx.owner = pile.wire.actor;
    const auto effect = VehicleMint::guid([this] { return sink_.random_instance_id(); });
    if (effect) fx.effect = effect->words;
    try {
        if (!sink_.pawn_blocks(client_key, CaravanDeployCodec::deployable_fx(FIntrepidNetworkGUID{sink_.interact_info(client_key), 0, 0}, fx)))
            spdlog::warn("[Caravan] DeployableFX could not be sent to {}", who);
    } catch (const std::exception& error) {
        spdlog::warn("[Caravan] DeployableFX cannot be written for {}: {}", who, error.what());
    }
    if (is_beacon) {
        spdlog::info("[Caravan] {} summons empty caravan {} (from node {:#x}, Caravan Request Beacon {}) at ({:.1f}, {:.1f}, {:.1f}) facing {:.1f} deg: the beacon is removed "
                     "from the backpack and the row stores the place and the due time in one transaction (synchronized second {:.0f}); the construction pile stands as actor={:#x}, "
                     "CaravanLaunchNode is now {:#x}, and its wagon is born in {:.0f} s whether or not {} is connected",
                     who, placed_guid, placed_node, item_id, at.x_cm, at.y_cm, at.z_cm, at.yaw_deg, at.due_at, actor, next_node, CaravanDeployCodec::kBirthDelaySeconds, who);
    } else {
        spdlog::info("[Caravan] {} deploys vehicle {} (the Caravan item {}) at ({:.1f}, {:.1f}, {:.1f}) facing {:.1f} deg: {:.0f} cm from the centre of node {:#x} (radius {:.0f} cm); the item is removed "
                     "from the backpack and the row stores the place and the due time in one transaction (synchronized second {:.0f}); the construction pile stands as actor={:#x}, "
                     "CaravanLaunchNode is now {:#x}, and its wagon is born in {:.0f} s whether or not {} is connected",
                     who, placed_guid, item_id, at.x_cm, at.y_cm, at.z_cm, at.yaw_deg, apart, placed_node, reach->radius_cm, at.due_at, actor, next_node,
                     CaravanDeployCodec::kBirthDelaySeconds, who);
    }
    return true;
}

// ---- the piles -------------------------------------------------------------------------------------------------------------------------------

CaravanPile CaravanDeploy::wire_of(const aoc::protocol::PlayerNetGuidBlock& block, const DeployedAt& at, const std::string& owner_name, const std::array<uint32_t, 4>& owner_guid) {
    CaravanPile out;
    // The actor's id and the randomizer its components share, as every actor this server mints; the pile has no component.
    out.actor = NpcEmitter::mint(block, 0, false).actor;
    out.x_cm = at.x_cm;
    out.y_cm = at.y_cm;
    out.z_cm = at.z_cm;
    out.yaw_deg = at.yaw_deg;
    out.owner_name = owner_name;
    out.owner_guid = owner_guid;
    // The clock the client's timer reads, floored to the whole second as the three captures' are, and 120.0 of lifetime: a pile that is stood again by a restart has the time it was
    // placed at, which its due time says (placement + 118).
    out.activation_time = static_cast<float>(std::floor(aoc::world::GameClock::to_client(at.due_at - CaravanDeployCodec::kBirthDelaySeconds)));
    out.lifetime = CaravanDeployCodec::kLifetimeSeconds;
    return out;
}

uint64_t CaravanDeploy::raise(const StabledVehicle& vehicle, const std::string& character_id, const std::array<uint32_t, 4>& owner_guid, const std::string& owner_name,
                              std::string& why) {
    if (!vehicle.placed) {
        why = "the vehicle has no placement";
        return 0;
    }
    const std::string block_key = "caravan_pile:" + std::to_string(++raised_);
    const auto block = sink_.allocate_block(block_key);
    if (!block.is_valid()) {
        why = "the server has no NetGUID block to give the deployable";
        return 0;
    }
    Pile pile;
    pile.vehicle = vehicle;
    pile.character_id = character_id;
    pile.owner_guid = owner_guid;
    pile.owner_name = owner_name;
    pile.wire = wire_of(block, *vehicle.placed, owner_name, owner_guid);
    pile.block_key = block_key;
    // The open built once, for the viewer it is largest for -- one that has not been sent the class -- so that what this accepts no tick can refuse.
    try {
        BunchWriter payload;
        size_t split = 0;
        CaravanDeployCodec::build_payload(pile.wire, false, false, payload, &split);
        NpcEmitter::open_fragments(payload, split, 1, NpcEmitter::kFirstChannelSequence);
    } catch (const std::exception& error) {
        sink_.release_block(block_key);
        why = error.what();
        return 0;
    }
    const uint64_t actor = pile.wire.actor.ObjectId;
    piles_.emplace(actor, std::move(pile));
    return actor;
}

size_t CaravanDeploy::restore(const std::vector<WorldVehicle>& vehicles) {
    size_t stood = 0;
    for (const auto& world : vehicles) {
        const StabledVehicle& vehicle = world.vehicle;
        if (vehicle.type != StabledVehicle::kCaravan || vehicle.state != StabledVehicle::kWaitingDeploy || !vehicle.deploy_item.empty() || !vehicle.placed) continue;
        const bool stands = std::any_of(piles_.begin(), piles_.end(), [&](const auto& entry) { return entry.second.vehicle.guid == vehicle.guid; });
        if (stands) {
            ++stood;
            continue;
        }
        const auto owner = CharacterGuidCodec::parse(world.character_id);
        if (!owner) {
            spdlog::warn("[Caravan] The deployable of vehicle {} is not restored: its owner's id {} is no FGuid", vehicle.guid, world.character_id);
            continue;
        }
        std::string why;
        const uint64_t actor = raise(vehicle, world.character_id, *owner, world.character_name, why);
        if (!actor) {
            spdlog::warn("[Caravan] The deployable of vehicle {} ({}'s) is not restored: {}", vehicle.guid, world.character_name, why);
            continue;
        }
        const auto& at = *vehicle.placed;
        spdlog::info("[Caravan] {}'s deployable of vehicle {} stands again after a restart: actor={:#x} at ({:.1f}, {:.1f}, {:.1f}) facing {:.1f} deg, its wagon due at synchronized second {:.0f}",
                     world.character_name, vehicle.guid, actor, at.x_cm, at.y_cm, at.z_cm, at.yaw_deg, at.due_at);
        ++stood;
    }
    return stood;
}

size_t CaravanDeploy::vehicles_read(const std::string& character_id, const std::string& character_name, const std::vector<StabledVehicle>& vehicles) {
    std::vector<WorldVehicle> world;
    world.reserve(vehicles.size());
    for (const auto& vehicle : vehicles) world.push_back(WorldVehicle{character_id, character_name, vehicle});
    return restore(world);
}

bool CaravanDeploy::waiting(const std::string& vehicle_guid) const {
    return std::any_of(piles_.begin(), piles_.end(), [&](const auto& entry) { return !entry.second.over() && entry.second.vehicle.guid == vehicle_guid; });
}

std::string CaravanDeploy::preview_of(const std::string& client_key) const {
    const auto found = previews_.find(client_key);
    return found == previews_.end() ? std::string() : found->second.vehicle_guid;
}

// ---- the birth -------------------------------------------------------------------------------------------------------------------------------

void CaravanDeploy::close_views(::ClientTable& clients, uint64_t actor, const char* why) {
    for (auto& [client_key, cs] : clients) {
        auto& views = cs.caravan_views.piles;
        const auto view = views.find(actor);
        // Never mid-delivery: a close on a channel the client has no actor on answers with a lost connection; a later tick closes it once the open is whole.
        if (view == views.end() || !view->second.delivery.opened) continue;
        const bool closed = sink_.close_and_release(cs, client_key, view->second.channel, actor);
        spdlog::info("[Caravan] close the construction pile actor={:#x} ch={} to {} ({}{})", actor, view->second.channel, client_key, why, closed ? "" : "; abandoned: the close could not be sent");
        views.erase(view);
    }
}

void CaravanDeploy::birth(::ClientTable& clients, Pile& pile, double clock) {
    const auto& at = *pile.vehicle.placed;
    // The wagon stands at the pile's x and y, a wagon's resting height above the floor under its footprint, facing yaw 0 -- as retail's four opens do, whatever the deployable's yaw was.
    const double birth_floor_z = sink_.ground_birth_z(at.x_cm, at.y_cm, at.z_cm, CaravanDeployCodec::kBirthYawDeg);
    const ParkedAt parked{at.x_cm, at.y_cm, birth_floor_z + aoc::protocol::emit::CaravanUnstuckCodec::kRestHeightCm, CaravanDeployCodec::kBirthYawDeg, ParkedAt::kGround};
    // The database first: memory follows it, never the other way. Idempotent, so a birth that stopped after it is asked for again without harm.
    if (!pile.activated) {
        if (!sink_.activate(pile.character_id, pile.vehicle.guid, parked)) {
            pile.retry_at = clock + kRetrySeconds;
            spdlog::warn("[Caravan] {}'s caravan {} is due, and its row could not be made Active (the log says why): tried again in {:.0f} s; the deployable stands until it is",
                         pile.owner_name, pile.vehicle.guid, kRetrySeconds);
            return;
        }
        pile.activated = true;
    }
    // The connection that plays the owner now, if any: the wagon's owner_key (its own tests' key), and whom SpawnedVehicle is sent to.
    std::vector<std::string> owners;
    for (auto& [client_key, cs] : clients) {
        if (cs.phase < ClientState::CONNECTED || !cs.world_bootstrap_complete) continue;
        const auto guid = CharacterGuidCodec::parse(cs.char_id);
        if (guid && *guid == pile.owner_guid) owners.push_back(client_key);
    }
    CaravanService::Standing standing;
    standing.vehicle = pile.vehicle;
    standing.vehicle.state = StabledVehicle::kActive;
    standing.vehicle.deploy_item.clear();
    standing.vehicle.placed.reset();
    standing.vehicle.parked = parked;
    standing.owner_guid = pile.owner_guid;
    standing.owner_name = pile.owner_name;
    standing.owner_key = owners.empty() ? std::string() : owners.front();
    standing.x_cm = parked.x_cm;
    standing.y_cm = parked.y_cm;
    standing.z_cm = parked.z_cm;
    standing.yaw_deg = parked.yaw_deg;
    standing.mode = VehicleMode::Ground;
    const auto made = sink_.stand(standing);
    if (!made.ok()) {
        pile.retry_at = clock + kRetrySeconds;
        spdlog::warn("[Caravan] {}'s caravan {} is due and its row is Active, but its wagon cannot stand: {}; tried again in {:.0f} s", pile.owner_name, pile.vehicle.guid, made.error,
                     kRetrySeconds);
        return;
    }
    pile.born = true;
    // retail's order: the deployable's close, SpawnedVehicle on the owner's InteractInfo, and the wagon's open (the service's next tick) after them.
    close_views(clients, pile.wire.actor.ObjectId, "its wagon is born");
    for (const auto& client_key : owners) {
        try {
            if (!sink_.pawn_blocks(client_key, CaravanDeployCodec::spawned_vehicle(FIntrepidNetworkGUID{sink_.interact_info(client_key), 0, 0}, made.actor)))
                spdlog::warn("[Caravan] SpawnedVehicle could not be sent to {}", client_key);
        } catch (const std::exception& error) {
            spdlog::warn("[Caravan] SpawnedVehicle cannot be written for {}: {}", client_key, error.what());
        }
    }
    spdlog::info("[Caravan] {}'s caravan {} deploys: its {:.0f} s are up, the construction pile actor={:#x} is closed and the wagon stands as actor={:#x} at ({:.1f}, {:.1f}, {:.1f}) facing {:.1f} deg "
                 "(the row is Active there; {} connection(s) of the owner told)",
                 pile.owner_name, pile.vehicle.guid, CaravanDeployCodec::kBirthDelaySeconds, pile.wire.actor.ObjectId, made.actor.ObjectId, parked.x_cm, parked.y_cm, parked.z_cm,
                 parked.yaw_deg, owners.size());
}

void CaravanDeploy::open(ClientState& cs, const std::string& client_key, const Pile& pile, uint32_t channel) {
    const bool known = cs.caravan_views.pile_class_exported;
    BunchWriter payload;
    size_t split = 0;
    const size_t bits = CaravanDeployCodec::build_payload(pile.wire, known, false, payload, &split);
    auto fragments = NpcEmitter::open_fragments(payload, split, channel, sink_.open_sequence(cs, channel));
    const size_t count = fragments.size();
    const uint64_t actor = pile.wire.actor.ObjectId;
    auto& view = cs.caravan_views.piles[actor];
    view.channel = channel;
    view.carried_class = !known;
    view.delivery.fragments = std::move(fragments);
    sink_.deliver(cs, client_key, channel, view.delivery);
    // The client holds the class once the open that carried it is whole.
    if (view.delivery.opened && view.carried_class) cs.caravan_views.pile_class_exported = true;
    spdlog::info("[Caravan] open the construction pile actor={:#x} ch={} to {} ({} bits in {} fragments, {})", actor, channel, client_key, bits, count,
                 known ? "no class exported (this connection has it)" : "exports the deployable's class");
}

void CaravanDeploy::sync_launch_node(ClientState& cs, const std::string& client_key) {
    if (cs.caravan_views.launch_node_synced) return;
    const auto vehicles = sink_.vehicles(client_key);
    if (!vehicles) return;   // not read yet (or the connection plays no character): asked again next tick
    const uint64_t node = launch_node_of(*vehicles);
    if (node == 0) {
        cs.caravan_views.launch_node_synced = true;
        return;
    }
    if (!sink_.controller_block(client_key, StabledVehicleCodec::launch_node_block(node))) {
        spdlog::warn("[Caravan] CaravanLaunchNode {:#x} could not be sent to {} at login: asked again next tick", node, client_key);
        return;
    }
    cs.caravan_views.launch_node_synced = true;
    cs.caravan_views.launch_node = node;
    spdlog::info("[Caravan] {} logged in with a vehicle that waits to be placed: the controller's CaravanLaunchNode is set to {:#x}", client_key, node);
}

void CaravanDeploy::tick(::ClientTable& clients, double radius_cm, int tick_ms, int opens_per_tick, TimePoint now) {
    // The births, on every call: the 118 s are no business of the world objects' cadence, and nothing here waits for a connection.
    const double clock = sink_.synchronized_seconds();
    for (auto& [actor, pile] : piles_)
        if (!pile.over() && clock >= pile.due() && clock >= pile.retry_at) birth(clients, pile, clock);
    if (now < next_tick_) return;
    next_tick_ = now + std::chrono::milliseconds(tick_ms);
    if (piles_.empty() && std::none_of(clients.begin(), clients.end(), [](const auto& entry) { return !entry.second.caravan_views.launch_node_synced; })) return;

    const double close_radius = radius_cm * aoc::world::MonsterPopulation::kCloseRadiusScale;
    for (auto& [client_key, cs] : clients) {
        if (cs.phase < ClientState::CONNECTED || !cs.world_bootstrap_complete || !cs.position_current) continue;
        const auto& at = *cs.position_current;
        const auto distance = [&at](const Pile& pile) { return std::hypot(pile.wire.x_cm - at[0], pile.wire.y_cm - at[1]); };
        auto& views = cs.caravan_views.piles;

        sink_.reclaim_channels(cs);
        sync_launch_node(cs, client_key);

        // Pass 0: a pile that is born or gone, and the ones its viewer has left behind. Never mid-delivery.
        for (auto it = views.begin(); it != views.end();) {
            if (!it->second.delivery.opened) {
                ++it;
                continue;
            }
            const auto live = piles_.find(it->first);
            if (live != piles_.end() && !live->second.over() && distance(live->second) <= close_radius) {
                ++it;
                continue;
            }
            const bool closed = sink_.close_and_release(cs, client_key, it->second.channel, it->first);
            spdlog::info("[Caravan] close the construction pile actor={:#x} ch={} to {} ({}{})", it->first, it->second.channel, client_key,
                         live != piles_.end() && live->second.dropped ? "its vehicle was deleted" : live == piles_.end() || live->second.born ? "its wagon is born" : "out of range",
                         closed ? "" : "; abandoned: the close could not be sent");
            it = views.erase(it);
        }

        // A full ack window holds every send below (world_traffic_window.h).
        if (!cs.world_traffic_ready(client_key)) continue;

        // Pass 1: an open still in flight.
        for (auto& [actor, view] : views) {
            if (view.delivery.opened) continue;
            sink_.deliver(cs, client_key, view.channel, view.delivery);
            if (view.delivery.opened && view.carried_class) cs.caravan_views.pile_class_exported = true;
        }

        // Pass 2: the piles newly in reach.
        int opened = 0;
        for (const auto& [actor, pile] : piles_) {
            if (opened >= opens_per_tick) break;
            if (pile.over() || views.count(actor)) continue;
            if (distance(pile) > radius_cm) continue;
            if (!cs.population_channels.may_open(actor)) continue;
            const auto channel = sink_.acquire_channel(cs, actor);
            if (!channel) break;
            open(cs, client_key, pile, channel);
            ++opened;
        }
    }

    // A pile that is over -- born, or dropped with its vehicle -- and that no connection has a view of any more is done with: its block goes back.
    for (auto it = piles_.begin(); it != piles_.end();) {
        const uint64_t actor = it->first;
        const bool viewed = std::any_of(clients.begin(), clients.end(), [actor](const auto& entry) { return entry.second.caravan_views.piles.count(actor) > 0; });
        if (!it->second.over() || viewed) {
            ++it;
            continue;
        }
        sink_.release_block(it->second.block_key);
        it = piles_.erase(it);
    }
}

}  // namespace aoc::net
