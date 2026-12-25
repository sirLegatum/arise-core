// Out-of-line GameServer members split from caravan_master.inl (#35 phase B).
#include "net/game_server/game_server.h"   // first: winsock order on Windows

// Included inside GameServer (game_server.h), after caravans.inl.
//
// The Caravan Master's window, what is bought at it and what is launched from it (docs/caravans.md, M7.4 slices 1 to 3 "as built"): what the server alone can answer for
// CaravanMaster (src/features/caravans/net/caravan_master.h, reached through CaravanMasterRelay in game_server.h) -- the dialogue's FTE_Caravan_Management (dialogue.inl,
// the `Do::Close` chain after the Storage Clerk's), the controller's 510, 752 and 700 and the pawn's 157, which the window sends, the warehouse's offer for its Storage button, and,
// for a purchase, the character's stored vehicles and wallet, the transaction that takes the copper, the callout and the wallet block, and the sends on the pawn (a vehicle's
// container, OwnerInfo's cache of them, the container's contents) and, for a launch, the backpack's room, the transaction of the fee, the item and the vehicle's state, the 236, the
// OwnerInfo block that carries the wallet, the container's destroy and the controller's CaravanLaunchNode. The 438 that closes the window is dispatched where the wagon's is
// (game_server.h: the wagon's `close_cargo` first, this window's second), the 440 that closes the Storage button's with it is the warehouse's (warehouse.inl), the 177 for a vehicle's
// container where the wagon's is (game_server_inventory.inl). The decisions are the component's; this file is the node, the character, the connection and the dispatch.
//
// Runtime access holds client_mu_: the hook runs inside the dialogue's 834 and the entries inside the RPC dispatch.

/// The window of `node` offered to the connection's warehouse session (WarehouseService::offer): the Storage button's messages are the Storage Clerk's, and its
/// service answers a 1012 only for a node a window was offered for. With the clerk's own rule for a client that starts again (`warehouse_action_response`,
/// warehouse.inl): a connection that holds no component of an older session forgets that session first. False when the node has no warehouse definition, the
/// warehouse service cannot be built or the connection is gone: the window then opens without Storage.
bool GameServer::caravan_master_offer_storage(const std::string& key, uint64_t node) {
    auto* service = warehouse();
    auto* cs = clients_.find(key);
    if (!service || !cs) return false;
    if (cs->warehouse_creations == 0) service->forget(key);  // a new handshake's client holds no component of an older session
    return service->offer(key, static_cast<int64_t>(node), cs->dialogue.active ? cs->dialogue.active->npc : 0);
}


/// The Caravan Master's "I'd like to manage my caravans." -- FTE_Caravan_Management (dialogue.inl, `case Do::Close`, after the Storage Clerk's): the window opens at
/// the node the NPC belongs to (283), and the caller closes the dialogue after it, in retail's order (L__Purchase_Caravan pkt132: the 283, then the close). False
/// when it is another response, or the window could not open (the NPC belongs to no node this server knows): the dialogue then closes as it does for every action it
/// does not do. The same signature as the clerk's and the harbours' hooks (docs/caravans-master.md F.5): the first that says true wins.
bool GameServer::caravan_master_action_response(ClientState&, const std::string& key, const std::string& who, uint64_t response, uint64_t node) {
    if (response != aoc::net::CaravanMaster::kManagementResponse) return false;
    if (caravan_master_.open_window(key, node)) return true;
    spdlog::info("[CaravanMaster] {}'s \"I'd like to manage my caravans.\" opens no window; the dialogue closes as for an action not done", who);
    return false;
}


