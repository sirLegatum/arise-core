// ============================================================================
//  features/caravans/net/caravan_master.cpp -- see caravan_master.h and docs/caravans.md (M7.4 slices 1 and 2 "as built").
// ============================================================================
#include "features/caravans/net/caravan_master.h"

#include "features/caravans/data/basic_caravan.h"
#include "features/caravans/data/crate_store.h"
#include "features/caravans/wire/caravan_cargo_codec.h"
#include "features/caravans/wire/caravan_turn_in_codec.h"
#include "protocol/emit/boats/stabled_vehicle_codec.h"
#include "protocol/emit/character_guid_codec.h"
#include "protocol/emit/guid_hex.h"
#include "protocol/emit/item_instance_codec.h"
#include "protocol/emit/owner_info_codec.h"
#include "protocol/emit/rpc_parameters.h"
#include "protocol/emit/vendor_codec.h"

#include <fmt/format.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

namespace aoc::net {

using aoc::protocol::emit::BunchWriter;
using aoc::protocol::emit::CaravanCargoCodec;
using aoc::protocol::emit::CaravanTurnInCodec;
using aoc::protocol::emit::CharacterGuidCodec;
using aoc::protocol::emit::FIntrepidNetworkGUID;
using aoc::protocol::emit::GuidHex;
using aoc::protocol::emit::ItemInstanceCodec;
using aoc::protocol::emit::OwnerInfoCodec;
using aoc::protocol::emit::RpcParameterWriter;
using aoc::protocol::emit::StabledVehicleCodec;
using aoc::protocol::emit::StabledVehicleWindowCodec;
using aoc::protocol::emit::VendorCodec;

namespace {

// A stored vehicle as the lifted 235 writer takes it: the guid as its four words, each part as the item it is (ItemInstanceCodec::from_owned: the instance's own guid,
// record, quantity, quality, durability and creation time) with its slot and `bIsBaseComponent`.
StabledVehicleCodec::Vehicle wire_of(const StabledVehicle& vehicle) {
    const auto guid = CharacterGuidCodec::parse(vehicle.guid);
    if (!guid) throw std::invalid_argument("A stabled vehicle's guid is an FGuid: " + vehicle.guid);
    StabledVehicleCodec::Vehicle out;
    out.guid = *guid;
    for (const auto& part : vehicle.parts) out.components.push_back({part.slot, ItemInstanceCodec::from_owned(part.item), part.base});
    out.stabled_node = vehicle.stabled_node;
    out.base_record = vehicle.template_id;
    out.state = vehicle.state;
    out.type = vehicle.type;
    out.empty = false;   // 0 in every captured entry: what bIsEmpty means is not known (docs/caravans-master.md 0.1)
    return out;
}

// A caravan the character keeps at `node`: of the Caravan type and not destroyed (a destroyed one holds no place and is not listed). The window lists them, and the limit counts them,
// as the boats lane counts a harbour's ships (stabled_at, origin/fishing-and-harbours: src/world/boats/stabled_vehicles.h).
bool kept_at(const StabledVehicle& vehicle, uint64_t node) { return vehicle.kept_at(node); }

std::vector<StabledVehicle> kept_at(const std::vector<StabledVehicle>& vehicles, uint64_t node) {
    std::vector<StabledVehicle> out;
    for (const auto& vehicle : vehicles)
        if (kept_at(vehicle, node)) out.push_back(vehicle);
    return out;
}

// A caravan the character keeps IN THE STABLE at `node`: the ones the client shows a container for (the vehicle's crate store, created on the pawn and named in OwnerInfo's h72). A launched
// vehicle is still listed -- state WaitingDeploy, in the 235 -- and still holds the node's slot (`kept_at`), but its container was destroyed at the launch and is not made again.
bool stabled_at(const StabledVehicle& vehicle, uint64_t node) {
    return vehicle.type == StabledVehicle::kCaravan && vehicle.stabled_node == node && vehicle.state == StabledVehicle::kStabled;
}

std::vector<StabledVehicle> stabled_at(const std::vector<StabledVehicle>& vehicles, uint64_t node) {
    std::vector<StabledVehicle> out;
    for (const auto& vehicle : vehicles)
        if (stabled_at(vehicle, node)) out.push_back(vehicle);
    return out;
}

// bHasActive: the character has a caravan in the world (EAoCCaravanState::Active). No caravan is before slice 4: a launched one waits in state WaitingDeploy and does not set it; the
// captured 235 with the flag set is the 507's (docs/caravans-master.md A.2).
bool any_active(const std::vector<StabledVehicle>& vehicles) {
    return std::any_of(vehicles.begin(), vehicles.end(),
                       [](const StabledVehicle& vehicle) { return vehicle.type == StabledVehicle::kCaravan && vehicle.state == StabledVehicle::kActive; });
}

// EStabledVehicleErrorType's names (client type layout), the ones a purchase and a launch refuse with. Nothing carries the enum to the client: the log names it.
constexpr const char* kGeneralError = "GeneralError";
constexpr const char* kInsufficientCurrencyPurchase = "InsufficientCurrencyPurchase";
constexpr const char* kNoAvailableVehicleSlots = "NoAvailableVehicleSlots";
constexpr const char* kNoInventoryRoom = "NoInventoryRoom";
constexpr const char* kAlreadyActiveVehicleLaunch = "AlreadyActiveVehicleLaunch";
constexpr const char* kLaunchingAtWrongNode = "LaunchingAtWrongNode";
constexpr const char* kInsufficientCurrencyLaunch = "InsufficientCurrencyLaunch";
constexpr const char* kStorageNotEmpty = "StorageNotEmpty";

constexpr uint64_t kStatUtilitySlots = 0x5429e4d4da3f0004ULL;
constexpr uint64_t kBasicArmorItem = 0x5429e4f219fb00a2ULL;

bool is_caravan_equip_slot(uint8_t slot) {
    return slot >= static_cast<uint8_t>(aoc::protocol::emit::CaravanSlot::Chassis) &&
           slot <= static_cast<uint8_t>(aoc::protocol::emit::CaravanSlot::Utility_5);
}

uint32_t unlocked_utility_slots(ICaravanMasterSink& sink, const std::vector<StabledPart>& parts) {
    for (const auto* part : effective_caravan_parts(parts)) {
        if (part->slot != static_cast<uint8_t>(aoc::protocol::emit::CaravanSlot::Armor)) continue;
        const uint32_t quality = part->item.creation && part->item.creation->quality > 0 ? part->item.creation->quality : 1u;
        if (const auto stat = sink.part_stat(part->item.variant.item_id, quality, kStatUtilitySlots))
            return *stat > 0.0 ? static_cast<uint32_t>(*stat + 0.5) : 0u;
        if (part->item.variant.item_id == kBasicArmorItem) return 1u;
        return 0u;
    }
    return 0u;
}

}  // namespace

BunchWriter CaravanMaster::no_vehicles() { return vehicle_list(std::vector<StabledVehicle>{}, false); }

BunchWriter CaravanMaster::vehicle_list(const std::vector<StabledVehicle>& vehicles, bool has_active) {
    if (vehicles.empty()) {
        BunchWriter out;
        RpcParameterWriter(out).skipped().boolean(has_active);   // the array not written: an empty TArray is its default; bHasActive, a bool: its value alone
        return out;
    }
    std::vector<StabledVehicleCodec::Vehicle> wire;
    wire.reserve(vehicles.size());
    for (const auto& vehicle : vehicles) wire.push_back(wire_of(vehicle));
    return StabledVehicleCodec::vehicle_list(wire, has_active);
}

BunchWriter CaravanMaster::vehicle_data(const StabledVehicle& vehicle, uint8_t type) {
    StabledVehicleCodec::Vehicle wire = wire_of(vehicle);
    wire.type = type;
    // [1 the array is written][u16 count][the one vehicle][bHasActive]: the vehicle is what is between the 17 bits in front of it and the one bit behind it.
    const BunchWriter list = StabledVehicleCodec::vehicle_list({wire}, false);
    constexpr size_t kBefore = 1 + 16, kAfter = 1;
    BunchWriter out;
    out.write_bit_range(list.data(), kBefore, list.bit_pos() - kBefore - kAfter);
    return out;
}

bool CaravanMaster::open_window(const std::string& client_key, uint64_t node) {
    if (!node) {
        spdlog::info("[CaravanMaster] {} asks to manage its caravans at a Caravan Master that belongs to no node this server knows; refused", client_key);
        return false;
    }
    // The Storage button's messages are asked for the moment the window opens, and answered only for a node a window was offered for: offered first, then shown.
    const bool storage = sink_.offer_storage(client_key, node);
    windows_[client_key] = node;
    if (!sink_.controller_rpc(client_key, StabledVehicleWindowCodec::kClientShowStabledVehicleWindow,
                              StabledVehicleWindowCodec::window_parameters(node, StabledVehicleWindowCodec::kCaravan))) {
        windows_.erase(client_key);
        spdlog::warn("[CaravanMaster] The Caravan window of node {:#x} could not be sent to {}", node, client_key);
        return false;
    }
    spdlog::info("[CaravanMaster] {} opens the Caravan window of node {:#x} (283, type Caravan); {}", client_key, node,
                 storage ? "the node's warehouse is offered for the Storage button"
                         : "the node has no warehouse definition: the window opens without Storage");
    return true;
}

bool CaravanMaster::fetch_vehicles(const std::string& client_key, const StabledVehicleWindowCodec::Fetch& fetch) {
    if (fetch.type != StabledVehicleWindowCodec::kCaravan) return false;
    const auto window = windows_.find(client_key);
    if (window == windows_.end() || window->second != fetch.node) {
        spdlog::info("[CaravanMaster] {} asks for the caravans at node {:#x} (510) with no Caravan Master's window open for it{}; ignored", client_key, fetch.node,
                     window == windows_.end() ? std::string() : " (its window is for node " + fmt::format("{:#x}", window->second) + ")");
        return true;
    }
    // The character's caravans as read at login: a list that was not read is not a list of none, but there is nothing else to show.
    const auto held = sink_.vehicles(client_key);
    if (!held) spdlog::warn("[CaravanMaster] The caravans of {} were not read this session: its list at node {:#x} is empty", client_key, fetch.node);
    const auto here = held ? kept_at(*held, fetch.node) : std::vector<StabledVehicle>{};
    BunchWriter list;
    try {
        list = vehicle_list(here, held && any_active(*held));
    } catch (const std::exception& error) {
        spdlog::warn("[CaravanMaster] The caravans of {} at node {:#x} cannot be written: {}; the empty list is sent", client_key, fetch.node, error.what());
        list = no_vehicles();
    }
    if (!sink_.controller_rpc(client_key, StabledVehicleCodec::kClientReceiveStabledVehiclesFromFetch, list))
        spdlog::warn("[CaravanMaster] The list of caravans at node {:#x} could not be sent to {}", fetch.node, client_key);
    else if (here.empty())
        spdlog::info("[CaravanMaster] {} asks for the caravans at node {:#x} (510): none stored; the empty list (235) is sent", client_key, fetch.node);
    else
        spdlog::info("[CaravanMaster] {} asks for the caravans at node {:#x} (510): {} stored; the list (235, {} bits) is sent", client_key, fetch.node, here.size(), list.bit_pos());
    return true;
}

bool CaravanMaster::fetch_inventories(const std::string& client_key, uint64_t node) {
    const auto window = windows_.find(client_key);
    if (window == windows_.end() || window->second != node) return false;
    const auto owner = sink_.player(client_key);
    const auto held = sink_.vehicles(client_key);
    // The caravans in the stable only: a launched one's container was destroyed at the launch and is not made again for a vehicle that waits in the world.
    const auto here = held ? stabled_at(*held, node) : std::vector<StabledVehicle>{};
    if (!owner || here.empty()) {
        spdlog::info("[CaravanMaster] {} asks for the inventories of the caravans at node {:#x} (pawn 157): none stored; nothing is sent", client_key, node);
        return true;
    }
    // Each caravan's container: the one this connection has, or -- a caravan bought in an earlier session -- a new one, created on the pawn before the cache that names it
    // (INFERRED: no capture has a first 157 with a vehicle in the stable, docs/caravans-master.md E slice 2).
    std::vector<OwnerInfoCodec::StabledContainer> entries;
    for (const auto& vehicle : here) {
        const auto guid = CharacterGuidCodec::parse(vehicle.guid);
        const auto container = guid ? container_of(client_key, *owner, vehicle) : std::nullopt;
        if (!container) {
            spdlog::warn("[CaravanMaster] The container of {}'s caravan {} at node {:#x} could not be made: it is left out of the cache", owner->name, vehicle.guid, node);
            continue;
        }
        entries.push_back({*guid, *container});
    }
    if (entries.empty()) return true;
    if (!sink_.owner_info_block(client_key, OwnerInfoCodec::stabled_cache_properties(node, entries)))
        spdlog::warn("[CaravanMaster] The containers of the caravans at node {:#x} could not be named to {} (OwnerInfo h72)", node, client_key);
    else
        spdlog::info("[CaravanMaster] {} asks for the inventories of the caravans at node {:#x} (pawn 157): {} container{} named in OwnerInfo h72", client_key, node, entries.size(),
                     entries.size() == 1 ? "" : "s");
    return true;
}

void CaravanMaster::refuse(const std::string& client_key, const std::string& who, const std::string& what, const char* error, const std::string& text, const std::string& why) {
    const bool shown = sink_.callout(client_key, text);
    spdlog::info("[CaravanMaster] {} {}: refused, {} -- {} (\"{}\"{}; EStabledVehicleErrorType has no carrier in the SDK, so the player is told by a callout: a guess)", who, what, error, why,
                 text, shown ? "" : ", the callout could not be sent");
}

bool CaravanMaster::purchase(const std::string& client_key, const StabledVehicleCodec::Purchase& request) {
    if (request.type != StabledVehicleWindowCodec::kCaravan) return false;   // the Boat's is the boats lane's; one of no type is nobody's
    // The 752 names a template and a type and no node: the node is the open window's.
    const auto window = windows_.find(client_key);
    if (window == windows_.end()) {
        spdlog::info("[CaravanMaster] {} buys vehicle {:#x} (752) with no Caravan Master's window open; ignored", client_key, request.record);
        return true;
    }
    const uint64_t node = window->second;
    const auto owner = sink_.player(client_key);
    if (!owner) {
        spdlog::info("[CaravanMaster] {} buys vehicle {:#x} at node {:#x} (752) and plays no character; ignored", client_key, request.record, node);
        return true;
    }
    const std::string& who = owner->name;
    const std::string what = fmt::format("buys vehicle {:#x} at node {:#x}", request.record, node);

    // Everything below is refused before a byte is written.
    if (request.record != BasicCaravan::kRecord) {
        refuse(client_key, who, what, kGeneralError, "That caravan is not sold here.", "the template is not Caravan_Basic, the only one sold (the only one any capture shows)");
        return true;
    }
    const auto held = sink_.vehicles(client_key);
    const auto copper = sink_.copper(client_key);
    if (!held || !copper) {
        refuse(client_key, who, what, kGeneralError, "Your caravans could not be read.",
               held ? "the stored wallet was not read this session" : "the stored vehicles were not read this session");
        return true;
    }
    const auto here = kept_at(*held, node).size();
    const auto allowed = sink_.vehicles_per_node();
    if (here >= allowed) {
        refuse(client_key, who, what, kNoAvailableVehicleSlots, "You have no room for another caravan here.", fmt::format("{} caravan(s) here of {}", here, allowed));
        return true;
    }
    if (*copper < kBasicCaravanPrice) {
        refuse(client_key, who, what, kInsufficientCurrencyPurchase, "You do not have enough copper.", fmt::format("holds {} copper of {}", *copper, kBasicCaravanPrice));
        return true;
    }

    // The vehicle: its own guid and its six base parts, by the function that makes a GM's wagon's, at this second.
    auto vehicle = VehicleMint::basic_caravan([this] { return sink_.random_instance_id(); }, sink_.now_ticks(), node);
    if (!vehicle) {
        refuse(client_key, who, what, kGeneralError, "The caravan could not be made.", "the server could not mint a guid for it or one of its parts");
        return true;
    }
    const auto [initial_width, initial_height] = caravan_crate_dimensions(
        vehicle->template_id, vehicle->parts,
        [this](uint64_t part_item_id, uint32_t quality, uint64_t stat_id) { return sink_.part_stat(part_item_id, quality, stat_id); });
    if (initial_width != 0 && initial_height != 0) vehicle->crates = CrateStore::of_size(initial_width, initial_height);

    // One transaction: the vehicle's row, its parts and the 1000 copper. Memory takes the stored balance and the vehicle inside the sink, after the commit.
    switch (sink_.purchase(client_key, *vehicle, kBasicCaravanPrice)) {
    case ICaravanMasterSink::Bought::Done: break;
    case ICaravanMasterSink::Bought::NoFunds:
        refuse(client_key, who, what, kInsufficientCurrencyPurchase, "You do not have enough copper.", "the stored purse cannot pay (AR001), though the purse in memory could: nothing is stored");
        return true;
    case ICaravanMasterSink::Bought::Failed:
        refuse(client_key, who, what, kGeneralError, "The caravan could not be stabled.", "the vehicle could not be stored (the server's log says why): nothing is stored, nothing is taken");
        return true;
    }

    // Stored. Retail's order (L256, A251): the cost, in the Money tier and in COPPER; the wallet's block, the stored balance the character adopted with the commit; the container
    // the vehicle's crate store is shown in, created on the pawn. The client's own 510, 157 and 177 follow, and are answered as they ask.
    const auto cost = VendorCodec::currency_callout_parameters(kMoneyTier, -static_cast<int64_t>(kBasicCaravanPrice));
    if (!sink_.controller_rpc(client_key, VendorCodec::kClientShowCurrencyCallout, cost))
        spdlog::warn("[CaravanMaster] The cost of the caravan ({} copper, 266) could not be sent to {}", kBasicCaravanPrice, client_key);
    if (!sink_.send_wallet(client_key)) spdlog::warn("[CaravanMaster] The wallet of {} could not be sent after the purchase; it goes out on its next change", client_key);
    const auto container = container_of(client_key, *owner, *vehicle);
    const auto left = sink_.copper(client_key);
    spdlog::info("[CaravanMaster] {} buys a Caravan_Basic at node {:#x} for {} copper (752): vehicle {} stabled with its {} parts, {} copper left; the 266 and the wallet are sent{}", who, node,
                 kBasicCaravanPrice, vehicle->guid, vehicle->parts.size(), left ? std::to_string(*left) : std::string("an unknown number of"),
                 container ? fmt::format(", and its container {:#x} is created on the pawn", container->ObjectId)
                           : std::string(", but its container could not be made: the next 157 makes it"));
    return true;
}

BunchWriter CaravanMaster::launch_properties(uint64_t node, const std::vector<OwnerInfoCodec::StabledContainer>& remaining) {
    OwnerInfoCodec::WarehouseContainers lists;
    lists.resource = OwnerInfoCodec::ContainerList{};   // h69 [SIP 69][u16 0][SIP 0]: the Storage button's window closes with the Caravan window
    lists.crates = OwnerInfoCodec::ContainerList{};     // h70 [SIP 70][u16 0][SIP 0]
    lists.stabled_cache = OwnerInfoCodec::StabledCache{node, remaining};   // h72 `{node, no entries}` when the launched vehicle was the node's only one
    return OwnerInfoCodec::warehouse_properties(lists);
}

bool CaravanMaster::launch(const std::string& client_key, const StabledVehicleCodec::Launch& request) {
    if (request.type != StabledVehicleWindowCodec::kCaravan) return false;   // the Boat's is the boats lane's; one of no type is nobody's
    const std::string vehicle_id = GuidHex::format(request.guid);
    // The 700 names a vehicle and a type and no node: the node is the open window's.
    const auto window = windows_.find(client_key);
    if (window == windows_.end()) {
        spdlog::info("[CaravanMaster] {} launches vehicle {} (700) with no Caravan Master's window open; ignored", client_key, vehicle_id);
        return true;
    }
    const uint64_t node = window->second;
    const auto owner = sink_.player(client_key);
    if (!owner) {
        spdlog::info("[CaravanMaster] {} launches vehicle {} at node {:#x} (700) and plays no character; ignored", client_key, vehicle_id, node);
        return true;
    }
    const std::string& who = owner->name;
    const std::string what = fmt::format("launches vehicle {} at node {:#x}", vehicle_id, node);

    // Everything below is refused before a byte is written.
    const auto held = sink_.vehicles(client_key);
    const auto copper = sink_.copper(client_key);
    if (!held || !copper) {
        refuse(client_key, who, what, kGeneralError, "Your caravans could not be read.",
               held ? "the stored wallet was not read this session" : "the stored vehicles were not read this session");
        return true;
    }
    const auto found = std::find_if(held->begin(), held->end(), [&](const StabledVehicle& candidate) { return candidate.type == StabledVehicle::kCaravan && candidate.guid == vehicle_id; });
    if (found == held->end()) {
        refuse(client_key, who, what, kGeneralError, "That caravan could not be found.", "it is not one of the character's caravans");
        return true;
    }
    const StabledVehicle& vehicle = *found;
    if (vehicle.stabled_node != node) {
        refuse(client_key, who, what, kLaunchingAtWrongNode, "That caravan is not stabled here.", fmt::format("it is stabled at node {:#x}", vehicle.stabled_node));
        return true;
    }
    if (vehicle.state != StabledVehicle::kStabled) {
        refuse(client_key, who, what, kAlreadyActiveVehicleLaunch, "That caravan is already launched.",
               fmt::format("its state is {}, not Stabled ({})", static_cast<unsigned>(vehicle.state), static_cast<unsigned>(StabledVehicle::kStabled)));
        return true;
    }
    if (*copper < kBasicCaravanLaunchFee) {
        refuse(client_key, who, what, kInsufficientCurrencyLaunch, "You do not have enough copper.", fmt::format("holds {} copper of {}", *copper, kBasicCaravanLaunchFee));
        return true;
    }
    if (!sink_.backpack_has_room(client_key)) {
        refuse(client_key, who, what, kNoInventoryRoom, "Your backpack is full.", "the backpack has no free slot for the deploy item");
        return true;
    }
    // The deploy item's instance id is minted here, before the transaction, so that the vehicle's row can name it: the item's guid is not the vehicle's, and the server remembers which
    // item belongs to which vehicle (docs/caravans-master.md A.4). It is the server's own random one: the capture's is a fresh guid of retail's.
    const auto item_id = VehicleMint::guid([this] { return sink_.random_instance_id(); });
    if (!item_id) {
        refuse(client_key, who, what, kGeneralError, "The caravan could not be launched.", "the server could not mint a guid for the deploy item");
        return true;
    }
    ICaravanMasterSink::DeployItem item;
    item.record = kDeployItem;
    item.quantity = kDeployItemQuantity;
    item.quality = kDeployItemQuality;
    item.id = item_id->text;

    // One transaction: the fee, the item in the backpack and the vehicle's row from Stabled to WaitingDeploy. Memory takes the stored balance, the backpack and the vehicle's state inside
    // the sink, after the commit.
    auto launched = sink_.launch(client_key, vehicle.guid, kBasicCaravanLaunchFee, item);
    switch (launched.outcome) {
    case ICaravanMasterSink::Launched::Outcome::Done: break;
    case ICaravanMasterSink::Launched::Outcome::NoFunds:
        refuse(client_key, who, what, kInsufficientCurrencyLaunch, "You do not have enough copper.", "the stored purse cannot pay (AR001), though the purse in memory could: nothing is stored");
        return true;
    case ICaravanMasterSink::Launched::Outcome::Failed:
        refuse(client_key, who, what, kGeneralError, "The caravan could not be launched.", "the launch could not be stored (the server's log says why): nothing is stored, nothing is taken");
        return true;
    }

    // Stored. Retail's order (L122-123, A198-199): the fee, in the Money tier and in COPPER; the Add of the deploy item with its toast; the ring around the node; the pawn's OwnerInfo, ONE block
    // -- the Storage button's lists emptied, h72 without the vehicle, and the wallet's field the sink adds --; the container's destroy; CaravanLaunchNode := the vehicle's node. (The tab
    // components' bReadOnly 1 are the warehouse's own answer to the 440 the client sends with the 700.)
    const auto cost = VendorCodec::currency_callout_parameters(kMoneyTier, -static_cast<int64_t>(kBasicCaravanLaunchFee));
    if (!sink_.controller_rpc(client_key, VendorCodec::kClientShowCurrencyCallout, cost))
        spdlog::warn("[CaravanMaster] The fee ({} copper, 266) could not be sent to {}", kBasicCaravanLaunchFee, client_key);
    if (!sink_.item_added(client_key, launched.before, launched.after))
        spdlog::warn("[CaravanMaster] The deploy item's Add (236) could not be sent to {}; the backpack goes out again on its next heartbeat", client_key);
    const BunchWriter no_parameters;
    if (!sink_.controller_rpc(client_key, StabledVehicleCodec::kClientSpawnDeployRadiusActor, no_parameters))
        spdlog::warn("[CaravanMaster] The deploy ring (287) could not be sent to {}", client_key);

    // The cache, rebuilt without the launched vehicle: the caravans still in the stable at this node that have a container on this connection.
    auto made = containers_.find(client_key);
    std::vector<OwnerInfoCodec::StabledContainer> remaining;
    if (made != containers_.end())
        for (const auto& other : stabled_at(*held, node)) {
            if (other.guid == vehicle.guid) continue;
            const auto guid = CharacterGuidCodec::parse(other.guid);
            const auto container = made->second.by_vehicle.find(other.guid);
            if (guid && container != made->second.by_vehicle.end()) remaining.push_back({*guid, container->second});
        }
    if (!sink_.owner_info_block_with_wallet(client_key, launch_properties(node, remaining)))
        spdlog::warn("[CaravanMaster] OwnerInfo's lists, cache and wallet could not be sent to {} after the launch", client_key);

    // The vehicle's container is destroyed on the client under the whole NetGUID it was created with; its id goes back to the connection's block when the destroy went out.
    std::string destroyed = "it had no container on this connection";
    if (made != containers_.end())
        if (const auto own = made->second.by_vehicle.find(vehicle.guid); own != made->second.by_vehicle.end()) {
            const FIntrepidNetworkGUID container = own->second;
            made->second.by_vehicle.erase(own);
            if (sink_.destroy_container(client_key, container)) {
                made->second.freed.push_back(container.ObjectId);
                destroyed = fmt::format("its container {:#x} is destroyed and its id given back", container.ObjectId);
            } else {
                spdlog::warn("[CaravanMaster] The container {:#x} of the launched caravan {} could not be destroyed on {}'s pawn; its id is not given back", container.ObjectId, vehicle.guid, client_key);
                destroyed = fmt::format("its container {:#x} could not be destroyed", container.ObjectId);
            }
        }

    if (!sink_.launch_node(client_key, node))
        spdlog::warn("[CaravanMaster] CaravanLaunchNode {:#x} could not be sent to {}", node, client_key);
    const auto left = sink_.copper(client_key);
    spdlog::info("[CaravanMaster] {} launches a Caravan_Basic (vehicle {}) at node {:#x} for {} copper (700): the deploy item {} is in the backpack and the vehicle waits to be placed (WaitingDeploy), {} copper left; "
                 "the 266, the 236, the 287, OwnerInfo (h69, h70, h72 and the wallet), the container's destroy and CaravanLaunchNode are sent, {}",
                 who, vehicle.guid, node, kBasicCaravanLaunchFee, item.id, left ? std::to_string(*left) : std::string("an unknown number of"), destroyed);
    return true;
}

bool CaravanMaster::install(const std::string& client_key, const StabledVehicleCodec::Install& request) {
    const std::string vehicle_id = GuidHex::format(request.vehicle);
    const std::string item_id = GuidHex::format(request.item);
    // The 695 names the vehicle and no type, so it is this component's only for a vehicle that is one of the character's caravans; a ship's, or any vehicle the list does not hold, is the
    // boats lane's. A list that was not read this session answers nothing either.
    const auto held = sink_.vehicles(client_key);
    if (!held) return false;
    const StabledVehicle* vehicle = nullptr;
    for (const auto& candidate : *held) {
        if (candidate.type == StabledVehicle::kCaravan && candidate.guid == vehicle_id) {
            vehicle = &candidate;
            break;
        }
    }
    if (!vehicle) return false;

    // Every exit path once claimed as a caravan MUST answer with 217 so VehicleDetails' BusyOverlay clears (protocol-ref / protocol-ref).
    struct InstallReply {
        ICaravanMasterSink& sink;
        const std::string& client_key;
        StabledVehicleCodec::Guid vehicle{};
        bool installed = false;
        uint16_t width = 0;
        uint16_t height = 0;
        ~InstallReply() {
            const auto params = installed ? StabledVehicleCodec::install_response(vehicle, true, width, height)
                                          : StabledVehicleCodec::caravan_install_refusal(vehicle);
            if (!sink.controller_rpc(client_key, StabledVehicleCodec::kClientReceiveCaravanComponentInstallationResponse, params))
                spdlog::warn("[CaravanMaster] The install response (217, bSuccess={}) could not be sent to {}", installed, client_key);
        }
    } reply{sink_, client_key, request.vehicle};

    const auto owner = sink_.player(client_key);
    if (!owner) {
        spdlog::info("[CaravanMaster] {} installs item {} on caravan {} in slot {} (695) and plays no character; refused", client_key, item_id, vehicle_id,
                     static_cast<unsigned>(request.slot));
        return true;
    }
    const std::string& who = owner->name;
    const auto candidate = sink_.inspect_install_item(client_key, item_id);
    const std::string part_label = candidate && !candidate->display_name.empty() ? candidate->display_name : item_id;
    const std::string what = fmt::format("installs {} on caravan {} in slot {} (695)", part_label, vehicle_id, static_cast<unsigned>(request.slot));

    const auto window = windows_.find(client_key);
    if (window == windows_.end() || vehicle->state != StabledVehicle::kStabled || vehicle->stabled_node != window->second) {
        refuse(client_key, who, what, kLaunchingAtWrongNode, "That caravan is not stabled here.",
               window == windows_.end() ? "no Caravan window is open on this connection"
                                        : fmt::format("caravan state is {} at node {:#x}, window is at {:#x}", static_cast<unsigned>(vehicle->state), vehicle->stabled_node,
                                                      window->second));
        return true;
    }
    if (!is_caravan_equip_slot(request.slot)) {
        refuse(client_key, who, what, kGeneralError, "That slot does not fit this caravan.", "slot is outside 42..52");
        return true;
    }
    if (!candidate) {
        refuse(client_key, who, what, kGeneralError, "Select a caravan component in your backpack.", "item not found in backpack");
        return true;
    }
    if (candidate->offered_in_trade) {
        refuse(client_key, who, what, kGeneralError, "That item is currently offered in a trade.", "the part is locked in an active trade offer");
        return true;
    }
    if (candidate->item.quantity != 1 ||
        std::none_of(candidate->equip_slots.begin(), candidate->equip_slots.end(), is_caravan_equip_slot) ||
        std::find(candidate->equip_slots.begin(), candidate->equip_slots.end(), request.slot) == candidate->equip_slots.end()) {
        refuse(client_key, who, what, kGeneralError, "That component does not fit that slot.", "item equip_slots do not include the requested caravan slot");
        return true;
    }

    aoc::items::ItemInstance installed_item = candidate->item;
    if (!installed_item.creation) installed_item.creation = aoc::items::ItemCreationState{BasicCaravan::kPartQuality, 0, sink_.now_ticks()};

    // Replace any prior non-base component in this slot (destroying it, per Modal_ConfirmComponentReplacement_Messaging) while preserving base parts.
    std::vector<StabledPart> staged_parts;
    staged_parts.reserve(vehicle->parts.size() + 1);
    size_t replaced_count = 0;
    for (const auto& existing : vehicle->parts) {
        if (!existing.base && existing.slot == request.slot) {
            ++replaced_count;
            continue;
        }
        staged_parts.push_back(existing);
    }
    staged_parts.push_back(StabledPart{request.slot, false, installed_item});

    const uint32_t max_utility = unlocked_utility_slots(sink_, staged_parts);
    constexpr uint8_t kFirstUtilitySlot = static_cast<uint8_t>(aoc::protocol::emit::CaravanSlot::Utility_1);
    for (const auto& part : staged_parts) {
        if (!part.base && part.slot >= kFirstUtilitySlot) {
            const uint32_t utility_index = static_cast<uint32_t>(part.slot - kFirstUtilitySlot);
            if (utility_index >= max_utility) {
                refuse(client_key, who, what, kGeneralError,
                       request.slot >= kFirstUtilitySlot ? "That utility slot is locked by your caravan's armor."
                                                         : "That armor does not unlock enough utility slots for your installed utility parts.",
                       fmt::format("utility slot {} requires > {} unlocked slots, armor unlocks {}", static_cast<unsigned>(part.slot), utility_index, max_utility));
                return true;
            }
        }
    }

    const auto [new_width, new_height] = caravan_crate_dimensions(
        vehicle->template_id, staged_parts,
        [this](uint64_t part_item_id, uint32_t quality, uint64_t stat_id) { return sink_.part_stat(part_item_id, quality, stat_id); });
    if (new_width == 0 || new_height == 0) {
        refuse(client_key, who, what, kGeneralError, "The component could not be installed.", "unknown caravan template dimensions");
        return true;
    }
    CrateStore resized = vehicle->crates;
    if (!resize_crate_store(resized, new_width, new_height)) {
        refuse(client_key, who, what, kStorageNotEmpty, "Empty the caravan's crate storage before installing a smaller part.",
               fmt::format("crate store holds cargo past new capacity {} x {}", new_width, new_height));
        return true;
    }

    const uint16_t old_width = vehicle->crates.width;
    const uint16_t old_height = vehicle->crates.height;
    const auto committed = sink_.install_part(client_key, vehicle->guid, staged_parts, new_width, new_height, installed_item.id);
    if (!committed.done) {
        refuse(client_key, who, what, kGeneralError, "The component could not be installed.", "the backpack removal and part rows could not be stored");
        return true;
    }

    reply.installed = true;
    reply.width = new_width;
    reply.height = new_height;

    if (!sink_.item_removed(client_key, committed.before, committed.after))
        spdlog::warn("[CaravanMaster] The installed component's Remove (236) could not be sent to {}; the backpack goes out again on its next heartbeat", who);

    if (new_width != old_width || new_height != old_height) {
        if (const auto held_containers = containers_.find(client_key); held_containers != containers_.end()) {
            if (const auto own_container = held_containers->second.by_vehicle.find(vehicle->guid); own_container != held_containers->second.by_vehicle.end()) {
                try {
                    const BunchWriter payload = CaravanCargoCodec::storage_payload(own_container->second, resized);
                    if (!sink_.pawn_rpc(client_key, CaravanCargoCodec::kPawnClientReceiveStoragePayload, payload))
                        spdlog::warn("[CaravanMaster] Resized crate store ({} x {}) of caravan {} could not be sent to {}", new_width, new_height, vehicle->guid, who);
                } catch (const std::exception& error) {
                    spdlog::warn("[CaravanMaster] Resized crate store of caravan {} could not be encoded for {}: {}", vehicle->guid, who, error.what());
                }
            }
        }
    }

    // Refresh the window's vehicle list (235) before ~InstallReply() sends 217, matching boats.inl's install order (#1045) so VehicleDetails shows the new CaravanComponents when BusyOverlay clears.
    if (const auto updated = sink_.vehicles(client_key)) {
        try {
            const BunchWriter list = vehicle_list(kept_at(*updated, window->second), any_active(*updated));
            if (!sink_.controller_rpc(client_key, StabledVehicleCodec::kClientReceiveStabledVehiclesFromFetch, list))
                spdlog::warn("[CaravanMaster] Refreshed caravan list (235) at node {:#x} could not be sent to {} after installing component", window->second, who);
        } catch (const std::exception& error) {
            spdlog::warn("[CaravanMaster] Refreshed caravan list (235) at node {:#x} could not be encoded for {} after installing component: {}", window->second, who, error.what());
        }
    }

    spdlog::info("[CaravanMaster] {} {}: stored in one transaction{}, crate grid {} x {} -> {} x {}; 236, 235 and 217 (bSuccess true) sent", who, what,
                 replaced_count ? " (replacing prior installed component)" : "", old_width, old_height, new_width, new_height);
    return true;
}

void CaravanMaster::reset(const std::string& client_key) {
    const auto owner = sink_.player(client_key);
    if (!owner) {
        spdlog::info("[CaravanMaster] {} resets its caravans (AR_ResetCaravans) and plays no character; ignored", client_key);
        return;
    }
    const std::string& who = owner->name;
    const std::string what = "resets its caravans (AR_ResetCaravans)";
    const auto held = sink_.vehicles(client_key);
    if (!held) {
        refuse(client_key, who, what, kGeneralError, "Your caravans could not be read.", "the stored vehicles were not read this session");
        return;
    }
    // The vehicles it deletes: the character's own caravans that are in the world or about to be -- Active, or WaitingDeploy (waiting for their item, or placed with a construction pile
    // standing). The dialogue says "any active vehicles or vehicles in the deploying state"; the Stabled ones are not touched, and neither is a ship (the boats lane's).
    std::vector<std::string> guids;
    for (const auto& vehicle : *held)
        if (vehicle.type == StabledVehicle::kCaravan && (vehicle.state == StabledVehicle::kActive || vehicle.state == StabledVehicle::kWaitingDeploy)) guids.push_back(vehicle.guid);
    if (guids.empty()) {
        spdlog::info("[CaravanMaster] {} {}: none of its {} vehicle(s) is active or deploying; nothing changes", who, what, held->size());
        return;
    }

    // One transaction: the rows -- the parts and the crates in the stores go with them -- and the deploy items out of the backpack. Memory lets go of the vehicles inside the sink, after the commit.
    const auto done = sink_.reset_vehicles(client_key, guids);
    if (!done.done) {
        refuse(client_key, who, what, kGeneralError, "Your caravans could not be deleted.", "the transaction failed (the server's log says why): nothing is deleted, nothing is taken");
        return;
    }
    if (done.deleted.empty()) {
        spdlog::info("[CaravanMaster] {} {}: the {} vehicle(s) it named were gone from the database already; nothing changes", who, what, guids.size());
        return;
    }

    // Deleted. The world follows the commit, vehicle by vehicle: the wagon of an Active one is taken down -- its owner's client told the 370, OwnerInfo's active storage zeroed and the container's
    // destroy, in retail's order -- and whatever stands for a vehicle in the deploy component (a construction pile, a placement preview) is dropped, whichever state it was deleted in: a pile whose
    // birth is being retried is the vehicle's too.
    size_t wagons = 0, piles = 0, waited = 0;
    std::string names;
    for (const auto& vehicle : done.deleted) {
        names += (names.empty() ? "" : ", ") + vehicle.guid;
        if (vehicle.state == StabledVehicle::kActive && sink_.take_down_wagon(vehicle.guid, owner->guid)) ++wagons;
        if (sink_.drop_deployable(vehicle.guid)) ++piles;
        if (vehicle.awaits_placement()) ++waited;
    }
    // The deploy items' 236 Remove, and the controller's CaravanLaunchNode: a vehicle that waited for its item may have been the one the node names, so the node is brought to what the vehicles
    // left say -- the node of another that waits (none after a reset: every waiting one is gone, and so the node is 0) -- as a placement brings it.
    if (done.item_removed && !sink_.item_removed(client_key, done.before, done.after))
        spdlog::warn("[CaravanMaster] The deploy item's Remove (236) could not be sent to {}; the backpack goes out again on its next heartbeat", who);
    std::optional<uint64_t> node;
    if (waited > 0) {
        const auto remaining = sink_.vehicles(client_key);
        node = remaining ? launch_node_of(*remaining) : 0;
        if (!sink_.launch_node(client_key, *node))
            spdlog::warn("[CaravanMaster] CaravanLaunchNode {:#x} could not be sent to {}", *node, who);
    }
    spdlog::info("[CaravanMaster] {} {}: {} vehicle(s) deleted for good, their rows, parts and crates in one transaction ({}); {} wagon(s) taken down, {} construction pile(s) or preview(s) dropped; "
                 "{} had waited for their deploy item: {}{}; the Stabled ones were not touched",
                 who, what, done.deleted.size(), names, wagons, piles, waited,
                 !waited ? "no item to take" : done.item_removed ? "taken out of the backpack in the same transaction (236)" : "none was in the backpack to take",
                 node ? fmt::format(", CaravanLaunchNode is now {:#x}", *node) : std::string());
}

std::optional<CaravanMaster::Reserved> CaravanMaster::reserve_container(const std::string& client_key) {
    auto& held = containers_[client_key];
    // A fresh id while the block has one; when every id of it has been spent, the oldest one a launch gave back (its container was destroyed on the client).
    const bool fresh = held.minted < kContainerSlots;
    if (!fresh && held.freed.empty()) {
        spdlog::warn("[CaravanMaster] {} holds {} containers already: the block of {} ids has no more to give", client_key, held.minted, 2 * kContainerSlots);
        return std::nullopt;
    }
    const auto block = sink_.allocate_block(block_key(client_key));
    if (!block.is_valid()) {
        spdlog::warn("[CaravanMaster] The server has no NetGUID block to give the containers of {}", client_key);
        return std::nullopt;
    }
    held.block = true;
    // An even id of the connection's own block: dynamic objects are even (protocol/net_guid_allocator.h), and the block is not the warehouse's shared pool of 64.
    return Reserved{FIntrepidNetworkGUID{fresh ? block.base + 2 * static_cast<uint64_t>(held.minted) : held.freed.front(), 0, 0}, fresh};
}

bool CaravanMaster::create_reserved(const std::string& client_key, const ICaravanMasterSink::Owner& owner, const StabledVehicle& vehicle, const Reserved& reserved) {
    auto& held = containers_[client_key];
    if (!sink_.create_container(client_key, reserved.container, owner.guid)) {
        spdlog::warn("[CaravanMaster] The container {:#x} of the caravan {} could not be created on {}'s pawn", reserved.container.ObjectId, vehicle.guid, client_key);
        return false;
    }
    if (reserved.fresh) ++held.minted;
    else held.freed.pop_front();
    held.by_vehicle.emplace(vehicle.guid, reserved.container);
    return true;
}

std::optional<FIntrepidNetworkGUID> CaravanMaster::container_of(const std::string& client_key, const ICaravanMasterSink::Owner& owner, const StabledVehicle& vehicle) {
    auto& held = containers_[client_key];
    if (const auto found = held.by_vehicle.find(vehicle.guid); found != held.by_vehicle.end()) return found->second;
    const auto reserved = reserve_container(client_key);
    if (!reserved || !create_reserved(client_key, owner, vehicle, *reserved)) return std::nullopt;
    return reserved->container;
}

std::optional<FIntrepidNetworkGUID> CaravanMaster::turned_in(const std::string& client_key, const StabledVehicle& vehicle, uint64_t node, const std::optional<FIntrepidNetworkGUID>& wagon_container, bool clear_active) {
    const auto owner = sink_.player(client_key);
    const auto guid = CharacterGuidCodec::parse(vehicle.guid);
    if (!owner || !guid) {
        spdlog::warn("[CaravanMaster] The turned-in caravan {} cannot be told to {}: the connection plays no character, or the vehicle's guid is no FGuid", vehicle.guid, client_key);
        return std::nullopt;
    }
    auto& held = containers_[client_key];
    // The vehicle's container: the one this connection holds for it, else the next id of the connection's block -- reserved now, sent after the OwnerInfo that names it, as the capture has it (pkt830).
    std::optional<FIntrepidNetworkGUID> container;
    std::optional<Reserved> reserved;
    if (const auto found = held.by_vehicle.find(vehicle.guid); found != held.by_vehicle.end()) {
        container = found->second;
    } else if ((reserved = reserve_container(client_key))) {
        container = reserved->container;
    }
    // OwnerInfo: the node's container map -- every caravan of the character's that is in the stable at the node and has a container on this connection, this vehicle's among them -- and, when the wagon's own container
    // was the active storage, that cleared. Both in the one stream, as the capture's 737 bits are.
    if (container) {
        std::vector<OwnerInfoCodec::StabledContainer> entries;
        if (const auto vehicles = sink_.vehicles(client_key))
            for (const auto& other : *vehicles) {
                if (!stabled_at(other, node)) continue;
                const auto other_guid = CharacterGuidCodec::parse(other.guid);
                if (!other_guid) continue;
                if (other.guid == vehicle.guid) entries.push_back({*other_guid, *container});
                else if (const auto has = held.by_vehicle.find(other.guid); has != held.by_vehicle.end()) entries.push_back({*other_guid, has->second});
            }
        if (std::none_of(entries.begin(), entries.end(), [&](const OwnerInfoCodec::StabledContainer& entry) { return entry.vehicle == *guid; })) entries.push_back({*guid, *container});
        if (!sink_.owner_info_block(client_key, CaravanTurnInCodec::owner_info_properties(node, entries, clear_active)))
            spdlog::warn("[CaravanMaster] OwnerInfo's container map of node {:#x} could not be sent to {} after a turn-in", node, client_key);
    }
    // The NEW container, created after the block that names it.
    if (reserved && !create_reserved(client_key, *owner, vehicle, *reserved)) container.reset();
    // The wagon's own container is destroyed under the whole NetGUID it was created with.
    if (wagon_container && !sink_.destroy_container(client_key, *wagon_container))
        spdlog::warn("[CaravanMaster] The wagon's container {:#x} could not be destroyed on {}'s pawn after a turn-in", wagon_container->ObjectId, client_key);
    return container;
}

void CaravanMaster::evict_stabled_container(const std::string& client_key, const std::string& vehicle_guid) {
    auto made = containers_.find(client_key);
    if (made != containers_.end()) {
        if (const auto own = made->second.by_vehicle.find(vehicle_guid); own != made->second.by_vehicle.end()) {
            const FIntrepidNetworkGUID container = own->second;
            made->second.by_vehicle.erase(own);
            if (sink_.destroy_container(client_key, container))
                made->second.freed.push_back(container.ObjectId);
            else
                spdlog::warn("[CaravanMaster] The container {:#x} of summoned caravan {} could not be destroyed on {}'s pawn; its id is not given back", container.ObjectId,
                             vehicle_guid, client_key);
        }
    }
    const auto window = windows_.find(client_key);
    if (window == windows_.end()) return;
    const uint64_t node = window->second;
    std::vector<OwnerInfoCodec::StabledContainer> remaining;
    if (made != containers_.end()) {
        if (const auto held = sink_.vehicles(client_key)) {
            for (const auto& other : stabled_at(*held, node)) {
                if (other.guid == vehicle_guid) continue;
                const auto guid = CharacterGuidCodec::parse(other.guid);
                const auto container = made->second.by_vehicle.find(other.guid);
                if (guid && container != made->second.by_vehicle.end()) remaining.push_back({*guid, container->second});
            }
        }
    }
    if (!sink_.owner_info_block(client_key, OwnerInfoCodec::stabled_cache_properties(node, remaining)))
        spdlog::warn("[CaravanMaster] OwnerInfo h72 of node {:#x} could not be refreshed for {} after summoning {}", node, client_key, vehicle_guid);
}

bool CaravanMaster::storage_requested(const std::string& client_key, const FIntrepidNetworkGUID& storage) {
    const auto held = containers_.find(client_key);
    if (held == containers_.end()) return false;
    for (const auto& [guid, container] : held->second.by_vehicle) {
        if (container.ObjectId != storage.ObjectId || container.ServerId != storage.ServerId || container.Randomizer != storage.Randomizer) continue;
        // The vehicle's crate store as the character's list holds it -- the template's grid and the crate in each slot that has one --, or a Basic caravan's empty grid, 3 x 1, for a vehicle the list does not
        // hold (the list was not read: nothing is stored to show) or one with no grid.
        CrateStore store = empty_crate_store(BasicCaravan::kRecord);
        if (const auto vehicles = sink_.vehicles(client_key))
            for (const auto& vehicle : *vehicles)
                if (vehicle.guid == guid && vehicle.crates.capacity()) store = vehicle.crates;
        BunchWriter payload;
        try {
            payload = CaravanCargoCodec::storage_payload(container, store);
        } catch (const std::exception& error) {
            spdlog::warn("[CaravanMaster] The crate store of the caravan {} cannot be written for {}: {}", guid, client_key, error.what());
            return true;
        }
        if (!sink_.pawn_rpc(client_key, CaravanCargoCodec::kPawnClientReceiveStoragePayload, payload))
            spdlog::warn("[CaravanMaster] The crate store of the caravan {} could not be sent to {}", guid, client_key);
        else
            spdlog::info("[CaravanMaster] {} asks for the crate store of the caravan {} (177, container {:#x}): its {} of {} slots held are sent (108)", client_key, guid, container.ObjectId,
                         store.held(), store.capacity());
        return true;
    }
    return false;
}

std::optional<CaravanMaster::StabledContainer> CaravanMaster::container_named(const std::string& client_key, const FIntrepidNetworkGUID& storage) const {
    const auto held = containers_.find(client_key);
    if (held == containers_.end()) return std::nullopt;
    for (const auto& [guid, container] : held->second.by_vehicle) {
        if (container.ObjectId != storage.ObjectId || container.ServerId != storage.ServerId || container.Randomizer != storage.Randomizer) continue;
        const auto window = windows_.find(client_key);
        return StabledContainer{guid, window == windows_.end() ? std::nullopt : std::optional<uint64_t>(window->second)};
    }
    return std::nullopt;
}

bool CaravanMaster::close_window(const std::string& client_key) {
    const auto window = windows_.find(client_key);
    if (window == windows_.end()) return false;
    spdlog::info("[CaravanMaster] {} closes the Caravan window of node {:#x} (438)", client_key, window->second);
    windows_.erase(window);
    return true;
}

void CaravanMaster::forget(const std::string& client_key) {
    windows_.erase(client_key);
    const auto held = containers_.find(client_key);
    if (held == containers_.end()) return;
    if (held->second.block) sink_.release_block(block_key(client_key));
    containers_.erase(held);
}

std::optional<uint64_t> CaravanMaster::window_node(const std::string& client_key) const {
    const auto window = windows_.find(client_key);
    if (window == windows_.end()) return std::nullopt;
    return window->second;
}

}  // namespace aoc::net