/// The controller RPCs of the Caravan Master's window that CaravanMaster answers: the 510, the 752 and the 700 of the Caravan type, and the 695 for one of the character's caravans (the 438 is the wagon's `close_cargo` first, then
/// this window's, game_server.h). Named and shaped like the boats lane's `handles_boat_controller_rpc` (boats.inl on origin/fishing-and-harbours), so that its
/// handler can sit beside this one.
bool GameServer::handles_caravan_master_controller_rpc(uint32_t field) {
    return field == aoc::protocol::emit::StabledVehicleWindowCodec::kServerFetchStabledVehiclesAtNode ||
           field == aoc::protocol::emit::StabledVehicleCodec::kServerPurchaseStabledVehicle ||
           field == aoc::protocol::emit::StabledVehicleCodec::kServerLaunchStabledVehicle ||
           field == aoc::protocol::emit::CaravanDeployCodec::kServerFetchStabledVehiclesByTypeWithRange ||
           field == aoc::protocol::emit::CaravanDeployCodec::kServerSummonEmptyStabledVehicle ||
           field == aoc::protocol::emit::StabledVehicleCodec::kServerInstallStabledVehicleComponent;
}


/// A 510 for the Caravans at a node (docs/caravans-master.md A.2 row 11), a 752 that buys one (A.3 row 1), a 700 that launches one (A.4 row 1) or a 695 that installs a component on one (refused with the 217, A.9). TRUE when the request was this
/// component's -- answered, refused, or ignored with a line in the log, for a node no window was opened for -- and FALSE when it was not: one of another type (the Boat's is the boats
/// lane's) or one that does not read to its last bit. The dispatch then leaves it to the handlers after it and, in the end, to the log of the RPCs nothing answers: this answers only the
/// Caravan type (docs/caravans-master.md F.1, the router rule). The 752 is the 510's twin, `[1][i64][1][u2 type]`, and is captured in both sessions at exactly 68 bits; the 700 is
/// `[1][the vehicle's FGuid][1][u2 type]`, captured in both at exactly 132: any other length is read as no request at all (the lifted readers would take a longer payload and ignore its end).
/// The 695 is the exception: its layout is INFERRED, so there is no captured length to hold it to and `read_install` ignores a tail (no last-bit check); it is this component's when it reads and names one of
/// the character's caravans.
bool GameServer::handle_caravan_master_controller_rpc(uint32_t field, const std::string& client_key, const uint8_t* data, size_t data_len, size_t pos, uint64_t payload_bits) {
    using aoc::protocol::emit::CaravanDeployCodec;
    using aoc::protocol::emit::StabledVehicleCodec;
    using aoc::protocol::emit::StabledVehicleWindowCodec;
    if (field == CaravanDeployCodec::kServerFetchStabledVehiclesByTypeWithRange) {
        auto* cs = clients_.find(client_key);
        const auto request = CaravanDeployCodec::read_fetch_by_type_with_range(data, pos + static_cast<size_t>(payload_bits), pos);
        return cs && request && caravan_deploy_.fetch_for_summon(*cs, client_key, *request);
    }
    if (field == CaravanDeployCodec::kServerSummonEmptyStabledVehicle) {
        auto* cs = clients_.find(client_key);
        const auto vehicle = CaravanDeployCodec::read_summon_empty(data, pos + static_cast<size_t>(payload_bits), pos);
        return cs && vehicle && caravan_deploy_.summon_empty(*cs, client_key, *vehicle);
    }
    // The 695 (Install Component on the caravan's details panel, issue #90): refused with the 217 when the vehicle is one of the character's caravans; a ship's, or a 695 that does not read,
    // falls through to the boats lane (boats.inl), which keeps it as before. The layout is INFERRED (stabled_vehicle_codec.h), so the whole payload is handed to the reader.
    if (field == StabledVehicleCodec::kServerInstallStabledVehicleComponent) {
        const auto request = StabledVehicleCodec::read_install(data, pos + static_cast<size_t>(payload_bits), pos);
        return request && caravan_master_.install(client_key, *request);
    }
    if (field == StabledVehicleCodec::kServerPurchaseStabledVehicle) {
        if (payload_bits != StabledVehicleWindowCodec::kBits) return false;
        const auto request = StabledVehicleCodec::read_purchase(data, pos + static_cast<size_t>(payload_bits), pos);
        return request && caravan_master_.purchase(client_key, *request);
    }
    if (field == StabledVehicleCodec::kServerLaunchStabledVehicle) {
        if (payload_bits != aoc::net::CaravanMaster::kLaunchBits) return false;
        const auto request = StabledVehicleCodec::read_launch(data, pos + static_cast<size_t>(payload_bits), pos);
        return request && caravan_master_.launch(client_key, *request);
    }
    if (field != StabledVehicleWindowCodec::kServerFetchStabledVehiclesAtNode) return false;
    const auto fetch = StabledVehicleWindowCodec::read_fetch(data, data_len, pos, payload_bits);
    return fetch && caravan_master_.fetch_vehicles(client_key, *fetch);
}


/// The pawn's 157 ServerFetchStabledVehicleInventoriesAtNode (docs/caravans-master.md A.2 row 10, A.3 row 7): the Caravan window's own, answered with OwnerInfo's h72 naming the
/// container of each caravan stored at the node (A.3 row 8), or with nothing while none is. It names a node and no type, so it is this component's only while the connection's
/// Caravan window is open for that node; otherwise FALSE, and the dispatch leaves it to the next handler (the boats lane's, after the merge).
bool GameServer::handle_caravan_master_inventories_fetch(const std::string& client_key, const uint8_t* data, size_t pos, uint64_t payload_bits) {
    const auto node = aoc::protocol::emit::StabledVehicleCodec::read_fetch_inventories(data, pos + static_cast<size_t>(payload_bits), pos);
    return node && caravan_master_.fetch_inventories(client_key, *node);
}


// ---- what CaravanMaster asks of the server for a purchase (docs/caravans.md M7.4 slice 2) -----------------------------------------------------------------------------------
//
// Each is one of ICaravanMasterSink's methods, which CaravanMasterRelay (game_server.h) forwards here: the component decides, these read the character and send.

/// The character a connection plays, as a purchase needs it: its id, the four words of its CharacterGuid (the container's PlayerGuid) and its name. Nothing for a connection that
/// plays none, or whose character id is no FGuid (a legacy or test identity: a container cannot name an owner it has no guid for).
std::optional<aoc::net::ICaravanMasterSink::Owner> GameServer::caravan_master_player(const std::string& key) {
    const auto state = character_states_.snapshot(key);
    if (!state) return std::nullopt;
    const auto guid = aoc::protocol::emit::CharacterGuidCodec::parse(state->identity.id);
    if (!guid) return std::nullopt;
    return aoc::net::ICaravanMasterSink::Owner{state->identity.id, *guid, state->identity.name};
}


/// The character's stabled vehicles as `CharacterPersistence::restore` read them at login (never per window); nothing when that read has not been made or failed.
std::optional<std::vector<aoc::net::StabledVehicle>> GameServer::caravan_master_vehicles(const std::string& key) {
    const auto state = character_states_.snapshot(key);
    if (!state || !stored_.vehicles_restored(state->identity.id)) return std::nullopt;
    return stored_.vehicles(state->identity.id);
}


/// The copper the character holds, the Copper entry of the wallet `restore()` read and every committed change since adopted; nothing when the stored wallet was not read this
/// session: a purchase priced against a purse that failed to load would be priced against nothing.
std::optional<uint64_t> GameServer::caravan_master_copper(const std::string& key) {
    const auto state = character_states_.snapshot(key);
    if (!state || !stored_.wallet_restored(state->identity.id)) return std::nullopt;
    return stored_.copper(state->identity.id);
}


/// How many caravans one character may have stabled at one node: AOC_STABLED_CARAVANS_PER_NODE (src/config/dev_settings.h), 16 by default (the setting's ceiling). Retail's limit is not known.
uint32_t GameServer::caravan_master_vehicles_per_node() { return aoc::config::dev_settings::uint("AOC_STABLED_CARAVANS_PER_NODE"); }


/// The vehicle, its parts and the copper in ONE transaction (CharacterPersistence::purchase_vehicle, StabledVehicleStore::purchase): the character's wallet adopts the stored
/// balance and its list the vehicle only after the commit.
aoc::net::ICaravanMasterSink::Bought GameServer::caravan_master_purchase(const std::string& key, const aoc::net::StabledVehicle& vehicle, uint64_t price) {
    using Bought = aoc::net::ICaravanMasterSink::Bought;
    const auto state = character_states_.snapshot(key);
    if (!state) return Bought::Failed;
    switch (stored_.purchase_vehicle(state->identity.id, vehicle, copper_currency(), static_cast<int64_t>(price))) {
    case aoc::net::CharacterPersistence::VehicleSale::Done: return Bought::Done;
    case aoc::net::CharacterPersistence::VehicleSale::NoFunds: return Bought::NoFunds;
    case aoc::net::CharacterPersistence::VehicleSale::Failed: break;
    }
    return Bought::Failed;
}


/// OwnerInfo's Currencies, whatever the client does not hold yet -- after a purchase, the copper the commit stored (`replicate_wallet`, trading.inl).
bool GameServer::caravan_master_send_wallet(const std::string& key) {
    auto* cs = clients_.find(key);
    const auto state = character_states_.snapshot(key);
    return cs && state && replicate_wallet(*cs, cs->addr, key, *state);
}


/// A line in the middle of the screen: how a refusal is told, there being no known wire form for EStabledVehicleErrorType (trading.inl `send_trade_callout`).
bool GameServer::caravan_master_callout(const std::string& key, const std::string& text) {
    auto* cs = clients_.find(key);
    return cs && send_trade_callout(*cs, key, text);
}


/// One property stream for the pawn's OwnerInfo, on the pawn's channel: the h72 that names a window's containers (reliably, where retail's is not: as every OwnerInfo block here).
bool GameServer::caravan_master_owner_info_block(const std::string& key, const aoc::protocol::emit::BunchWriter& properties) {
    auto* cs = clients_.find(key);
    return cs && send_pawn_blocks(*cs, cs->addr, key, aoc::protocol::emit::OwnerInfoCodec::subobject_block(owner_info_guid(key), properties));
}


/// One reliable RPC on the character's own pawn: the 108 that carries a container's contents.
bool GameServer::caravan_master_pawn_rpc(const std::string& key, uint32_t field, const aoc::protocol::emit::BunchWriter& parameters) {
    auto* cs = clients_.find(key);
    return cs && send_pawn_rpc(*cs, cs->addr, key, field, parameters);
}


// ---- what CaravanMaster asks of the server for a launch (docs/caravans.md M7.4 slice 3) --------------------------------------------------------------------------------------------

/// Whether the character's backpack has a free slot for the deploy item, by the inventory the server holds (the repository's cache, attached at login: a statement-free look) and
/// the way EquipmentService::grant_item finds the cell -- the snapshot's own first free one (`handle_vendor_purchase` counts them the same way). False when it has none
/// and when the inventory cannot be read.
bool GameServer::caravan_master_backpack_has_room(const std::string& key) {
    const auto state = character_states_.snapshot(key);
    if (!state) return false;
    try {
        const auto inventory = inventory_repository().load(state->identity.id);
        if (!inventory) return false;
        try {
            inventory->first_free_backpack_slot();   // throws when the backpack is full
            return true;
        } catch (const std::invalid_argument&) {
            return false;
        }
    } catch (const std::exception& error) {
        spdlog::warn("[CaravanMaster] The backpack of {} could not be read: {}", key, error.what());
        return false;
    }
}


/// The character's inventory as the database holds it, for a vehicle transaction whose answer was LOST and that CharacterPersistence read again and found COMMITTED (a launch, a placement, a reset): the goods ran inside the
/// transaction and never returned the snapshot they would have, and the inventory's cache has been brought to the stored rows (`PostgresInventoryRepository::resync`), so what the carried items and the 236 follow is read
/// from it. `fallback` when it cannot be read.
aoc::items::InventorySnapshot GameServer::caravan_inventory_after_heal(const std::string& id, const aoc::items::InventorySnapshot& fallback) {
    try {
        if (auto stored = inventory_repository().load(id)) return std::move(*stored);
    } catch (const std::exception& error) {
        spdlog::warn("[Caravan] The inventory of {} could not be read after a transaction whose outcome was read again: {}", id, error.what());
    }
    return fallback;
}


/// The fee, the deploy item and the vehicle's state in ONE transaction (CharacterPersistence::launch_vehicle, StabledVehicleStore::set_state): the item is Caravan_Spawn_Item granted by
/// EquipmentService::grant_item under the instance id the component minted, which the vehicle's row names. The wallet adopts the stored balance and the vehicle's state follows inside
/// `launch_vehicle`, after the commit; the carried items follow here, the way every inventory change of an online character does (CharacterEquipmentSync) -- guarded on its own, as the
/// placement's follow-up is (`caravan_deploy_place`): a launch that committed is Done whatever the sync does, and never reported failed for it (the player would be told it failed while the
/// database says WaitingDeploy with the item in the backpack). `before` and `after` are what the 236 describes.
aoc::net::ICaravanMasterSink::Launched GameServer::caravan_master_launch(const std::string& key, const std::string& vehicle_guid, uint64_t price,
                                                             const aoc::net::ICaravanMasterSink::DeployItem& item) {
    using Outcome = aoc::net::ICaravanMasterSink::Launched::Outcome;
    using Result = aoc::net::CharacterPersistence::VehicleLaunch;
    aoc::net::ICaravanMasterSink::Launched out;
    const auto state = character_states_.snapshot(key);
    if (!state) return out;
    const std::string& id = state->identity.id;
    aoc::items::InventorySnapshot after;
    bool granted = false;   // the grant ran to its end: its snapshot is `after`
    try {
        auto before = inventory_repository().load(id);
        if (!before) {
            spdlog::warn("[CaravanMaster] {} has no stored inventory to take the deploy item; not launched", key);
            return out;
        }
        const auto launched = stored_.launch_vehicle(postgres_inventory(), id, vehicle_guid, copper_currency(), static_cast<int64_t>(price), item.id, [&] {
            postgres_inventory().with_reason({aoc::storage::pg::ItemReason::Caravan}, [&] {
                after = equipment_service().grant_item(id, state->identity.class_name, kBackpackStorage.capacity, item.record, item.quantity, std::nullopt,
                                                       [&item] { return item.id; }, fdatetime_now_ticks(), item.quality).inventory;
            });
            granted = true;
        });
        if (launched == Result::NoFunds) {
            out.outcome = Outcome::NoFunds;
            return out;
        }
        if (launched != Result::Done) return out;
        out.outcome = Outcome::Done;
        if (drop_log_.running()) drop_log_.record(aoc::drop_log::Kind::Caravan, id, "caravan_deploy_item", "", {{item.record, item.quantity, item.quality, -1}});
        // A launch whose answer was lost and that the database says committed (`launch_vehicle` read it again): the grant never returned its snapshot, so what the backpack holds now is read from the stored inventory.
        if (!granted) after = caravan_inventory_after_heal(id, *before);
        out.before = std::move(*before);
        out.after = after;
    } catch (const std::exception& error) {
        spdlog::warn("[CaravanMaster] The launch of vehicle {} for {} failed: {}", vehicle_guid, key, error.what());
        return aoc::net::ICaravanMasterSink::Launched();
    }
    // Committed. The carried items follow, and a failure of that follow-up never undoes the write: it is logged and the containers go out again with the next heartbeat.
    try {
        aoc::net::world_state::CharacterEquipmentSync{character_states_, &equipment_service()}.apply(id, after);
    } catch (const std::exception& error) {
        spdlog::error("[CaravanMaster] The equipment sync after the deploy item entered the backpack of {} failed: {}", key, error.what());
        if (auto* cs = clients_.find(key)) cs->equipment_restore_sent = false;
    }
    return out;
}


/// The 236 Add of what the launch granted, with its "Acquired" toast: the send a trader's purchase makes (`send_trade_storage_events`, trading.inl). When it cannot be described or sent,
/// the containers go out again on the next heartbeat, as after every other trade.
bool GameServer::caravan_master_item_added(const std::string& key, const aoc::items::InventorySnapshot& before, const aoc::items::InventorySnapshot& after) {
    auto* cs = clients_.find(key);
    const auto state = character_states_.snapshot(key);
    if (!cs || !state) return false;
    if (send_trade_storage_events(*cs, cs->addr, key, *state, before, after)) return true;
    cs->equipment_restore_sent = false;
    return false;
}


/// OwnerInfo's property stream with the wallet's field after it in the same block, when the client does not hold the character's copper yet (`replicate_wallet`, trading.inl, which
/// keeps the wallet's key chain): retail's launch sends h69, h70, h72 and the wallet as one block of 487 bits.
bool GameServer::caravan_master_owner_info_block_with_wallet(const std::string& key, const aoc::protocol::emit::BunchWriter& properties) {
    auto* cs = clients_.find(key);
    const auto state = character_states_.snapshot(key);
    return cs && state && replicate_wallet(*cs, cs->addr, key, *state, &properties);
}


/// A vehicle's container is destroyed on the pawn under the whole NetGUID it was created with.
bool GameServer::caravan_master_destroy_container(const std::string& key, const aoc::protocol::emit::FIntrepidNetworkGUID& container) {
    auto* cs = clients_.find(key);
    if (!cs) return false;
    try {
        return send_pawn_blocks(*cs, cs->addr, key, aoc::protocol::emit::ResourceStorageReplicationCodec::destroy_block(container));
    } catch (const std::exception& error) {
        spdlog::warn("[CaravanMaster] The destroy of the container {:#x} cannot be written for {}: {}", container.ObjectId, key, error.what());
        return false;
    }
}


/// A content block for the controller's own channel, reliably: CaravanLaunchNode's rep-layout block (retail's is unreliable, as its wallet's is; this server sends what changes state
/// reliably, a lost one leaving the placement's check without its node).
bool GameServer::caravan_master_controller_block(const std::string& key, const aoc::protocol::emit::BunchWriter& block) {
    auto* cs = clients_.find(key);
    return cs && send_reliable_blocks(*cs, cs->addr, key, kControllerChannel, block);
}


/// The controller's CaravanLaunchNode := `node`, reliably on the controller's own channel (the block above), and the node the connection's controller holds written down once it went out
/// (`CaravanViews::launch_node`): CaravanDeploy::use skips its own send when the cache is the node it needs, so a send the cache did not know of would refuse a placement that is in the radius. Left alone
/// when the send failed. The one writer of the cache outside CaravanDeploy (which writes its own through its sink): the boats' three senders (boats.inl) and the Caravan Master's sink method ask for it.
bool GameServer::send_launch_node(ClientState& cs, const std::string& key, uint64_t node) {
    if (!send_reliable_blocks(cs, cs.addr, key, kControllerChannel, aoc::protocol::emit::StabledVehicleCodec::launch_node_block(node))) return false;
    cs.caravan_views.launch_node = node;
    return true;
}


/// ICaravanMasterSink::launch_node: `send_launch_node` to the connection `key`; false when it is gone or the send did not go.
bool GameServer::caravan_master_launch_node(const std::string& key, uint64_t node) {
    auto* cs = clients_.find(key);
    return cs && send_launch_node(*cs, key, node);
}


// ---- what CaravanMaster asks of the server for a reset (docs/caravans.md M7.4 slice 5 part 1) -----------------------------------------------------------------------------------
//
// The dialogue's "Yes" to "I would like to delete any active or deploying vehicles" ends in AR_ResetCaravans (dialogue.inl, `Do::Send`: the greeting goes out first, then CaravanMaster::reset).
// The component chooses the vehicles; the transaction is here, the wagon's and the pile's share are the relay's forwards to CaravanService::take_down and CaravanDeploy::drop, and the deploy
// items' 236 is the placement's own (`caravan_deploy_item_removed`).

/// The character's vehicles `guids` deleted for good in ONE transaction (CharacterPersistence::reset_vehicles): their rows -- the parts and the crates in their stores go with them -- and the
/// deploy item of each one that waits for it and is in the backpack, taken out as the inventory save's goods (EquipmentService::take_stacks: every item in ONE save, so the items and the rows
/// commit together). A deploy item that is not in the backpack any more (moved or dropped: nothing refuses it) is left where it is, and its vehicle is deleted all the same. The vehicles
/// leave the character's list inside `reset_vehicles`, after the commit; the carried items follow here, guarded on its own as the launch's and the placement's follow-ups are.
aoc::net::ICaravanMasterSink::Reset GameServer::caravan_master_reset_vehicles(const std::string& key, const std::vector<std::string>& guids) {
    aoc::net::ICaravanMasterSink::Reset out;
    const auto state = character_states_.snapshot(key);
    if (!state) return out;
    const std::string& id = state->identity.id;
    aoc::items::InventorySnapshot after;
    bool taken_out = false;   // the removal ran to its end: its snapshot is `after`
    try {
        auto before = inventory_repository().load(id);
        // The items that are to leave the backpack: the deploy items of the named vehicles that wait for them, found in the backpack by their instance id.
        std::vector<aoc::items::InventorySession::StackTake> takes;
        if (before)
            for (const auto& vehicle : stored_.vehicles(id)) {
                if (vehicle.state != aoc::net::StabledVehicle::kWaitingDeploy || vehicle.deploy_item.empty() || std::find(guids.begin(), guids.end(), vehicle.guid) == guids.end()) continue;
                const auto cell = std::find_if(before->backpack.begin(), before->backpack.end(), [&](const auto& entry) { return entry.second.id == vehicle.deploy_item; });
                if (cell == before->backpack.end()) {
                    spdlog::info("[CaravanMaster] The deploy item {} of vehicle {} is not in {}'s backpack (moved or dropped): it is left where it is, and the vehicle is deleted all the same", vehicle.deploy_item,
                                 vehicle.guid, key);
                    continue;
                }
                takes.push_back({aoc::items::Container::backpack(), cell->first, cell->second.quantity, cell->second.id});
            }
        std::function<void()> goods;   // empty: no item to take, the rows are deleted alone
        if (!takes.empty())
            goods = [&] {
                const auto taken = postgres_inventory().with_reason({aoc::storage::pg::ItemReason::VehicleDeploy}, [&] {
                    return equipment_service().take_stacks(id, state->identity.class_name, kBackpackStorage.capacity, takes);
                });
                if (!taken) throw std::runtime_error("the deploy item(s) could not be taken out of the backpack");
                after = *taken;
                taken_out = true;
            };
        auto deleted = stored_.reset_vehicles(postgres_inventory(), id, guids, goods);
        if (!deleted) return out;
        out.done = true;
        out.deleted = std::move(*deleted);
        // A reset whose answer was lost and that the database says committed (`reset_vehicles` read it again): the removal never returned its snapshot, so what the backpack holds now is read from the stored inventory.
        if (!takes.empty() && !taken_out) after = caravan_inventory_after_heal(id, *before);
        if (!takes.empty()) {
            out.item_removed = true;
            out.before = std::move(*before);
            out.after = after;
        }
    } catch (const std::exception& error) {
        spdlog::warn("[CaravanMaster] The reset of the vehicles of {} failed: {}", key, error.what());
        return aoc::net::ICaravanMasterSink::Reset();
    }
    // Committed. The carried items follow the removal, and a failure of that follow-up never undoes the write: it is logged and the containers go out again with the next heartbeat.
    if (out.item_removed) {
        try {
            aoc::net::world_state::CharacterEquipmentSync{character_states_, &equipment_service()}.apply(id, after);
        } catch (const std::exception& error) {
            spdlog::error("[CaravanMaster] The equipment sync after the deploy item(s) left the backpack of {} failed: {}", key, error.what());
            if (auto* cs = clients_.find(key)) cs->equipment_restore_sent = false;
        }
    }
    return out;
}


// ---- component installation (695 -> 217) ---------------------------------------------------------------------------------------------------------

std::optional<double> GameServer::caravan_part_stat(uint64_t item_id, uint32_t quality, uint64_t stat_id) {
    try {
        const auto& definitions = design_catalogs().definitions;
        if (!definitions.all().contains(item_id)) return std::nullopt;
        const uint32_t effective_quality = quality > 0 ? quality : 1u;
        if (const auto value = definitions.stat_value(item_id, stat_id, effective_quality))
            return static_cast<double>(*value);
    } catch (const std::exception&) {
    }
    return std::nullopt;
}

std::optional<aoc::net::ICaravanMasterSink::InstallCandidate> GameServer::caravan_master_inspect_install_item(const std::string& key, const std::string& item_guid) {
    if (item_guid.empty()) return std::nullopt;
    const auto state = character_states_.snapshot(key);
    if (!state) return std::nullopt;
    try {
        const auto inventory = inventory_repository().load(state->identity.id);
        if (!inventory) return std::nullopt;
        for (const auto& [slot, item] : inventory->backpack) {
            if (!same_item_guid(item.id, item_guid)) continue;
            aoc::net::ICaravanMasterSink::InstallCandidate out;
            out.item = item;
            out.offered_in_trade = trade_service_.offered(key, item.id);
            out.display_name = item_display_name(item.variant.item_id);
            const auto& defs = design_catalogs().definitions.all();
            if (const auto def = defs.find(item.variant.item_id); def != defs.end()) out.equip_slots = def->second.equip_slots;
            return out;
        }
    } catch (const std::exception& error) {
        spdlog::warn("[CaravanMaster] Could not inspect caravan component {} for {}: {}", item_guid, key, error.what());
    }
    return std::nullopt;
}

aoc::net::ICaravanMasterSink::InstalledPart GameServer::caravan_master_install_part(const std::string& key, const std::string& vehicle_guid,
                                                                        const std::vector<aoc::net::StabledPart>& parts, uint16_t width, uint16_t height,
                                                                        const std::string& item_guid) {
    aoc::net::ICaravanMasterSink::InstalledPart out;
    if (item_guid.empty() || trade_service_.offered(key, item_guid)) return out;
    const auto state = character_states_.snapshot(key);
    if (!state) return out;
    const std::string& id = state->identity.id;
    aoc::items::InventorySnapshot after;
    bool removed = false;
    try {
        auto before = inventory_repository().load(id);
        if (!before) return out;
        std::string stored_item_id;
        for (const auto& [slot, item] : before->backpack) {
            if (same_item_guid(item.id, item_guid)) {
                stored_item_id = item.id;
                break;
            }
        }
        if (stored_item_id.empty()) return out;
        if (!stored_.install_vehicle_part(postgres_inventory(), id, vehicle_guid, parts, width, height, stored_item_id, [&] {
                postgres_inventory().with_reason({aoc::storage::pg::ItemReason::Caravan}, [&] {
                    after = equipment_service().remove_item(id, state->identity.class_name, kBackpackStorage.capacity, stored_item_id);
                });
                removed = true;
            }))
            return out;
        out.done = true;
        if (!removed) after = caravan_inventory_after_heal(id, *before);
        out.before = std::move(*before);
        out.after = after;
    } catch (const std::exception& error) {
        spdlog::warn("[CaravanMaster] Installing component {} on caravan {} for {} failed: {}", item_guid, vehicle_guid, key, error.what());
        return aoc::net::ICaravanMasterSink::InstalledPart();
    }
    try {
        aoc::net::world_state::CharacterEquipmentSync{character_states_, &equipment_service()}.apply(id, after);
    } catch (const std::exception& error) {
        spdlog::error("[CaravanMaster] Equipment sync after installing caravan component for {} failed: {}", key, error.what());
        if (auto* cs = clients_.find(key)) cs->equipment_restore_sent = false;
    }
    return out;
}
