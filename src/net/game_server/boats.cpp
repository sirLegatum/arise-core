// Out-of-line GameServer members split from boats.inl (#35 phase B).
#include "net/game_server/game_server.h"   // first: winsock order on Windows
#include "features/anticheat/data/vehicle_rules.h"

namespace {
// The "Hull" socket sits 273.4 cm under the Corsair's actor (retail's tanks
// and radar opened at the ship's z + offset z - 273.4, pkts 2701-2705).
constexpr double kHullSocketDropCm = 273.4;

// Maps an attachment's ship equip slot to (LaunchLayout GUID offset, ShipLayout ChildCharacterComponent port offset).
// Corsair: Auxiliary_1/2 (62/63 -> 128/160, 40/42), Radar (57 -> 192, 44).
// Caravel: Auxiliary_1..4 (62..65 -> 128/160/192/224, 40/42/44/46).
std::optional<std::pair<uint64_t, uint64_t>> attachment_slot_layout(uint8_t slot) {
    switch (slot) {
    case 62: return std::pair{aoc::net::LaunchLayout::kTank1, aoc::net::ShipLayout::kAuxPort};
    case 63: return std::pair{aoc::net::LaunchLayout::kTank2, aoc::net::ShipLayout::kAuxStarboard};
    case 57:
    case 64: return std::pair{aoc::net::LaunchLayout::kRadar, aoc::net::ShipLayout::kRadarComponent};
    case 65: return std::pair{aoc::net::LaunchLayout::kAux4, aoc::net::ShipLayout::kAux4};
    default: return std::nullopt;
    }
}

std::array<double, 3> attachment_world_anchor(const std::array<double, 3>& ship_where, double ship_yaw_deg,
                                              const std::array<double, 3>& offset_cm, bool caravel) {
    if (caravel)
        return aoc::net::ship_deck_world_point(ship_where, ship_yaw_deg, offset_cm, aoc::net::ShipLayout::kMesh, false,
                                               true);
    const double yaw = ship_yaw_deg * 3.14159265358979323846 / 180.0;
    return {ship_where[0] + offset_cm[0] * std::cos(yaw) - offset_cm[1] * std::sin(yaw),
            ship_where[1] + offset_cm[0] * std::sin(yaw) + offset_cm[1] * std::cos(yaw),
            ship_where[2] + offset_cm[2] - kHullSocketDropCm};
}

const char* attachment_kind_label(aoc::world::boats::BoatAttachment::Kind kind) {
    using Kind = aoc::world::boats::BoatAttachment::Kind;
    switch (kind) {
    case Kind::FishTank: return "fish tank";
    case Kind::Radar: return "radar";
    case Kind::PotionLauncher: return "potion launcher";
    }
    return "attachment";
}
}  // namespace

const aoc::world::boats::BoatCatalog& GameServer::boat_catalog() {
    if (boat_catalog_) return *boat_catalog_;
    const auto path = config_.design_directory / "boats.json";
    try {
        boat_catalog_ = aoc::world::boats::BoatCatalog::load(path);
    } catch (const std::exception& ex) {
        spdlog::warn("[Boat] {} could not be read ({}); no harbour window opens and no boat sails", path.string(),
                     ex.what());
        boat_catalog_.emplace();
        return *boat_catalog_;
    }
    if (boat_catalog_->empty())
        spdlog::warn("[Boat] No boats in {}; no harbour window opens and no boat sails", path.string());
    else
        spdlog::info("[Boat] {} from {}", boat_catalog_->summary(), path.string());
    return *boat_catalog_;
}

const aoc::world::boats::BoatSettings& GameServer::boat_settings() {
    const auto now = std::chrono::steady_clock::now();
    if (boat_settings_ && now < boat_settings_checked_ + std::chrono::seconds(2)) return *boat_settings_;
    boat_settings_checked_ = now;
    const auto path = aoc::util::resolve_runtime_directory("config") / "boats.json";
    std::error_code error;
    const auto written = std::filesystem::last_write_time(path, error);
    const auto stamp = error ? std::nullopt : std::optional<std::filesystem::file_time_type>(written);
    if (boat_settings_ && stamp == boat_settings_written_) return *boat_settings_;
    boat_settings_written_ = stamp;
    try {
        boat_settings_ = aoc::world::boats::BoatSettings::load(path);
    } catch (const std::exception& ex) {
        spdlog::warn("[Boat] {} could not be read ({}); {}", path.string(), ex.what(),
                     boat_settings_ ? "the switches read before stay" : "the defaults apply");
        if (!boat_settings_) boat_settings_.emplace();
        return *boat_settings_;
    }
    const auto& s = *boat_settings_;
    const auto on = [](bool value) { return value ? "on" : "off"; };
    spdlog::info("[Boat] Boats {} ({}): window {}, purchase {} (INFERRED), launch {}, Caravel {}, Rowboat {}{}, fish "
                 "tanks {}, install {} (INFERRED), recovery {} (INFERRED), turn-in {} (INFERRED), dock {} within a "
                 "harbour, ships {} a harbour / {} in all, Corsair yaw {}",
                 on(s.enabled), path.string(), on(s.harbour_window), on(s.purchase), on(s.launch), on(s.caravel),
                 on(s.rowboat), s.rowboat_public ? " (public)" : "", on(s.fish_tank), on(s.install_components),
                 on(s.recovery), on(s.turn_in), s.dock_requires_harbour ? "only" : "anywhere",
                 s.max_ships_per_harbour, s.max_ships_total, s.corsair_spawn_yaw);
    return *boat_settings_;
}

aoc::net::world_state::VehicleDeployRadii GameServer::boat_node_deploy_radii() {
    const auto& settings = boat_settings();
    auto radii = aoc::world::boats::node_deploy_radii(boat_catalog(), settings);
    if (radii.nodes.empty())
        spdlog::info("[Boat] The node table carries no harbour VehicleDeployRadius (config/boats.json enabled or "
                     "node_deploy_radius off): a harbour has only the caravans' level rule for every settlement "
                     "(caravans.inl node_table_deploy_radii), and below that level none: the client refuses a ship there");
    else
        spdlog::info("[Boat] The node table carries VehicleDeployRadius at {} harbour(s), {:.0f} cm (retail's captured "
                     "value); the settlements' is the caravans' rule", radii.nodes.size(), settings.harbour_deploy_radius_cm);
    return radii;
}

bool GameServer::handles_boat_controller_rpc(uint32_t field) {
    using aoc::protocol::emit::DeployableCodec;
    using aoc::protocol::emit::StabledVehicleCodec;
    return field == kServerFetchStabledVehiclesAtNode || field == StabledVehicleCodec::kServerPurchaseStabledVehicle ||
           field == StabledVehicleCodec::kServerLaunchStabledVehicle ||
           field == StabledVehicleCodec::kServerInstallStabledVehicleComponent ||
           field == DeployableCodec::kServerPlaceDeployable || field == StabledVehicleCodec::kServerTryRecoverVehicle ||
           field == kServerCloseCaravansary;
}

bool GameServer::is_boat_cast(uint64_t ability) {
    return ability == kDeployVehicleAbility || ability == kDesummonVehicleAbility;
}

std::vector<uint64_t> GameServer::with_boat_records(std::vector<uint64_t> abilities) {
    for (const auto record : {kDeployVehicleAbility, kDesummonVehicleAbility})
        if (std::find(abilities.begin(), abilities.end(), record) == abilities.end()) abilities.push_back(record);
    return abilities;
}

aoc::storage::pg::StabledShipStore& GameServer::stabled_ship_store() {
    if (!stabled_ship_store_) stabled_ship_store_.emplace(config_.require_database());
    return *stabled_ship_store_;
}

std::vector<aoc::world::boats::StabledVehicle>* GameServer::stabled_ships(ClientState& cs,
                                                                const aoc::world::CharacterSnapshot& state) {
    using aoc::world::boats::CaravanState;
    auto& session = cs.boats;
    if (session.stabled_loaded && session.stabled_owner == state.identity.id) return &session.stabled;
    session.stabled.clear();
    session.stabled_owner = state.identity.id;
    session.stabled_loaded = false;
    try {
        session.stabled = stabled_ship_store().load(state.identity.id);
    } catch (const std::exception& ex) {
        spdlog::warn("[Harbour] The ships of {} could not be read: {}; their ship actions are refused until they can "
                     "be", state.identity.name, ex.what());
        session.stabled.clear();
        return nullptr;
    }
    session.stabled_loaded = true;
    std::optional<aoc::items::InventorySnapshot> inventory;
    try { inventory = inventory_repository().load(state.identity.id); }
    catch (const std::exception&) {}
    const auto holds = [&](const std::string& instance) {
        if (!inventory || instance.empty()) return false;
        for (const auto& [slot, item] : inventory->backpack)
            if (item.id == instance) return true;
        return false;
    };
    for (auto& ship : session.stabled) {
        // A ship parked after its owner's logout is still at sea: it rises again for them (`settle_parked_ships`).
        const bool at_sea = ship.state == CaravanState::Active && !cs.active_boat && !parked_ships_.holds(ship.guid);
        const bool deed_gone = ship.state == CaravanState::WaitingDeploy && inventory && !holds(ship.deed_instance_id);
        if ((at_sea && boat_settings().reset_on_disconnect) || deed_gone) {
            spdlog::info("[Harbour] {}'s ship {} was {} when its last session ended{}; it is stabled at {} again",
                         state.identity.name, ship.guid, aoc::world::boats::caravan_state_name(ship.state),
                         deed_gone ? " and its deed is gone" : "", boat_harbour_words(ship.home_node));
            ship.state = CaravanState::Stabled;
            ship.deed_instance_id.clear();
            ship.updated_at = synchronized_seconds();
            save_ship(state, ship);
        }
    }
    spdlog::info("[Harbour] {} has {} ship(s) stabled", state.identity.name, session.stabled.size());
    return &session.stabled;
}

void GameServer::save_ship(const aoc::world::CharacterSnapshot& state, const aoc::world::boats::StabledVehicle& ship) {
    try {
        stabled_ship_store().save(ship);
    } catch (const std::exception& ex) {
        spdlog::warn("[Harbour] {}'s ship {} could not be stored: {}", state.identity.name, ship.guid, ex.what());
    }
}

void GameServer::boat_reread(ClientState& cs, const aoc::world::CharacterSnapshot& state) {
    postgres_inventory().resync(state.identity.id);
    cs.boats.stabled_loaded = false;
    cs.equipment_restore_sent = false;
}

void GameServer::boat_ships_unread(ClientState& cs, const std::string& client_key, const std::string& who, const std::string& what) {
    boat_refuse(cs, client_key, who, "Harbour", what,
                {aoc::world::boats::StabledVehicleError::GeneralError, "Your ships could not be read.",
                 "the stored ships could not be read"});
}

std::string GameServer::boat_harbour_words(uint64_t node) {
    if (const auto* harbor = boat_catalog().harbor(node)) return harbor->display;
    return fmt::format("node {:#x}", node);
}

std::string GameServer::boat_vessel_words(uint64_t template_id) {
    if (const auto* vessel = boat_catalog().vessel(template_id)) return vessel->display_name;
    return fmt::format("vessel {:#x}", template_id);
}

std::optional<aoc::net::CharacterPosition> GameServer::boat_player_position(const ClientState& cs) const {
    if (cs.position_current) return *cs.position_current;
    if (cs.position_last_saved) return *cs.position_last_saved;
    return std::nullopt;
}

double GameServer::boat_ground_distance(const std::array<double, 3>& a, const std::array<double, 3>& b) {
    return std::hypot(a[0] - b[0], a[1] - b[1]);
}

bool GameServer::boat_within_harbour(const ClientState& cs, const aoc::world::boats::Harbor& harbor) const {
    const auto at = boat_player_position(cs);
    return at && boat_ground_distance(*at, harbor.center_cm) <= harbor.turn_in_radius_cm;
}

void GameServer::boat_refuse(ClientState& cs, const std::string& client_key, const std::string& who, const char* tag,
                 const std::string& what, const aoc::world::boats::Refusal& refusal) {
    const bool shown = send_trade_callout(cs, client_key, refusal.callout);
    spdlog::info("[{}] {} {}: refused, {} -- {} (\"{}\"{})", tag, who, what,
                 aoc::world::boats::error_name(refusal.error), refusal.why, refusal.callout,
                 shown ? "" : ", the callout could not be sent");
}

aoc::world::boats::ShipActionDecision GameServer::boat_action_decision(
    const ClientState& cs, const std::string& client_key, aoc::world::boats::ShipAction action,
    std::optional<double> recovery_distance_cm) {
    const auto now = std::chrono::steady_clock::now();
    aoc::world::boats::ShipActionContext ctx;
    ctx.action = action;
    ctx.player_in_combat = player_in_combat(client_key);
    ctx.player_in_pvp_combat = cs.pvp_combat.active(now);
    if (cs.active_boat) {
        const auto& boat = *cs.active_boat;
        ctx.ship_in_combat = boat.combat.active(now);
        ctx.ship_combat_remaining_s = boat.combat.remaining_seconds(now);
        for (const auto& weapon : boat.weapons) {
            if (weapon.gunner_key.empty()) continue;
            ctx.gunner_in_combat = ctx.gunner_in_combat || player_in_combat(weapon.gunner_key);
            if (const auto* gunner = clients_.find(weapon.gunner_key))
                ctx.gunner_in_combat = ctx.gunner_in_combat || gunner->pvp_combat.active(now);
        }
    } else if (!cs.char_id.empty()) {
        if (const auto it = parked_ships_.all().find(cs.char_id); it != parked_ships_.all().end()) {
            ctx.ship_in_combat = it->second.boat.combat.active(now);
            ctx.ship_combat_remaining_s = it->second.boat.combat.remaining_seconds(now);
        }
    }
    if (action == aoc::world::boats::ShipAction::RecoverPlace) {
        ctx.recovery_distance_cm = recovery_distance_cm;
        const double base_range = boat_catalog().vehicle_recovery_range_cm();
        ctx.max_recovery_range_cm = std::max(base_range * 2.0, 5000.0);
    }
    return aoc::world::boats::evaluate_ship_action(ctx);
}

uint64_t GameServer::boat_copper_held(const aoc::world::CharacterSnapshot& state) {
    const auto copper = copper_currency();
    return state.currencies.contains(copper) ? static_cast<uint64_t>(state.currencies.at(copper)) : 0;
}

aoc::protocol::emit::FIntrepidNetworkGUID GameServer::boat_actor_at(uint64_t base, uint64_t offset) {
    const uint64_t id = base + offset;
    return {id, 60u, aoc::protocol::randomizer_for(id)};
}

uint32_t GameServer::next_boat_channel(ClientState& cs) {
    return aoc::net::kBoatFirstChannel + (cs.boats.next_channel++ % aoc::net::kBoatChannelCount);
}

std::array<uint32_t, 4> GameServer::boat_guid_words(const std::string& hex) {
    return aoc::protocol::emit::CharacterGuidCodec::parse(hex).value_or(std::array<uint32_t, 4>{});
}

const aoc::world::boats::Vessel& GameServer::boat_wire_vessel(const aoc::world::boats::Vessel& vessel) {
    if (!vessel.exports.empty() && vessel.rider) return vessel;
    for (const auto& each : boat_catalog().vessels())
        if (!each.exports.empty() && each.rider) return each;
    return vessel;
}

std::optional<double> GameServer::boat_part_stat(uint64_t item_id, uint32_t quality, const std::string& stat) {
    const uint64_t stat_id = boat_catalog().ids().stat(stat);
    if (!stat_id) return std::nullopt;
    try {
        if (const auto range = design_catalogs().definitions.stat_range(item_id, stat_id, quality))
            return static_cast<double>(range->minimum);
    } catch (const std::exception&) {
    }
    return std::nullopt;
}

std::string GameServer::boat_item_record_name(uint64_t item_id) {
    try {
        return design_catalogs().definitions.at(item_id).name;
    } catch (const std::exception&) {
        return {};
    }
}

aoc::protocol::emit::ObjectReference GameServer::boat_backpack_container(const std::string& client_key) {
    return {allocate_player_block(client_key).pawn + kBackpackStorage.index + 1, 0, 0};
}

const aoc::world::boats::Harbor* GameServer::boat_window_harbour(const ClientState& cs, uint64_t npc) {
    const auto& catalog = boat_catalog();
    if (npc)
        if (const auto* standing = npc_combat_.find(npc))
            if (const auto* harbor = catalog.harbor_of_master({standing->x, standing->y, standing->z},
                                                              boat_settings().harbor_master_reach_cm))
                return harbor;
    if (const auto at = boat_player_position(cs)) return catalog.harbor_near(*at);
    return nullptr;
}

bool GameServer::boats_open_harbour_window(ClientState& cs, const std::string& client_key, const aoc::world::boats::Harbor& harbor,
                               const std::string& why) {
    using aoc::protocol::emit::StabledVehicleWindowCodec;
    const auto state = character_states_.snapshot(client_key);
    const std::string who = state ? state->identity.name : client_key;
    // Offer the harbour's warehouse BEFORE sending 283 so UCaravanMenu's Storage button works (#2076).
    const bool storage = caravan_master_offer_storage(client_key, harbor.node_id);
    cs.boats.window_node = harbor.node_id;
    if (!send_controller_rpc(cs, cs.addr, client_key, StabledVehicleWindowCodec::kClientShowStabledVehicleWindow,
                             StabledVehicleWindowCodec::window_parameters(harbor.node_id, StabledVehicleWindowCodec::kBoat))) {
        cs.boats.window_node = 0;
        if (storage)
            if (auto* w = warehouse()) w->withdraw(client_key);
        spdlog::warn("[Harbour] The Harbor Master window of {} could not be sent to {}", harbor.display, who);
        return false;
    }
    spdlog::info("[Harbour] {} opens the Harbor Master window at {} ({:#x}): {} (storage {})", who, harbor.display, harbor.node_id,
                 why, storage ? "offered" : "unavailable");
    return true;
}

bool GameServer::boats_action_response(ClientState& cs, const std::string& client_key, uint64_t response, uint64_t npc) {
    const auto& ids = boat_catalog().ids();
    if (!response || (response != ids.harbor_master_window && response != ids.reset_ships)) return false;
    const auto& settings = boat_settings();
    const auto state = character_states_.snapshot(client_key);
    const std::string who = state ? state->identity.name : client_key;
    if (response == ids.reset_ships) {
        if (!settings.reset_ships_dialogue) {
            spdlog::info("[Harbour] {} asks to reset their ships; off (config/boats.json reset_ships_dialogue)", who);
            return true;
        }
        const auto decision = boat_action_decision(cs, client_key, aoc::world::boats::ShipAction::ResetShips);
        if (!decision.allowed) {
            send_trade_callout(cs, client_key, decision.callout);
            spdlog::info("[Harbour] {} asks to reset their ships; refused ({})", who, decision.reason);
            return true;
        }
        boats_reset_ships(cs, client_key, "the Harbor Master's reset");
        return true;
    }
    if (!settings.enabled || !settings.harbour_window) {
        spdlog::info("[Harbour] {} asks for the Harbor Master window; off (config/boats.json)", who);
        return true;
    }
    const auto* harbor = boat_window_harbour(cs, npc);
    if (!harbor) {
        spdlog::info("[Harbour] {} opened the Harbor Master window at no harbour; refused", who);
        return true;
    }
    boats_open_harbour_window(cs, client_key, *harbor, "AR_HarborMaster_Window");
    return true;
}

aoc::protocol::emit::StabledVehicleCodec::Vehicle GameServer::boat_vehicle_wire(const aoc::world::boats::StabledVehicle& ship) {
    aoc::protocol::emit::StabledVehicleCodec::Vehicle vehicle;
    vehicle.guid = boat_guid_words(ship.guid);
    for (const auto& component : ship.components) {
        aoc::protocol::emit::StabledVehicleCodec::Component wire;
        wire.slot = component.slot;
        wire.base = component.base;
        wire.item.instance = component.item;
        wire.item.quantity = component.item.quantity;
        wire.item.enchantment = component.item.enchantment;
        if (component.item.creation) {
            wire.item.quality = component.item.creation->quality;
            wire.item.durability = component.item.creation->durability;
            wire.item.creation_time = component.item.creation->creation_time;
        }
        vehicle.components.push_back(std::move(wire));
    }
    vehicle.stabled_node = ship.home_node;
    vehicle.base_record = ship.template_id;
    vehicle.state = static_cast<uint8_t>(ship.state);
    vehicle.type = ship.vehicle_type;
    vehicle.empty = false;
    return vehicle;
}

bool GameServer::send_stabled_list(ClientState& cs, const std::string& client_key, const aoc::world::CharacterSnapshot& state,
                       uint64_t node, const char* why) {
    using aoc::protocol::emit::StabledVehicleCodec;
    auto* ships = stabled_ships(cs, state);
    if (!ships) return false;
    std::vector<StabledVehicleCodec::Vehicle> listed;
    for (const auto* ship : aoc::world::boats::listed_at(*ships, node)) {
        try {
            listed.push_back(boat_vehicle_wire(*ship));
        } catch (const std::exception& ex) {
            spdlog::warn("[Harbour] {}'s ship {} cannot be listed: {}", state.identity.name, ship->guid, ex.what());
        }
    }
    // A ship of the character's Active, not one WaitingDeploy and not a Rowboat (stabled_vehicles.h
    // listing_has_active): the flag greys out the window's "Purchase". The launch still refuses while a ship or a
    // Rowboat is out (launch_refusal).
    const bool has_active = aoc::world::boats::listing_has_active(*ships);
    aoc::protocol::emit::BunchWriter parameters;
    try {
        parameters = StabledVehicleCodec::vehicle_list(listed, has_active);
    } catch (const std::exception& ex) {
        spdlog::warn("[Harbour] The ship list for {} cannot be written: {}", state.identity.name, ex.what());
        return false;
    }
    if (!send_controller_rpc(cs, cs.addr, client_key, StabledVehicleCodec::kClientReceiveStabledVehiclesFromFetch,
                             parameters)) {
        spdlog::warn("[Harbour] The ship list for {} could not be sent", state.identity.name);
        return false;
    }
    std::string names;
    for (const auto* ship : aoc::world::boats::listed_at(*ships, node))
        names += fmt::format("{}{} {} ({}, {} part(s))", names.empty() ? "" : ", ", boat_vessel_words(ship->template_id),
                             ship->guid, aoc::world::boats::caravan_state_name(ship->state), ship->components.size());
    spdlog::info("[Harbour] {} lists {} ship(s) at {}{}{}; a ship out: {} ({}, {} bits)", state.identity.name,
                 listed.size(), boat_harbour_words(node), names.empty() ? "" : ": ", names, has_active ? "yes" : "no",
                 why, parameters.bit_pos());
    return true;
}

void GameServer::handle_boat_controller_rpc(ClientState& cs, const sockaddr_in& addr, const std::string& client_key, uint32_t field,
                                const uint8_t* data, size_t data_len, size_t pos, uint64_t payload_bits) {
    using aoc::protocol::emit::DeployableCodec;
    using aoc::protocol::emit::StabledVehicleCodec;
    (void)addr;
    const size_t end = std::min(data_len * 8, pos + static_cast<size_t>(payload_bits));
    const auto state = character_states_.snapshot(client_key);
    if (!state) return;
    const auto& settings = boat_settings();
    if (field == kServerCloseCaravansary) {
        spdlog::info("[Harbour] {} closes the Harbor Master window (438)", state->identity.name);
        // The window is shut: no purchase, launch or install may ride on the harbour it was opened at any more.
        cs.boats.window_node = 0;
        return;
    }
    if (!settings.enabled) {
        spdlog::info("[Harbour] {} sent field {}; boats are off (config/boats.json enabled)", state->identity.name, field);
        return;
    }
    if (field == kServerFetchStabledVehiclesAtNode) return boat_fetch(cs, client_key, *state, data, data_len, pos, payload_bits);
    if (field == StabledVehicleCodec::kServerPurchaseStabledVehicle) return boat_purchase(cs, client_key, *state, data, end, pos);
    if (field == StabledVehicleCodec::kServerLaunchStabledVehicle) return boat_launch(cs, client_key, *state, data, end, pos);
    if (field == StabledVehicleCodec::kServerInstallStabledVehicleComponent)
        return boat_install(cs, client_key, *state, data, end, pos);
    if (field == DeployableCodec::kServerPlaceDeployable) return boat_place(cs, client_key, *state, data, end, pos);
    if (field == StabledVehicleCodec::kServerTryRecoverVehicle) return boat_try_recover(cs, client_key, *state);
}

void GameServer::boat_fetch(ClientState& cs, const std::string& client_key, const aoc::world::CharacterSnapshot& state,
                const uint8_t* data, size_t data_len, size_t pos, uint64_t payload_bits) {
    using aoc::protocol::emit::StabledVehicleWindowCodec;
    const auto fetch = StabledVehicleWindowCodec::read_fetch(data, data_len, pos, payload_bits);
    if (!fetch) {
        spdlog::info("[Harbour] {} sent a 510 of {} bits this server cannot read; ignored", state.identity.name,
                     payload_bits);
        return;
    }
    if (fetch->type != StabledVehicleWindowCodec::kBoat) {
        // A Caravan's 510 is the Caravan Master's (caravan_master.inl), which the dispatch asks first.
        spdlog::info("[Harbour] {} asks for the {}s at node {:#x}; not the ships' list, ignored", state.identity.name,
                     StabledVehicleWindowCodec::type_name(fetch->type), fetch->node);
        return;
    }
    if (!boat_settings().harbour_window) {
        spdlog::info("[Harbour] {} asks for the ships at {}; off (config/boats.json harbour_window)", state.identity.name,
                     boat_harbour_words(fetch->node));
        return;
    }
    const auto* harbor = boat_catalog().harbor(fetch->node);
    if (!harbor || !harbor->takes_boats()) {
        spdlog::info("[Harbour] {} asks for the ships at node {:#x}, which is no boat harbour; refused",
                     state.identity.name, fetch->node);
        return;
    }
    if (!boat_within_harbour(cs, *harbor)) {
        boat_refuse(cs, client_key, state.identity.name, "Harbour", "asks for the ships at " + harbor->display,
                    {aoc::world::boats::StabledVehicleError::OutOfInteractDistance, "You are too far from the Harbor.",
                     fmt::format("past the harbour's {:.0f} cm", harbor->turn_in_radius_cm)});
        return;
    }
    if (!stabled_ships(cs, state)) {
        boat_ships_unread(cs, client_key, state.identity.name, "asks for the ships at " + harbor->display);
        return;
    }
    cs.boats.window_node = harbor->node_id;
    send_stabled_list(cs, client_key, state, harbor->node_id, "510");
}

void GameServer::boat_purchase(ClientState& cs, const std::string& client_key, const aoc::world::CharacterSnapshot& state,
                   const uint8_t* data, size_t end, size_t pos) {
    using aoc::protocol::emit::StabledVehicleCodec;
    const auto& settings = boat_settings();
    const std::string& who = state.identity.name;
    const auto request = StabledVehicleCodec::read_purchase(data, end, pos);
    if (!request) {
        spdlog::info("[Harbour] {} sent a 752 this server cannot read (INFERRED layout); ignored", who);
        return;
    }
    if (!settings.purchase) {
        spdlog::info("[Harbour] {} buys vessel {:#x}; off (config/boats.json purchase, INFERRED)", who, request->record);
        return;
    }
    if (refused_while_dead(cs, client_key, "buy a ship")) return;
    const auto* harbor = boat_catalog().harbor(cs.boats.window_node);
    auto* ships = stabled_ships(cs, state);
    if (!harbor) {
        spdlog::info("[Harbour] {} buys vessel {:#x} with no Harbor Master window open; refused", who, request->record);
        return;
    }
    if (!ships) {
        boat_ships_unread(cs, client_key, who, fmt::format("buys vessel {:#x}", request->record));
        return;
    }
    const auto* vessel = boat_catalog().vessel(request->record);
    std::optional<aoc::items::InventorySnapshot> inventory;
    try { inventory = inventory_repository().load(state.identity.id); }
    catch (const std::exception& ex) {
        spdlog::warn("[Harbour] Inventory of {} not read for a ship purchase: {}", who, ex.what());
        return;
    }
    if (!inventory) return;
    aoc::world::boats::PurchaseAsk ask;
    ask.vessel = vessel;
    ask.vessel_allowed = vessel && aoc::world::boats::vessel_on(*vessel, settings.caravel);
    ask.instead = aoc::world::boats::vessels_instead(boat_catalog().vessels(), vessel, settings.caravel);
    ask.within_harbour = boat_within_harbour(cs, *harbor);
    ask.max_here = settings.max_ships_per_harbour;
    ask.max_total = settings.max_ships_total;
    std::string hull_instance;
    if (vessel)
        for (const auto& [slot, item] : inventory->backpack)
            if (item.variant.item_id == vessel->purchase.hull_item_id) {
                ask.hulls_held += item.quantity;
                if (hull_instance.empty()) hull_instance = item.id;
            }
    ask.copper_held = boat_copper_held(state);
    const std::string what = "buys " + (vessel ? vessel->display_name : fmt::format("{:#x}", request->record)) + " at " +
                             harbor->display;
    if (const auto refusal = aoc::world::boats::purchase_refusal(*ships, harbor->node_id, ask)) {
        boat_refuse(cs, client_key, who, "Harbour", what, *refusal);
        return;
    }
    if (!stored_.wallet_restored(state.identity.id)) {
        boat_refuse(cs, client_key, who, "Harbour", what,
                    {aoc::world::boats::StabledVehicleError::GeneralError, "Your purse could not be read.",
                     "the stored wallet was not read this session"});
        return;
    }
    auto ship = aoc::world::boats::new_ship(random_item_instance_id(), state.identity.id, *vessel, harbor->node_id,
                                            synchronized_seconds(), &GameServer::random_item_instance_id,
                                            fdatetime_now_ticks());
    const uint64_t copper = copper_currency();
    const auto price = static_cast<int64_t>(vessel->purchase.copper);
    // The copper, the hull and the new ship's row in ONE transaction (docs/persistence.md "Database functions"): the
    // hull's removal saves the inventory with economy.adjust(-price) and the ship's row as its companions, so a debit
    // past the stored balance (AR001), a hull that cannot be taken or a row the database refuses stores none of the
    // three -- there is no row to take back. The purse takes the stored balance, and the list the ship, after the
    // commit.
    aoc::items::InventorySnapshot after;
    uint64_t left = 0;
    try {
        left = stored_.store_with_money(
                          postgres_inventory(), state.identity.id, {{copper, -price, {aoc::storage::pg::MoneyReason::BoatPurchase}}},
                          [&] {
                              postgres_inventory().with_reason({aoc::storage::pg::ItemReason::BoatPurchase}, [&] {
                                  after = equipment_service().remove_item(state.identity.id, state.identity.class_name,
                                                                          kBackpackStorage.capacity, hull_instance);
                              });
                          },
                          [&](aoc::storage::pg::Session& session) {
                              aoc::storage::pg::StabledShipStore::save(session, ship);
                          })
                   .front();
    } catch (const aoc::storage::pg::DatabaseError& ex) {
        boat_reread(cs, state);
        reread_purse(cs, client_key, state);
        if (ex.is(aoc::storage::pg::kInsufficientFunds))
            boat_refuse(cs, client_key, who, "Harbour", what,
                        {aoc::world::boats::StabledVehicleError::InsufficientCurrencyPurchase,
                         "You do not have enough copper.", "the stored purse holds less (AR001); nothing was stored"});
        else
            boat_refuse(cs, client_key, who, "Harbour", what,
                        {aoc::world::boats::StabledVehicleError::GeneralError, "The ship could not be stabled.",
                         std::string("the purchase could not be stored: ") + ex.what()});
        return;
    } catch (const std::exception& ex) {
        boat_reread(cs, state);
        reread_purse(cs, client_key, state);
        boat_refuse(cs, client_key, who, "Harbour", what,
                    {aoc::world::boats::StabledVehicleError::InsufficientCurrencyPurchase,
                     "You need a Medium-sized Ship Hull.", std::string("the hull could not be taken: ") + ex.what()});
        return;
    }
    aoc::net::world_state::CharacterEquipmentSync{character_states_, &equipment_service()}.apply(state.identity.id, after);
    ships->push_back(ship);
    send_controller_rpc(cs, cs.addr, client_key, aoc::protocol::emit::VendorCodec::kClientShowCurrencyCallout,
                        aoc::protocol::emit::VendorCodec::currency_callout_parameters(vendor_catalog().money_tier(), -price));
    if (!send_storage_change(cs, cs.addr, client_key, *inventory, after, "", "Harbour"))
        cs.equipment_restore_sent = false;
    if (const auto now = character_states_.snapshot(client_key)) replicate_wallet(cs, cs.addr, client_key, *now);
    spdlog::info("[Harbour] {} buys a {} at {} for {} and a {} (INFERRED 752): ship {} with {} base part(s), {} left",
                 who, vessel->display_name, harbor->display, money_text(vessel->purchase.copper),
                 item_display_name(vessel->purchase.hull_item_id), ship.guid, ship.components.size(), money_text(left));
    send_stabled_list(cs, client_key, state, harbor->node_id, "after a purchase");
}

void GameServer::boat_launch(ClientState& cs, const std::string& client_key, const aoc::world::CharacterSnapshot& state,
                 const uint8_t* data, size_t end, size_t pos) {
    using aoc::protocol::emit::StabledVehicleCodec;
    using aoc::world::boats::CaravanState;
    const auto& settings = boat_settings();
    const std::string& who = state.identity.name;
    const auto request = StabledVehicleCodec::read_launch(data, end, pos);
    if (!request) {
        spdlog::info("[Harbour] {} sent a 700 this server cannot read; ignored", who);
        return;
    }
    const auto guid = aoc::protocol::emit::GuidHex::format(request->guid);
    if (!settings.launch) {
        spdlog::info("[Harbour] {} launches ship {}; off (config/boats.json launch)", who, guid);
        return;
    }
    if (refused_while_dead(cs, client_key, "launch a ship")) return;
    auto* ships = stabled_ships(cs, state);
    const auto* harbor = boat_catalog().harbor(cs.boats.window_node);
    if (!ships) {
        boat_ships_unread(cs, client_key, who, "launches ship " + guid);
        return;
    }
    if (!harbor) {
        spdlog::info("[Harbour] {} launches ship {} with no Harbor Master window open; refused", who, guid);
        return;
    }
    auto* ship = aoc::world::boats::find_ship(*ships, guid);
    const auto* vessel = ship ? boat_catalog().vessel(ship->template_id) : nullptr;
    std::optional<aoc::items::InventorySnapshot> inventory;
    try { inventory = inventory_repository().load(state.identity.id); }
    catch (const std::exception& ex) {
        spdlog::warn("[Harbour] Inventory of {} not read for a launch: {}", who, ex.what());
        return;
    }
    if (!inventory) return;
    aoc::world::boats::LaunchAsk ask;
    ask.guid = guid;
    ask.window_node = harbor->node_id;
    ask.within_harbour = boat_within_harbour(cs, *harbor);
    ask.rowboat_out = cs.active_boat && cs.active_boat->kind == aoc::net::BoatKind::Rowboat;
    ask.vessel_allowed = vessel && aoc::world::boats::vessel_on(*vessel, settings.caravel);
    ask.vessel_name = vessel ? vessel->display_name : std::string();
    ask.instead = aoc::world::boats::vessels_instead(boat_catalog().vessels(), vessel, settings.caravel);
    ask.copper_held = boat_copper_held(state);
    // A ship that sank pays its repair with the fee once its wait is over (docs/boats.md 4.15, config/boats.json sunk_repair_*).
    const uint64_t repair = ship && ship->sunk_at ? settings.sunk_repair_copper : 0;
    ask.fee = (vessel ? vessel->launch_fee_copper : 0) + repair;
    ask.backpack_room = inventory->backpack.size() < inventory->backpack_capacity;
    ask.now = synchronized_seconds();
    ask.repair_seconds = settings.sunk_repair_seconds;
    const std::string what = "launches " + (vessel ? vessel->display_name : std::string("a ship")) + " " + guid +
                             " from " + harbor->display;
    if (const auto refusal = aoc::world::boats::launch_refusal(*ships, ask)) {
        boat_refuse(cs, client_key, who, "Harbour", what, *refusal);
        return;
    }
    if (!stored_.wallet_restored(state.identity.id)) {
        boat_refuse(cs, client_key, who, "Harbour", what,
                    {aoc::world::boats::StabledVehicleError::GeneralError, "Your purse could not be read.",
                     "the stored wallet was not read this session"});
        return;
    }
    const uint64_t copper = copper_currency();
    const auto fee = static_cast<int64_t>(vessel->launch_fee_copper + repair);
    // The fee, the deed and the ship's new state in ONE transaction (docs/persistence.md "Database functions"): the
    // deed's craft saves the inventory with economy.adjust(-fee) and the ship's row -- WaitingDeploy, holding the
    // deed's instance id -- as its companions, so none of the three is stored without the others. The list takes the
    // staged ship only after the commit.
    auto staged = *ship;
    const std::string deed_id = random_item_instance_id();
    staged.state = CaravanState::WaitingDeploy;
    staged.deed_instance_id = deed_id;
    staged.updated_at = synchronized_seconds();
    staged.sunk_at.reset();   // repaired: the repair is paid with the fee, in the same transaction
    aoc::items::EquipmentService::CraftResult made;
    uint64_t left = 0;
    try {
        aoc::items::EquipmentService::CraftOutput deed;
        deed.item_id = vessel->deed_item_id;
        deed.quantity = 1;
        deed.quality = 1;
        bool deed_named = false;
        const auto new_id = [&]() -> std::string {
            if (deed_named) return random_item_instance_id();
            deed_named = true;
            return deed_id;
        };
        left = stored_.store_with_money(
                          postgres_inventory(), state.identity.id, {{copper, -fee, {aoc::storage::pg::MoneyReason::BoatLaunch}}},
                          [&] {
                              postgres_inventory().with_reason({aoc::storage::pg::ItemReason::VehicleDeploy}, [&] {
                                  made = equipment_service().craft_items(state.identity.id, state.identity.class_name,
                                                                         kBackpackStorage.capacity, {}, {deed}, new_id,
                                                                         fdatetime_now_ticks());
                              });
                          },
                          [&](aoc::storage::pg::Session& session) {
                              aoc::storage::pg::StabledShipStore::save(session, staged);
                          })
                   .front();
    } catch (const aoc::storage::pg::DatabaseError& ex) {
        boat_reread(cs, state);
        reread_purse(cs, client_key, state);
        if (ex.is(aoc::storage::pg::kInsufficientFunds))
            boat_refuse(cs, client_key, who, "Harbour", what,
                        {aoc::world::boats::StabledVehicleError::InsufficientCurrencyLaunch,
                         "You do not have enough copper.", "the stored purse holds less (AR001); nothing was stored"});
        else
            boat_refuse(cs, client_key, who, "Harbour", what,
                        {aoc::world::boats::StabledVehicleError::NoInventoryRoom, "The deed could not be handed over.",
                         std::string("the launch could not be stored: ") + ex.what()});
        return;
    } catch (const std::exception& ex) {
        boat_reread(cs, state);
        reread_purse(cs, client_key, state);
        const std::string reason = ex.what();
        boat_refuse(cs, client_key, who, "Harbour", what,
                    {aoc::world::boats::StabledVehicleError::NoInventoryRoom,
                     reason == "Backpack full" ? "Your backpack is full." : "The deed could not be handed over.",
                     "the deed does not fit: " + reason});
        return;
    }
    aoc::net::world_state::CharacterEquipmentSync{character_states_, &equipment_service()}.apply(state.identity.id,
                                                                                             made.inventory);
    *ship = std::move(staged);
    // Retail's order (Summoning pkt409-410): the fee, the deed's Add, then
    // the controller's CaravanLaunchNode, then the radius ring.
    send_controller_rpc(cs, cs.addr, client_key, aoc::protocol::emit::VendorCodec::kClientShowCurrencyCallout,
                        aoc::protocol::emit::VendorCodec::currency_callout_parameters(vendor_catalog().money_tier(), -fee));
    if (!send_trade_storage_events(cs, cs.addr, client_key, state, made.before, made.inventory))
        cs.equipment_restore_sent = false;
    if (const auto now = character_states_.snapshot(client_key)) replicate_wallet(cs, cs.addr, client_key, *now);
    // The node the controller holds is the connection's cache too (`CaravanViews::launch_node`): CaravanDeploy::use sends its own only when the cache is not the node a caravan was launched at, so a send made
    // here and not written down leaves it believing the controller holds the node it held before. send_launch_node writes it down only for a send that went out, like CaravanDeploy's own.
    if (!send_launch_node(cs, client_key, harbor->node_id))
        spdlog::warn("[Harbour] {}'s CaravanLaunchNode could not be sent", who);
    send_controller_rpc(cs, cs.addr, client_key, StabledVehicleCodec::kClientSpawnDeployRadiusActor,
                        aoc::protocol::emit::BunchWriter{});
    spdlog::info("[Harbour] {} launches {} {} from {}: fee {}{}, {} left; deed {} in the backpack, the ship WaitingDeploy",
                 who, vessel->display_name, guid, harbor->display, money_text(vessel->launch_fee_copper),
                 repair ? " and its repair " + money_text(repair) : std::string(), money_text(left), ship->deed_instance_id);
}

void GameServer::boat_install_answer(ClientState& cs, const std::string& client_key, const std::array<uint32_t, 4>& vehicle, bool installed) {
    using aoc::protocol::emit::StabledVehicleCodec;
    try {
        if (send_controller_rpc(cs, cs.addr, client_key, StabledVehicleCodec::kClientReceiveCaravanComponentInstallationResponse,
                                StabledVehicleCodec::install_response(vehicle, installed)))
            return;
        spdlog::warn("[Harbour] The install's answer (217, bSuccess {}) could not be sent to {}", installed, client_key);
    } catch (const std::exception& ex) {
        spdlog::warn("[Harbour] The install's answer (217, bSuccess {}) could not be written for {}: {}", installed, client_key, ex.what());
    }
}

void GameServer::boat_install(ClientState& cs, const std::string& client_key, const aoc::world::CharacterSnapshot& state,
                  const uint8_t* data, size_t end, size_t pos) {
    using aoc::protocol::emit::StabledVehicleCodec;
    const std::string& who = state.identity.name;
    // Every way out of here answers with the 217: bSuccess true only once the part is on the ship and stored, false for
    // each refusal, a request that does not read and a failed write alike (#1045).
    struct InstallAnswer {
        GameServer& server;
        ClientState& cs;
        const std::string& client_key;
        std::array<uint32_t, 4> vehicle{};
        bool installed = false;
        ~InstallAnswer() { server.boat_install_answer(cs, client_key, vehicle, installed); }
    } answer{*this, cs, client_key};
    const auto request = StabledVehicleCodec::read_install(data, end, pos);
    if (!request) {
        spdlog::info("[Harbour] {} sent a 695 this server cannot read (INFERRED layout); ignored", who);
        return;
    }
    answer.vehicle = request->vehicle;
    const auto guid = aoc::protocol::emit::GuidHex::format(request->vehicle);
    const auto item_guid = aoc::protocol::emit::GuidHex::format(request->item);
    if (!boat_settings().install_components) {
        spdlog::info("[Harbour] {} installs item {} on ship {} in slot {}; off (config/boats.json install_components, "
                     "INFERRED)", who, item_guid, guid, request->slot);
        return;
    }
    auto* ships = stabled_ships(cs, state);
    if (!ships) {
        boat_ships_unread(cs, client_key, who, "installs item " + item_guid + " on ship " + guid);
        return;
    }
    auto* ship = aoc::world::boats::find_ship(*ships, guid);
    std::optional<aoc::items::InventorySnapshot> inventory;
    try { inventory = inventory_repository().load(state.identity.id); }
    catch (const std::exception& ex) {
        spdlog::warn("[Harbour] Inventory of {} not read for an install: {}", who, ex.what());
        return;
    }
    if (!inventory) return;
    const aoc::items::ItemInstance* part = nullptr;
    for (const auto& [slot, item] : inventory->backpack)
        if (aoc::protocol::emit::CharacterGuidCodec::parse(item.id) == std::optional<std::array<uint32_t, 4>>(request->item))
            part = &item;
    aoc::world::boats::InstallAsk ask;
    ask.vehicle_guid = guid;
    ask.window_node = cs.boats.window_node;
    ask.vessel = ship ? boat_catalog().vessel(ship->template_id) : nullptr;
    ask.slot = request->slot;
    ask.item_is_ship_part = part && boat_catalog().part(part->variant.item_id);
    ask.item_is_fish_tank = part && boat_catalog().fish_tank_of_part(part->variant.item_id);
    if (part) {
        try {
            ask.item_slots = design_catalogs().definitions.at(part->variant.item_id).equip_slots;
        } catch (const std::exception&) {
        }
    }
    const std::string what = "installs " + (part ? item_display_name(part->variant.item_id) : item_guid) + " on ship " + guid;
    // The slot lock of a trade (docs/player-trade.md, "The lock on an offered item"): a part in the offer of the installer's own trade stays in the bags. Asked before anything is staged, removed or sent; the
    // refusal changes nothing. Retail's reply to an install of a locked part is not in the sources (the install is an INFERRED 695 here), so it goes the way install_refusal's do -- the callout, GeneralError --
    // with the trade's text (kOfferedItemCalloutText; choice, as for the sale).
    if (part && trade_service_.offered(client_key, part->id)) {
        boat_refuse(cs, client_key, who, "Harbour", what,
                    {aoc::world::boats::StabledVehicleError::GeneralError, std::string(aoc::player_trade::kOfferedItemCalloutText),
                     "the part is in the offer of its trade"});
        spdlog::info("[Boat] {} is refused an install: {} is in the offer of its trade", who, item_display_name(part->variant.item_id));
        return;
    }
    if (const auto refusal = aoc::world::boats::install_refusal(*ships, ask)) {
        boat_refuse(cs, client_key, who, "Harbour", what, *refusal);
        return;
    }
    const auto installed = *part;
    // Staged on a copy of the ship: a non-base part already in that slot is destroyed, the base part stays listed
    // (stage_install has retail's citation).
    auto staged = *ship;
    std::string replaced;
    for (const auto& gone : aoc::world::boats::stage_install(staged, request->slot, installed, synchronized_seconds()))
        replaced += (replaced.empty() ? "" : ", ") + item_display_name(gone.item.variant.item_id);
    // The part leaves the backpack and the ship's row takes it in ONE transaction (the removal's inventory save, the
    // row as its companion): no failed write leaves the part gone with the old loadout back, or the part on the ship and
    // in the bags. The list takes the staged ship only after the commit.
    aoc::items::InventorySnapshot after;
    try {
        postgres_inventory().with_companion(
            [&](aoc::storage::pg::Session& session) { aoc::storage::pg::StabledShipStore::save(session, staged); },
            [&] {
                postgres_inventory().with_reason({aoc::storage::pg::ItemReason::BoatInstall}, [&] {
                    after = equipment_service().remove_item(state.identity.id, state.identity.class_name,
                                                            kBackpackStorage.capacity, installed.id);
                });
            });
    } catch (const std::exception& ex) {
        boat_reread(cs, state);
        boat_refuse(cs, client_key, who, "Harbour", what,
                    {aoc::world::boats::StabledVehicleError::GeneralError, "The part could not be installed.",
                     std::string("the part and the ship could not be stored: ") + ex.what()});
        return;
    }
    *ship = std::move(staged);
    answer.installed = true;
    aoc::net::world_state::CharacterEquipmentSync{character_states_, &equipment_service()}.apply(state.identity.id, after);
    if (!send_storage_change(cs, cs.addr, client_key, *inventory, after, "", "Harbour")) cs.equipment_restore_sent = false;
    spdlog::info("[Harbour] {} installs {} on {} {} in {} (INFERRED 695){}", who, item_display_name(installed.variant.item_id),
                 boat_vessel_words(ship->template_id), guid, aoc::world::boats::equip_slot_name(request->slot),
                 replaced.empty() ? std::string{} : ", replacing " + replaced);
    send_stabled_list(cs, client_key, state, ship->home_node, "after an install");
}

void GameServer::handle_stabled_inventories_fetch(ClientState& cs, const std::string& client_key, const uint8_t* data,
                                      size_t data_len, size_t pos, uint64_t payload_bits) {
    (void)cs;
    const size_t end = std::min(data_len * 8, pos + static_cast<size_t>(payload_bits));
    const auto node = aoc::protocol::emit::StabledVehicleCodec::read_fetch_inventories(data, end, pos);
    const auto state = character_states_.snapshot(client_key);
    spdlog::info("[Harbour] {} asks for the stabled ships' inventories at {} (157); {}",
                 state ? state->identity.name : client_key, node ? boat_harbour_words(*node) : std::string("?"),
                 boat_settings().stabled_inventory_reply
                     ? "no ship here carries cargo, so there is nothing to send"
                     : "not answered (config/boats.json stabled_inventory_reply)");
}

size_t GameServer::boats_reset_ships(ClientState& cs, const std::string& client_key, const std::string& why) {
    using aoc::world::boats::CaravanState;
    const auto state = character_states_.snapshot(client_key);
    if (!state) return 0;
    if (cs.active_boat) finish_boat(cs, client_key, why);
    auto* ships = stabled_ships(cs, *state);
    if (!ships) return 0;
    size_t reset = 0;
    for (auto& ship : *ships) {
        if (!ship.out()) continue;
        if (!ship.deed_instance_id.empty()) boat_take_item(cs, client_key, *state, ship.deed_instance_id, "the deed");
        ship.state = CaravanState::Stabled;
        ship.deed_instance_id.clear();
        ship.updated_at = synchronized_seconds();
        save_ship(*state, ship);
        ++reset;
    }
    spdlog::info("[Harbour] {} resets their ships ({}): {} back in harbour", state->identity.name, why, reset);
    return reset;
}

bool GameServer::boat_take_item(ClientState& cs, const std::string& client_key, const aoc::world::CharacterSnapshot& state,
                    const std::string& instance, const char* what) {
    std::optional<aoc::items::InventorySnapshot> before;
    try { before = inventory_repository().load(state.identity.id); }
    catch (const std::exception& ex) {
        spdlog::warn("[Boat] Inventory of {} not read to take {}: {}", state.identity.name, what, ex.what());
        return false;
    }
    if (!before) return false;
    bool held = false;
    for (const auto& [slot, item] : before->backpack) held = held || item.id == instance;
    if (!held) return false;
    aoc::items::InventorySnapshot after;
    try {
        postgres_inventory().with_reason({aoc::storage::pg::ItemReason::VehicleDeploy}, [&] {
            after = equipment_service().remove_item(state.identity.id, state.identity.class_name, kBackpackStorage.capacity,
                                                    instance);
        });
    } catch (const std::exception& ex) {
        spdlog::warn("[Boat] {} of {} could not be taken: {}", what, state.identity.name, ex.what());
        return false;
    }
    aoc::net::world_state::CharacterEquipmentSync{character_states_, &equipment_service()}.apply(state.identity.id, after);
    if (!send_storage_change(cs, cs.addr, client_key, *before, after, "", "Boat")) cs.equipment_restore_sent = false;
    return true;
}

bool GameServer::boat_item_used(ClientState& cs, const std::string& client_key, const aoc::world::CharacterSnapshot& state,
                    const aoc::items::ItemInstance& used, uint8_t storage, uint32_t slot) {
    const auto& catalog = boat_catalog();
    const auto* vessel = catalog.vessel_by_deed(used.variant.item_id);
    const bool rowboat = catalog.is_rowboat(used.variant.item_id);
    if (!vessel && !rowboat) return false;
    const auto& settings = boat_settings();
    const std::string& who = state.identity.name;
    if (!settings.enabled || (rowboat && !settings.rowboat)) {
        spdlog::info("[Boat] {} uses {}; off (config/boats.json {})", who, item_display_name(used.variant.item_id),
                     rowboat ? "rowboat" : "enabled");
        return true;
    }
    if (storage != static_cast<uint8_t>(aoc::protocol::emit::ItemActivationCodec::Location::Backpack)) {
        spdlog::info("[Boat] {} uses {} from storage {}; a boat deploys from the backpack only", who,
                     item_display_name(used.variant.item_id), static_cast<unsigned>(storage));
        return true;
    }
    // A preview already up: never a second 286 -- the client stacks every
    // one it is sent, and the first can then never be taken down
    // (docs/boats.md 4.2, `deed_use_again`, INFERRED).
    using aoc::world::boats::PreviewStep;
    switch (aoc::world::boats::preview_step(aoc::world::boats::PreviewEvent::ItemUsed,
                                            cs.boats.pending_deploy.has_value(), settings)) {
    case PreviewStep::TakeDown:
        cancel_deploy_preview(cs, client_key, who, item_display_name(used.variant.item_id) + " used again");
        return true;
    case PreviewStep::Keep:
        spdlog::info("[Boat] {} uses {} with a preview already up; the one preview stays (config/boats.json "
                     "deed_use_again ignore)", who, item_display_name(used.variant.item_id));
        return true;
    default:
        break;
    }
    if (rowboat) return rowboat_used(cs, client_key, state, used, slot);
    return deed_used(cs, client_key, state, *vessel, used);
}

bool GameServer::cancel_deploy_preview(ClientState& cs, const std::string& client_key, const std::string& who,
                           const std::string& why, bool always) {
    using aoc::protocol::emit::DeployableCodec;
    const auto pending = cs.boats.pending_deploy;
    if (!pending && !always) return false;
    cs.boats.pending_deploy.reset();
    if (cs.boats.pending_cast && cs.boats.pending_cast->deploy) cs.boats.pending_cast.reset();
    const auto status = static_cast<uint8_t>(boat_settings().cancel_preview_status);
    const bool sent = send_controller_rpc(cs, cs.addr, client_key, DeployableCodec::kClientCleanUpClientDeployPreview,
                                          DeployableCodec::cleanup_preview(status)).has_value();
    if (pending)
        spdlog::info("[Boat] {}'s preview of deployable {:#x} ({}) taken down: {} (136 status {}{})", who,
                     pending->deployable, item_display_name(pending->item_id), why, static_cast<unsigned>(status),
                     sent ? "" : ", not sent");
    else
        spdlog::info("[Boat] {}: {} with no preview offered; 136 status {} sent anyway{}", who, why,
                     static_cast<unsigned>(status), sent ? "" : " (not sent)");
    return pending.has_value();
}

void GameServer::handle_cancel_deploy(ClientState& cs, const std::string& client_key, const uint8_t* data, size_t end,
                          size_t pos) {
    if (!cs.boats.pending_deploy && caravans_.cancel_preview(cs, client_key)) return;
    const auto state = character_states_.snapshot(client_key);
    const std::string who = state ? state->identity.name : client_key;
    const auto action = aoc::protocol::emit::DeployableCodec::read_cancel(data, end, pos);
    const std::string what = "151 ServerCancelDeployFromItem (EItemActivationAction " +
                             (action ? std::to_string(*action) : std::string("unreadable")) + ")";
    if (aoc::world::boats::preview_step(aoc::world::boats::PreviewEvent::CancelRequest,
                                        cs.boats.pending_deploy.has_value(), boat_settings()) !=
        aoc::world::boats::PreviewStep::TakeDown) {
        spdlog::info("[Boat] {} sends {}; off (config/boats.json preview_cancel)", who, what);
        return;
    }
    cancel_deploy_preview(cs, client_key, who, what, /*always=*/true);
}

void GameServer::boat_preview_desummon(ClientState& cs, const std::string& client_key) {
    if (aoc::world::boats::preview_step(aoc::world::boats::PreviewEvent::DesummonMount,
                                        cs.boats.pending_deploy.has_value(), boat_settings()) !=
        aoc::world::boats::PreviewStep::TakeDown)
        return;
    const auto state = character_states_.snapshot(client_key);
    cancel_deploy_preview(cs, client_key, state ? state->identity.name : client_key, "467 ServerDesummonMount");
}

bool GameServer::send_deploy_preview(ClientState& cs, const std::string& client_key, const aoc::world::CharacterSnapshot& state,
                         uint64_t deployable, const aoc::items::ItemInstance& item, bool rowboat, const std::string& ship) {
    using aoc::protocol::emit::DeployableCodec;
    const auto at = boat_player_position(cs);
    if (!at) {
        spdlog::info("[Boat] {} has no known position; no preview", state.identity.name);
        return false;
    }
    const double facing = cs.facing_deg;
    const double ahead = boat_settings().deploy_preview_distance_cm;
    const double bearing = facing * 3.14159265358979323846 / 180.0;
    const std::array<double, 3> where{(*at)[0] + ahead * std::cos(bearing), (*at)[1] + ahead * std::sin(bearing),
                                      (*at)[2]};
    aoc::protocol::emit::BunchWriter parameters;
    try {
        parameters = DeployableCodec::spawn_deployable(deployable, DeployableCodec::yaw_quat(facing), where, {1.0, 1.0, 1.0},
                                                       boat_guid_words(item.id), static_cast<int32_t>(item.quantity),
                                                       DeployableCodec::kBackpack);
    } catch (const std::exception& ex) {
        spdlog::warn("[Boat] The preview for {} cannot be written: {}", state.identity.name, ex.what());
        return false;
    }
    if (!send_controller_rpc(cs, cs.addr, client_key, DeployableCodec::kClientSpawnDeployableActor, parameters)) {
        spdlog::warn("[Boat] The preview for {} could not be sent", state.identity.name);
        return false;
    }
    cs.boats.pending_deploy = aoc::net::BoatSession::PendingDeploy{deployable, rowboat, false, ship, item.id,
                                                                   item.variant.item_id, std::chrono::steady_clock::now()};
    spdlog::info("[Boat] {} uses {}: the preview of deployable {:#x} at ({:.0f}, {:.0f}, {:.0f}), facing {:.0f} deg (286, "
                 "{} bits)", state.identity.name, item_display_name(item.variant.item_id), deployable, where[0], where[1],
                 where[2], facing, parameters.bit_pos());
    return true;
}

bool GameServer::deed_used(ClientState& cs, const std::string& client_key, const aoc::world::CharacterSnapshot& state,
               const aoc::world::boats::Vessel& vessel, const aoc::items::ItemInstance& deed) {
    const std::string& who = state.identity.name;
    auto* ships = stabled_ships(cs, state);
    if (!ships) {
        boat_ships_unread(cs, client_key, who, "uses the deed of " + vessel.display_name);
        return true;
    }
    auto* ship = aoc::world::boats::find_ship_by_deed(*ships, deed.id);
    const std::string what = "uses the deed " + deed.id + " of " + vessel.display_name;
    aoc::world::boats::DeedUseAsk ask;
    ask.ship = ship;
    ask.boat_out = cs.active_boat ? cs.active_boat->name : std::string();
    if (cs.active_boat && ask.boat_out.empty()) ask.boat_out = "a boat";
    ask.harbor = ship ? boat_catalog().harbor(ship->home_node) : nullptr;
    ask.deployable = boat_catalog().deployable(vessel.deployable_id);
    ask.at = boat_player_position(cs);
    const auto use = aoc::world::boats::deed_use(ask);
    if (use.refusal) {
        boat_refuse(cs, client_key, who, "Boat", what, *use.refusal);
        return true;
    }
    // The ship's node again before its preview: the client measures the placement from what CaravanLaunchNode holds,
    // which since the launch may be 0 (a relog, a restart, a Rowboat) or a caravan's node (stabled_vehicles.h deed_use).
    // The cache is written down with the send (boat_launch): a caravan whose preview is opened after this one is cancelled finds the controller on the harbour's node, not on the node the cache last held.
    if (!send_launch_node(cs, client_key, use.launch_node)) {
        spdlog::warn("[Boat] {}'s CaravanLaunchNode {:#x} could not be sent: the preview is not shown", who,
                     use.launch_node);
        return true;
    }
    if (use.launch_node != 0)
        send_controller_rpc(cs, cs.addr, client_key,
                            aoc::protocol::emit::StabledVehicleCodec::kClientSpawnDeployRadiusActor,
                            aoc::protocol::emit::BunchWriter{});
    send_deploy_preview(cs, client_key, state, vessel.deployable_id, deed, false, ship->guid);
    return true;
}

bool GameServer::rowboat_used(ClientState& cs, const std::string& client_key, const aoc::world::CharacterSnapshot& state,
                  const aoc::items::ItemInstance& item, uint32_t slot) {
    using aoc::world::boats::StabledVehicleError;
    const std::string& who = state.identity.name;
    const auto& rowboat = *boat_catalog().rowboat();
    if (cs.active_boat && cs.active_boat->kind == aoc::net::BoatKind::Rowboat) {
        const auto decision = boat_action_decision(cs, client_key, aoc::world::boats::ShipAction::RowboatDesummon);
        if (!decision.allowed) {
            send_trade_callout(cs, client_key, decision.callout);
            spdlog::info("[Boat] {} uses the Rowboat to desummon {}; refused ({})", who, cs.active_boat->name,
                         decision.reason);
            return true;
        }
        send_controller_rpc(cs, cs.addr, client_key, aoc::protocol::emit::StabledVehicleCodec::kClientDesummonVehicle,
                            aoc::protocol::emit::BunchWriter{});
        spdlog::info("[Boat] {} uses the Rowboat with one out: 146 ClientDesummonVehicle, the Desummon_Vehicle cast puts "
                     "it away", who);
        return true;
    }
    const std::string what = "uses the Rowboat in slot " + std::to_string(slot);
    if (cs.active_boat) {
        boat_refuse(cs, client_key, who, "Boat", what,
                    {StabledVehicleError::AlreadyActiveVehicleLaunch, "Unable to launch another vessel while one is active.",
                     cs.active_boat->name + " is out"});
        return true;
    }
    if (item.creation && item.creation->durability <= 0.0f) {
        boat_refuse(cs, client_key, who, "Boat", what,
                    {StabledVehicleError::GeneralError, "Your Rowboat is broken.", "its durability is 0"});
        return true;
    }
    // A node still on the controller -- a caravan waiting to be placed sets it at every login (CaravanDeploy::sync_launch_node),
    // a ship's launch or deed in the session -- held the Rowboat's preview to that node's radius, so it placed nowhere else
    // (#1814, INFERRED from the beacon's preview, which had the same: docs/caravans-rpcs.md:492). Retail's Rowboat sets 0
    // at its deploy (docs/boats.md 4.11); here before its preview too. A caravan's or a ship's use sends its own node again.
    if (cs.caravan_views.launch_node != 0) send_launch_node(cs, client_key, 0);
    send_deploy_preview(cs, client_key, state, rowboat.deployable_id, item, true, "");
    return true;
}

void GameServer::boat_place(ClientState& cs, const std::string& client_key, const aoc::world::CharacterSnapshot& state,
                const uint8_t* data, size_t end, size_t pos) {
    using aoc::protocol::emit::DeployableCodec;
    using aoc::world::boats::CaravanState;
    const std::string& who = state.identity.name;
    const auto placement = DeployableCodec::read_place(data, end, pos);
    if (!placement) {
        spdlog::info("[Boat] {} sent a 735 this server cannot read; ignored", who);
        return;
    }
    const auto pending = cs.boats.pending_deploy;
    if (!pending) {
        spdlog::info("[Boat] {} places deployable {:#x} with no preview offered; 136 GeneralError", who, placement->record);
        send_controller_rpc(cs, cs.addr, client_key, DeployableCodec::kClientCleanUpClientDeployPreview,
                            DeployableCodec::cleanup_preview(DeployableCodec::kNoDeployingCaravanError));
        return;
    }
    if (pending->rowboat) {
        spdlog::info("[Boat] {} places the Rowboat's marker at ({:.0f}, {:.0f}, {:.0f}); the Deploy_Vehicle cast puts it "
                     "there", who, placement->target.location[0], placement->target.location[1],
                     placement->target.location[2]);
        return;
    }
    if (pending->recovery) return boat_recover_placed(cs, client_key, state, *placement);
    auto* ships = stabled_ships(cs, state);
    auto* ship = ships ? aoc::world::boats::find_ship(*ships, pending->ship_guid) : nullptr;
    const auto* vessel = ship ? boat_catalog().vessel(ship->template_id) : nullptr;
    const auto* harbor = ship ? boat_catalog().harbor(ship->home_node) : nullptr;
    const auto* deployable = boat_catalog().deployable(pending->deployable);
    const auto refuse = [&](uint8_t status, const std::string& why) {
        send_controller_rpc(cs, cs.addr, client_key, DeployableCodec::kClientCleanUpClientDeployPreview,
                            DeployableCodec::cleanup_preview(status));
        cs.boats.pending_deploy.reset();
        spdlog::info("[Boat] {} places {}: refused, status {} -- {}", who, vessel ? vessel->display_name : "a ship",
                     static_cast<unsigned>(status), why);
    };
    if (!ship || !vessel || !harbor || ship->state != CaravanState::WaitingDeploy)
        return refuse(DeployableCodec::kNoDeployingCaravanError, "no ship waits to be deployed");
    if (cs.active_boat) return refuse(DeployableCodec::kGeneralError, cs.active_boat->name + " is out");
    if (deployable && deployable->radius_cm > 0 &&
        boat_ground_distance(placement->target.location, harbor->center_cm) > deployable->radius_cm)
        return refuse(DeployableCodec::kTooFarError,
                      fmt::format("the marker is {:.0f} cm from {}, past {:.0f}",
                                  boat_ground_distance(placement->target.location, harbor->center_cm), harbor->display,
                                  deployable->radius_cm));
    // Where the ship rises: the DeployedTransform (2339 cm ahead of the
    // marker on retail's), 96 cm up; the deployable stands at the marker.
    const auto& deployed = placement->has_data ? placement->deployed : placement->target;
    const auto& wire = boat_wire_vessel(*vessel);
    aoc::net::ActiveBoat boat;
    boat.kind = aoc::net::BoatKind::Ship;
    boat.name = state.identity.name + "'s " + vessel->display_name;
    boat.owner_name = state.identity.name;
    boat.vehicle_guid = ship->guid;
    boat.record = ship->template_id;
    boat.home_node = ship->home_node;
    boat.character_guid = boat_guid_words(ship->guid);
    boat.owner = boat_guid_words(state.identity.id);
    boat.spawn_where = {deployed.location[0], deployed.location[1], deployed.location[2] + wire.spawn_z_offset_cm};
    boat.spawn_yaw = boat_settings().corsair_spawn_yaw == "placement" ? deployed.yaw : 0.0;
    boat.where = boat.spawn_where;
    boat.facing = boat.spawn_yaw;
    // The boat is begun first, in memory only (its NetGUID block taken): nothing is stored until every step that can fail
    // without a database has passed.
    if (!start_boat_launch(cs, client_key, state, boat))
        return refuse(DeployableCodec::kGeneralError, "no NetGUID block for the boat");
    // The ship goes Active and its deed leaves the backpack in ONE transaction (the removal's inventory save, the row as
    // its companion), as an install is: no failed write leaves the ship Active with the deed still in the bags (an item
    // nothing uses), or the deed gone with the ship still waiting for it. The list takes the staged ship only after the
    // commit, and a placement that cannot be stored is refused with the boat not begun.
    auto staged = *ship;
    const std::string deed = staged.deed_instance_id;
    staged.state = CaravanState::Active;
    staged.deed_instance_id.clear();
    staged.updated_at = synchronized_seconds();
    std::optional<aoc::items::InventorySnapshot> before;
    try { before = inventory_repository().load(state.identity.id); }
    catch (const std::exception&) {}
    aoc::items::InventorySnapshot after;
    try {
        if (!before) throw std::runtime_error("the inventory could not be read");
        postgres_inventory().with_companion(
            [&](aoc::storage::pg::Session& session) { aoc::storage::pg::StabledShipStore::save(session, staged); },
            [&] {
                postgres_inventory().with_reason({aoc::storage::pg::ItemReason::VehicleDeploy}, [&] {
                    after = equipment_service().remove_item(state.identity.id, state.identity.class_name,
                                                            kBackpackStorage.capacity, deed);
                });
            });
    } catch (const std::exception& ex) {
        cs.active_boat.reset();
        boat_reread(cs, state);
        return refuse(DeployableCodec::kGeneralError,
                      std::string("the deed and the ship could not be stored: ") + ex.what());
    }
    *ship = std::move(staged);
    aoc::net::world_state::CharacterEquipmentSync{character_states_, &equipment_service()}.apply(state.identity.id, after);
    send_controller_rpc(cs, cs.addr, client_key, DeployableCodec::kClientCleanUpClientDeployPreview,
                        DeployableCodec::cleanup_preview(DeployableCodec::kSuccess));
    if (!send_storage_change(cs, cs.addr, client_key, *before, after, "", "Boat")) cs.equipment_restore_sent = false;
    cs.boats.pending_deploy.reset();
    auto& out = *cs.active_boat;
    const auto class_path = vessel->deployable_class_path.empty() && deployable ? deployable->class_path
                                                                                : vessel->deployable_class_path;
    aoc::protocol::emit::DeployableCodec::ActorState actor;
    actor.owner_name = state.identity.name;
    actor.owner = out.owner;
    actor.activation_time = static_cast<float>(std::floor(aoc::world::GameClock::to_client(synchronized_seconds())));
    actor.enable_zone = true;
    open_boat_deployable(cs, client_key, out, class_path, placement->target.location, placement->target.yaw, actor);
    out.spawn_at = std::chrono::steady_clock::now() + std::chrono::milliseconds(wire.spawn_delay_ms);
    spdlog::info("[Boat] {} places {} at ({:.0f}, {:.0f}, {:.0f}) yaw {:.1f}: the deployable stands, the ship rises at "
                 "({:.0f}, {:.0f}, {:.0f}) in {} ms; ship {} Active", who, out.name, placement->target.location[0],
                 placement->target.location[1], placement->target.location[2], placement->target.yaw,
                 out.spawn_where[0], out.spawn_where[1], out.spawn_where[2], wire.spawn_delay_ms, ship->guid);
}

bool GameServer::start_boat_launch(ClientState& cs, const std::string& client_key, const aoc::world::CharacterSnapshot& state,
                       aoc::net::ActiveBoat boat) {
    const auto block = allocate_player_block(fmt::format("boat:{}:{}", state.identity.id, ++cs.boats.launches));
    if (!block.is_valid()) {
        spdlog::warn("[Boat] No NetGUID block for {}'s {}", state.identity.name, boat.name);
        return false;
    }
    boat.block_base = block.base;
    boat.phase = aoc::net::BoatPhase::Deploying;
    cs.active_boat = std::move(boat);
    (void)client_key;
    return true;
}

std::optional<aoc::net::BoatActor> GameServer::send_boat_open(ClientState& cs, const std::string& client_key,
                                                  const aoc::protocol::emit::FIntrepidNetworkGUID& actor,
                                                  const std::string& class_path, const aoc::protocol::emit::BunchWriter& payload,
                                                  size_t split, const std::string& what) {
    const uint32_t channel = next_boat_channel(cs);
    const uint32_t first = aoc::net::NpcEmitter::first_open_sequence(reliable_sequence_sent(cs, channel));
    std::vector<aoc::protocol::emit::BunchWriter> pieces;
    try {
        pieces = aoc::net::NpcEmitter::open_pieces(payload, split, channel, first);
    } catch (const std::exception& ex) {
        spdlog::warn("[Boat] {} cannot be opened ({} bits, exports {}): {}", what, payload.bit_pos(), split, ex.what());
        return std::nullopt;
    }
    for (size_t i = 0; i < pieces.size(); ++i)
        if (!send_bunch_packet_locked(cs, client_key, cs.addr, pieces[i].data(), pieces[i].bit_pos())) {
            spdlog::warn("[Boat] {}: piece {} of its open could not be sent", what, i);
            // The pieces before it opened the channel, and nothing records it for close_boat_actors.
            if (i > 0) send_channel_close(cs, cs.addr, client_key, channel, CloseKept::NotKept);
            return std::nullopt;
        }
    spdlog::info("[Boat] {} opened as actor {} on channel {} from chSeq {} ({} bits in {} pieces, exports {})", what,
                 actor.ObjectId, channel, first, payload.bit_pos(), pieces.size(), split);
    return aoc::net::BoatActor{actor, channel, class_path};
}

bool GameServer::open_boat_deployable(ClientState& cs, const std::string& client_key, aoc::net::ActiveBoat& boat,
                          const std::string& class_path, const std::array<double, 3>& where, double yaw,
                          const aoc::protocol::emit::DeployableCodec::ActorState& actor_state) {
    const auto actor = boat_actor_at(boat.block_base, aoc::net::LaunchLayout::kDeployable);
    aoc::protocol::emit::BunchWriter payload;
    size_t split = 0;
    try {
        const auto state = aoc::protocol::emit::DeployableCodec::actor_state(actor_state);
        aoc::net::NpcEmitter::build_class_payload(class_path, actor, where[0], where[1], where[2], yaw, payload, &split,
                                                  &state, nullptr);
    } catch (const std::exception& ex) {
        spdlog::warn("[Boat] {}'s deployable {} could not be built: {}", boat.name, class_path, ex.what());
        return false;
    }
    const auto opened = send_boat_open(cs, client_key, actor, class_path, payload, split, boat.name + "'s deployable");
    if (!opened) return false;
    boat.deployable = opened;
    return true;
}

void GameServer::boat_cast_from_trigger(ClientState& cs, const std::string& client_key, const aoc::world::CharacterSnapshot& state,
                            const aoc::protocol::emit::AbilityTrigger& trigger, const uint8_t* data, size_t data_len,
                            size_t payload_start, uint64_t payload_bits) {
    const auto& ids = boat_catalog().ids();
    const std::string& who = state.identity.name;
    const auto now = std::chrono::steady_clock::now();
    if (trigger.ability_id == kDesummonVehicleAbility) {
        if (!cs.active_boat || cs.active_boat->kind != aoc::net::BoatKind::Rowboat) {
            spdlog::info("[Boat] {} casts Desummon_Vehicle with no Rowboat out; nothing to put away", who);
            return;
        }
        const auto decision = boat_action_decision(cs, client_key, aoc::world::boats::ShipAction::RowboatDesummon);
        if (!decision.allowed) {
            send_trade_callout(cs, client_key, decision.callout);
            spdlog::info("[Boat] {} casts Desummon_Vehicle on {}; refused ({})", who, cs.active_boat->name,
                         decision.reason);
            return;
        }
        aoc::net::BoatSession::PendingCast cast;
        cast.deploy = false;
        cast.ends = now + std::chrono::milliseconds(static_cast<int>(ids.desummon_cast_seconds * 1000));
        cs.boats.pending_cast = cast;
        spdlog::info("[Boat] {} casts Desummon_Vehicle: {} goes in {:.2f} s", who, cs.active_boat->name,
                     ids.desummon_cast_seconds);
        return;
    }
    const auto& pending = cs.boats.pending_deploy;
    if (!pending || !pending->rowboat) {
        spdlog::info("[Boat] {} casts Deploy_Vehicle with no Rowboat preview offered; nothing is deployed", who);
        return;
    }
    aoc::net::BoatSession::PendingCast cast;
    cast.deploy = true;
    cast.ends = now + std::chrono::milliseconds(static_cast<int>(ids.deploy_cast_seconds * 1000));
    // TargetTransforms[0]: found by its scale, which the client's float
    // leaves near 1 rather than at it; the trigger's own decode as a fallback.
    if (const auto transform = aoc::protocol::emit::DeployableCodec::trigger_transform(
            data, data_len, payload_start, static_cast<size_t>(payload_bits))) {
        cast.where = transform->location;
        cast.yaw = transform->yaw;
    } else if (trigger.has_location) {
        cast.where = {trigger.x, trigger.y, trigger.z};
        cast.yaw = cs.facing_deg;
    } else if (const auto at = boat_player_position(cs)) {
        cast.where = *at;
        cast.yaw = cs.facing_deg;
    } else {
        spdlog::info("[Boat] {} casts Deploy_Vehicle with no place to put the Rowboat; nothing is deployed", who);
        return;
    }
    cs.boats.pending_cast = cast;
    spdlog::info("[Boat] {} casts Deploy_Vehicle: the Rowboat goes in at ({:.0f}, {:.0f}, {:.0f}) yaw {:.1f} in {:.2f} s",
                 who, cast.where[0], cast.where[1], cast.where[2], cast.yaw, ids.deploy_cast_seconds);
}

void GameServer::rowboat_deploy(ClientState& cs, const std::string& client_key, const aoc::net::BoatSession::PendingCast& cast) {
    using aoc::protocol::emit::DeployableCodec;
    const auto state = character_states_.snapshot(client_key);
    const auto pending = cs.boats.pending_deploy;
    cs.boats.pending_deploy.reset();
    if (!state || !pending || !pending->rowboat || !boat_catalog().rowboat()) return;
    const auto& rowboat = *boat_catalog().rowboat();
    const std::string& who = state->identity.name;
    if (cs.active_boat) {
        spdlog::info("[Boat] {}'s Deploy_Vehicle ends with {} out; nothing is deployed", who, cs.active_boat->name);
        return;
    }
    // The wear: one point a deploy (MaxDurability 40..65 by rarity, never
    // repaired), stored on the item itself, and 302 tells the client.
    std::optional<aoc::items::InventorySnapshot> inventory;
    try { inventory = inventory_repository().load(state->identity.id); }
    catch (const std::exception& ex) {
        spdlog::warn("[Boat] Inventory of {} not read for the Rowboat's deploy: {}", who, ex.what());
        return;
    }
    if (!inventory) return;
    std::optional<uint32_t> slot;
    for (auto& [index, item] : inventory->backpack)
        if (item.id == pending->item_instance) slot = index;
    if (!slot) {
        spdlog::info("[Boat] {}'s Rowboat {} is no longer in the backpack; nothing is deployed", who, pending->item_instance);
        send_controller_rpc(cs, cs.addr, client_key, DeployableCodec::kClientCleanUpClientDeployPreview,
                            DeployableCodec::cleanup_preview(DeployableCodec::kFailedToDeploy));
        return;
    }
    auto& item = inventory->backpack.at(*slot);
    float durability = item.creation ? item.creation->durability : 0.0f;
    if (item.creation && durability <= 0.0f) {
        send_trade_callout(cs, client_key, "Your Rowboat is broken.");
        send_controller_rpc(cs, cs.addr, client_key, DeployableCodec::kClientCleanUpClientDeployPreview,
                            DeployableCodec::cleanup_preview(DeployableCodec::kFailedToDeploy));
        spdlog::info("[Boat] {}'s Rowboat is broken (durability 0); nothing is deployed", who);
        return;
    }
    if (item.creation) {
        const float worn = std::max(0.0f, durability - static_cast<float>(rowboat.durability_loss_per_use));
        item.creation->durability = worn;
        // Revision guarded: the bags read above may be behind a commit that came since (a listing moved this very item
        // into escrow); an unconditional save would write them back over it and the item would be in two places.
        bool stored = false;
        bool stale = false;
        try {
            inventory_repository().save_from(*inventory, inventory->revision);
            stored = true;
        } catch (const aoc::storage::pg::DatabaseError& ex) {
            stale = ex.is(aoc::storage::pg::kStaleRevision);
            spdlog::warn("[Boat] {}'s Rowboat wear was not stored{}: {}", who,
                         stale ? " (the bags changed since they were read)" : "", ex.what());
        } catch (const std::exception& ex) {
            spdlog::warn("[Boat] {}'s Rowboat wear could not be stored: {}", who, ex.what());
        }
        if (stored) {
            durability = worn;
            aoc::protocol::emit::ItemDurability wear;
            wear.item_guid = boat_guid_words(item.id);
            wear.slot = static_cast<int32_t>(*slot);
            wear.durability = durability;
            send_controller_rpc(cs, cs.addr, client_key, aoc::protocol::emit::ItemDurabilityCodec::kField,
                                aoc::protocol::emit::ItemDurabilityCodec::parameters(boat_backpack_container(client_key), {wear}));
        } else {
            // As the other failed saves of this file: the stored bags are the truth, read again; no wear the database lacks.
            postgres_inventory().resync(state->identity.id);
            cs.equipment_restore_sent = false;
            // The bags changed under the read (AR002): the Rowboat may now be in escrow of a listing, and a boat must not
            // launch from it. Any other store failure keeps the outcome it always had: the deploy goes on, unworn.
            if (stale) {
                send_controller_rpc(cs, cs.addr, client_key, DeployableCodec::kClientCleanUpClientDeployPreview,
                                    DeployableCodec::cleanup_preview(DeployableCodec::kFailedToDeploy));
                spdlog::info("[Boat] {}'s Rowboat deploy is refused: the bags changed since they were read", who);
                return;
            }
        }
    }
    send_controller_rpc(cs, cs.addr, client_key, DeployableCodec::kClientCleanUpClientDeployPreview,
                        DeployableCodec::cleanup_preview(DeployableCodec::kSuccess));
    // Node 0, and the cache with it (boat_launch): a caravan deployed after the Rowboat must send its own node, which it does only when the cache is not already that node.
    send_launch_node(cs, client_key, 0);
    aoc::net::ActiveBoat boat;
    boat.kind = aoc::net::BoatKind::Rowboat;
    boat.name = state->identity.name + "'s Rowboat";
    boat.owner_name = state->identity.name;
    boat.vehicle_guid = item.id;
    boat.record = item.variant.item_id;
    boat.owner = boat_guid_words(state->identity.id);
    // Its own CharacterGuid: retail's is fresh (c14aa5a4-...), unrelated to the item.
    boat.character_guid = boat_guid_words(random_item_instance_id());
    std::optional<double> water_surface_z;
    if (const auto* water = water_volumes()) {
        if (const auto hit = water->surface_at(cast.where[0], cast.where[1], cast.where[2], {250.0, 250.0}))
            water_surface_z = hit->surface_z;
    }
    boat.spawn_where = {cast.where[0], cast.where[1], aoc::net::rowboat_waterline_z(cast.where[2], water_surface_z)};
    boat.spawn_yaw = cast.yaw;
    boat.where = boat.spawn_where;
    boat.facing = cast.yaw;
    boat.public_ride = boat_settings().rowboat_public;
    if (!start_boat_launch(cs, client_key, *state, boat)) return;
    auto& out = *cs.active_boat;
    DeployableCodec::ActorState actor;
    actor.owner_name = state->identity.name;
    actor.owner = out.owner;
    actor.activation_time = static_cast<float>(std::floor(aoc::world::GameClock::to_client(synchronized_seconds())));
    actor.lifetime = static_cast<float>(rowboat.lifespan_s);
    actor.movement = cast.where;
    actor.movement_yaw = cast.yaw;
    open_boat_deployable(cs, client_key, out, rowboat.deployable_class_path, cast.where, cast.yaw, actor);
    out.spawn_at = std::chrono::steady_clock::now() + std::chrono::milliseconds(rowboat.spawn_delay_ms);
    spdlog::info("[Boat] {} deploys the Rowboat at ({:.0f}, {:.0f}, {:.0f}) yaw {:.1f}: durability {:.0f}, it floats in "
                 "{} ms", who, cast.where[0], cast.where[1], cast.where[2], cast.yaw, durability, rowboat.spawn_delay_ms);
}

void GameServer::settle_boats(ClientState& cs, const std::string& client_key) {
    boats_attach_harbour_hooks();
    // This connection's views of other players' boats (ship_views.inl).
    sync_ship_views(cs, client_key);
    // Its seat at a radar station and its launcher's shots (ship_weapons.cpp).
    settle_ship_weapons(cs, client_key);
    settle_parked_ships(cs, client_key);
    // Own afloat ship and, while manning a radar station, nearby afloat ships (ship_weapons.cpp, #1929).
    sync_ship_radar(cs, client_key);
    const auto now = std::chrono::steady_clock::now();
    if (cs.boats.pending_cast && now >= cs.boats.pending_cast->ends) {
        const auto cast = *cs.boats.pending_cast;
        cs.boats.pending_cast.reset();
        if (cast.deploy) rowboat_deploy(cs, client_key, cast);
        else if (cs.active_boat && cs.active_boat->kind == aoc::net::BoatKind::Rowboat) {
            const auto decision = boat_action_decision(cs, client_key, aoc::world::boats::ShipAction::RowboatDesummon);
            if (!decision.allowed) {
                send_trade_callout(cs, client_key, decision.callout);
                spdlog::info("[Boat] {}'s Desummon_Vehicle cast ended on {}; refused ({})", client_key,
                             cs.active_boat->name, decision.reason);
            } else {
                rowboat_put_away(cs, client_key, "its Desummon_Vehicle cast ended");
            }
        }
    }
    // A preview nobody placed: taken down on the client too, so the next use
    // offers one preview, not a second on top of it.
    if (cs.boats.pending_deploy && !cs.boats.pending_cast &&
        now - cs.boats.pending_deploy->at > aoc::world::boats::kPreviewLifetime &&
        aoc::world::boats::preview_step(aoc::world::boats::PreviewEvent::Expired, true, boat_settings()) ==
            aoc::world::boats::PreviewStep::TakeDown) {
        const auto state = character_states_.snapshot(client_key);
        cancel_deploy_preview(cs, client_key, state ? state->identity.name : client_key, "nobody placed it in 5 minutes");
    }
    if (!cs.active_boat) return;
    auto& boat = *cs.active_boat;
    if (boat.phase == aoc::net::BoatPhase::Deploying && boat.spawn_at && now >= *boat.spawn_at) {
        boat.spawn_at.reset();
        raise_boat(cs, client_key);
        if (!cs.active_boat) return;
    }
    if (boat.maps_at && now >= *boat.maps_at) {
        boat.maps_at.reset();
        send_boat_maps(cs, client_key, boat);
    }
    for (auto it = boat.cooldowns_ending.begin(); it != boat.cooldowns_ending.end();) {
        if (now < it->first) { ++it; continue; }
        if (boat.ship) {
            const auto previous = boat.cooldown_key;
            send_on_mount_channel(cs, client_key, boat.ship->channel,
                                  aoc::protocol::emit::ShipOpenCodec::delta_block(
                                      aoc::net::ShipLayout::at(boat.ship->actor, aoc::net::ShipLayout::kAbility),
                                      aoc::protocol::emit::ShipOpenCodec::cooldown_ended(
                                          ++boat.cooldown_key, static_cast<int32_t>(previous), it->second)));
        }
        it = boat.cooldowns_ending.erase(it);
    }
    // Retail's BP_RowBoatBase CDO sets bEnableMountDistanceDesummon (the Corsair's chain does not), so a Rowboat nobody
    // rides goes away once its owner is more than MountDesummonDistanceCentimeters from it: ABaseCharacter's 10000, the
    // mounts' kMountDesummonDistanceCm (docs/boats.md "Left behind", docs/mounts.md "Left behind", #618). Measured in 3D
    // on each heartbeat, as a mount's is; the same switch turns both off. A Rowboat a guest sails is ridden: `ridden` is
    // anybody's seat here, so it stays out however far its owner walks from it (docs/boats.md 4.14).
    double apart = 0;  // cm; set by rowboat_owner_moved_away when it answers true
    if (boat.kind == aoc::net::BoatKind::Rowboat && boat.phase == aoc::net::BoatPhase::Afloat && !boat.ridden &&
        cs.position_current && !aoc::config::dev_settings::flag("AOC_MOUNT_DISTANCE_DESUMMON_OFF") &&
        aoc::net::rowboat_owner_moved_away(*cs.position_current, boat.where, kMountDesummonDistanceCm, &apart)) {
        rowboat_put_away(cs, client_key, fmt::format("its owner is {:.0f} m from it", apart / 100.0));
        return;
    }
    if (boat.phase == aoc::net::BoatPhase::Leaving && boat.close_at && now >= *boat.close_at)
        close_boat_actors(cs, client_key, "its time to go came");
    settle_ship_hull(cs, client_key);
    if (!cs.active_boat) return;
    rowboat_check_item(cs, client_key, now);
}

/// A Rowboat out goes when its item leaves the owner (traded, destroyed,
/// dropped): BP_RowBoatBase's bDestroyIfCreatureOwnerInvalid ties it to its
/// owner, and the item is what owns it here. Looked at every
/// `kRowboatItemCheck`, put away as by its Desummon -- the item, if it is
/// anywhere, untouched.
void GameServer::rowboat_check_item(ClientState& cs, const std::string& client_key,
                                    std::chrono::steady_clock::time_point now) {
    if (!cs.active_boat || cs.active_boat->kind != aoc::net::BoatKind::Rowboat || !cs.active_boat->ship ||
        cs.active_boat->phase == aoc::net::BoatPhase::Leaving)
        return;
    auto& boat = *cs.active_boat;
    if (now < boat.item_check_at) return;
    boat.item_check_at = now + aoc::net::kRowboatItemCheck;
    const auto state = character_states_.snapshot(client_key);
    if (!state) return;
    std::optional<aoc::items::InventorySnapshot> inventory;
    try { inventory = inventory_repository().load(state->identity.id); }
    catch (const std::exception& ex) {
        spdlog::warn("[Boat] Inventory of {} not read for the Rowboat's item check: {}", state->identity.name, ex.what());
        return;
    }
    if (!inventory) return;
    if (aoc::net::rowboat_item_held(*inventory, boat.vehicle_guid)) return;
    spdlog::info("[Boat] {}'s Rowboat item {} has left them; the Rowboat is put away", state->identity.name,
                 boat.vehicle_guid);
    rowboat_put_away(cs, client_key, "its item left its owner");
}

/// A teleport (Emberspring, a Teleport action, a GM's) or a zone change: the
/// owner's Rowboat is put away, as the task's cleanup and the boat's owner
/// tie (bDestroyIfCreatureOwnerInvalid) have it, when it put the owner more
/// than the left-behind distance from the boat (`rowboat_owner_moved_away`).
/// Every server-side move ends here, a grapple's pull of a few metres too, so
/// a short one keeps the boat as it is. A ship stays where it is.
/// `cs.position_current` is already the destination (teleport_player sets it
/// before the sink). AOC_MOUNT_DISTANCE_DESUMMON_OFF keeps it out, as it does
/// the heartbeat's left-behind rule (docs/dev-settings.md).
void GameServer::boats_teleported(const std::string& client_key) {
    auto* cs = clients_.find(client_key);
    if (!cs) return;
    if (cs->riding_boat)
        guest_leaves_helm(*cs, "the rider was moved away", cs->position_current ? &*cs->position_current : nullptr);
    if (cs->manning)
        leave_ship_weapon(*cs, client_key, "the gunner was moved away", cs->position_current ? &*cs->position_current : nullptr);
    if (!cs->active_boat || cs->active_boat->kind != aoc::net::BoatKind::Rowboat) return;
    if (cs->active_boat->phase == aoc::net::BoatPhase::Leaving) return;
    if (cs->position_current &&
        (aoc::config::dev_settings::flag("AOC_MOUNT_DISTANCE_DESUMMON_OFF") ||
         !aoc::net::rowboat_owner_moved_away(*cs->position_current, cs->active_boat->where, kMountDesummonDistanceCm)))
        return;
    // A rider taken off by the teleport is put at its destination, not at the boat: the teleport's own placement is
    // already on its way and a seat placement at the boat would contradict it.
    rowboat_put_away(*cs, client_key, "its owner was moved away", cs->position_current ? &*cs->position_current : nullptr);
}

void GameServer::park_departing_ship(ClientState& cs, const std::string& client_key) {
    if (!config_.native_mode || is_relay_mode() || !cs.active_boat || cs.char_id.empty()) return;
    const auto lifetime = std::chrono::milliseconds(boat_settings().logout_despawn_ms);
    if (lifetime.count() == 0 || !aoc::net::ParkedShips::parks(*cs.active_boat)) return;
    const auto name = cs.active_boat->name;
    // Snapshot owner alignment and PvP metadata before the connection leaves so the parked hull remains
    // targetable, damageable, and sinkable in PvP (#1939).
    ParkedShipOwner owner_snap;
    owner_snap.character_id = cs.char_id;
    owner_snap.pvp_tier = pvp_flags_.state(cs.char_id).tier;
    if (const auto state = character_states_.snapshot(client_key)) {
        owner_snap.name = state->identity.name;
        owner_snap.level = state->identity.level;
    } else {
        owner_snap.name = cs.char_id;
    }
    const auto& rel_catalog = relationship_catalog();
    owner_snap.side.context = rel_catalog.context_named("PlayerAlignmentContext_Default");
    const auto raw_alignments = guild_service_ ? guild_service_->alignments(client_key, cs.char_id) : pawn_alignments(client_key);
    owner_snap.side.instances.emplace();
    for (const auto& entry : raw_alignments) {
        if (std::find(owner_snap.side.alignments.begin(), owner_snap.side.alignments.end(), entry.record_id) ==
            owner_snap.side.alignments.end()) {
            owner_snap.side.alignments.push_back(entry.record_id);
        }
        auto& bucket = (*owner_snap.side.instances)[entry.record_id];
        if (entry.instances.empty()) bucket.push_back({});
        else bucket.insert(bucket.end(), entry.instances.begin(), entry.instances.end());
    }
    auto displaced = parked_ships_.park(cs.char_id, std::move(*cs.active_boat), cs.boats.launches,
                                        std::chrono::steady_clock::now(), lifetime);
    parked_ship_owners_[cs.char_id] = std::move(owner_snap);
    cs.active_boat.reset();
    if (displaced) {
        forget_ship_hull(displaced->boat);
        if (displaced->boat.ship) close_ship_views(displaced->boat.ship->actor.ObjectId);
    }
    spdlog::info("[Boat] {} stays at sea (hull active) for {} s after its owner left ({})", name,
                 lifetime.count() / 1000, client_key);
}

void GameServer::settle_parked_ships(ClientState& cs, const std::string& client_key) {
    for (auto& gone : parked_ships_.expire(std::chrono::steady_clock::now())) {
        forget_ship_hull(gone.boat);
        parked_ship_owners_.erase(gone.owner_char_id);
        if (gone.boat.ship) close_ship_views(gone.boat.ship->actor.ObjectId);
        spdlog::info("[Boat] {} is gone: its owner did not come back within {} s", gone.boat.name,
                     boat_settings().logout_despawn_ms / 1000);
    }
    if (cs.active_boat || cs.char_id.empty() || !cs.world_bootstrap_complete || !parked_ships_.has(cs.char_id)) return;
    const auto state = character_states_.snapshot(client_key);
    if (!state) return;
    auto parked = parked_ships_.take(cs.char_id);
    parked_ship_owners_.erase(cs.char_id);
    auto boat = std::move(parked->boat);
    forget_ship_hull(boat);
    if (boat.ship) close_ship_views(boat.ship->actor.ObjectId);
    boat.forget_actors();   // the new ship actor starts its replicated arrays at key 0 (boat_state.h)
    boat.spawn_where = boat.where;
    boat.spawn_yaw = boat.facing;
    boat.spawn_at = std::chrono::steady_clock::now();
    // The block the players around it still hold is the departed session's; this one is new.
    cs.boats.launches = std::max(cs.boats.launches, parked->launches);
    const auto name = boat.name;
    if (!start_boat_launch(cs, client_key, *state, std::move(boat))) {
        spdlog::warn("[Boat] {} could not rise again for {}; the next read of their ships stables it", name,
                     state->identity.name);
        return;
    }
    spdlog::info("[Boat] {} is back with {}: it rises again where it lay", name, state->identity.name);
}

void GameServer::note_departing_deck(const ClientState& cs) {
    if (cs.char_id.empty()) return;
    deck_logouts_.erase(cs.char_id);
    if (!config_.native_mode || cs.position_held_for_death() || aoc::config::dev_settings::flag("AOC_SHIP_DECK_RELOG_OFF"))
        return;
    const aoc::net::ActiveBoat* ship = nullptr;
    aoc::net::CharacterPosition at{};
    // At the helm or a radar station (4.16): where leaving the helm puts the helmsman (`unboard_boat`: the ship's place,
    // the seat's height over it); a seat's own moves carry no deck place. A guest's helm is a Rowboat's (4.14), which
    // does not stay.
    const auto seated = [&](const aoc::net::ActiveBoat& boat) {
        ship = &boat;
        const auto* vessel = boat_catalog().vessel(boat.record);
        const auto offset = vessel && vessel->rider ? vessel->rider->dismount_offset_cm : std::nullopt;
        at = aoc::net::ship_helm_dismount_point(boat.where, boat.facing, offset);
    };
    if (cs.active_boat && cs.active_boat->owner_at_helm()) {
        seated(*cs.active_boat);
    } else if (cs.manning) {
        if (const auto* owner = clients_.find(cs.manning->owner_key); owner && owner->active_boat) seated(*owner->active_boat);
    } else if (cs.deck_ship != 0 && !cs.deck_stepped_off) {
        // On the deck: its last place there, which `carry_deck_passengers` keeps under the ship as it sails.
        at = cs.deck_where;
        const auto on = [&](const aoc::net::ActiveBoat& boat) { return boat.ship && boat.ship->actor.ObjectId == cs.deck_ship; };
        for (const auto& [_, other] : clients_)
            if (other.active_boat && on(*other.active_boat)) ship = &*other.active_boat;
        for (const auto& [_, parked] : parked_ships_.all())
            if (on(parked.boat)) ship = &parked.boat;
    }
    if (!ship || !aoc::net::ParkedShips::parks(*ship)) return;
    const auto lifetime = std::chrono::milliseconds(boat_settings().logout_despawn_ms);
    const auto& spot = deck_logouts_[cs.char_id] = aoc::net::deck_spot_on(*ship, at, std::chrono::steady_clock::now() + lifetime);
    spdlog::info("[Position] {} leaves the world on {}'s deck, ({:.0f}, {:.0f}, {:.0f}) from its place: a login within {} s "
                 "stands it there", cs.char_id, ship->name, spot.relative[0], spot.relative[1], spot.relative[2],
                 lifetime.count() / 1000);
}

std::optional<aoc::net::CharacterPosition> GameServer::deck_login_position(const std::string& character_id) {
    const auto spot = deck_logouts_.find(character_id);
    if (spot == deck_logouts_.end() || aoc::config::dev_settings::flag("AOC_SHIP_DECK_RELOG_OFF")) return std::nullopt;
    const auto now = std::chrono::steady_clock::now();
    const aoc::net::ActiveBoat* ship = nullptr;
    for (const auto& [_, other] : clients_)
        if (other.active_boat && other.active_boat->vehicle_guid == spot->second.ship) ship = &*other.active_boat;
    // A parked ship whose time is up but that no heartbeat has taken away yet (`settle_parked_ships`) is gone.
    for (const auto& [_, parked] : parked_ships_.all())
        if (parked.boat.vehicle_guid == spot->second.ship && now < parked.despawn_at) ship = &parked.boat;
    const auto at = aoc::net::deck_login_point(spot->second, ship, now);
    if (!at)
        spdlog::info("[Position] {} left on a ship's deck, and that ship is no longer out: its last checkpoint stands",
                     character_id);
    return at;
}

void GameServer::boats_attach_harbour_hooks() {
    if (harbour_reset_ships_hook_) return;
    harbour_reset_ships_hook_ = [this](ClientState& cs, const std::string& client_key, const std::string& who,
                                       uint64_t node) {
        if (!boat_settings().reset_ships_dialogue) {
            spdlog::info("[Harbour] {} asks to reset their ships at {}; off (config/boats.json reset_ships_dialogue)",
                         who, boat_harbour_words(node));
            return;
        }
        const auto decision = boat_action_decision(cs, client_key, aoc::world::boats::ShipAction::ResetShips);
        if (!decision.allowed) {
            send_trade_callout(cs, client_key, decision.callout);
            spdlog::info("[Harbour] {} asks to reset their ships at {}; refused ({})", who,
                         boat_harbour_words(node), decision.reason);
            return;
        }
        boats_reset_ships(cs, client_key, fmt::format("AR_ResetShips at {} for {}", boat_harbour_words(node), who));
    };
}

void GameServer::raise_boat(ClientState& cs, const std::string& client_key) {
    const auto state = character_states_.snapshot(client_key);
    if (!state || !cs.active_boat) return;
    auto& boat = *cs.active_boat;
    const auto& catalog = boat_catalog();
    const auto& settings = boat_settings();
    const auto actor = boat_actor_at(boat.block_base, aoc::net::LaunchLayout::kShip);
    aoc::net::boats::ShipOpen open;
    open.actor = actor;
    open.location = boat.spawn_where;
    open.yaw = boat.spawn_yaw;
    open.owner = boat.owner;
    open.owner_name = state->identity.name;
    boat.owner_name = state->identity.name;
    open.character_guid = boat.character_guid;
    open.stat_key = 19;
    // Who it stands with (docs/boats.md 4.3 "Alignments"): its owner's live list inherited, as retail's Corsair open carries
    // its owner's whole list (pkt2669), and its own Combatant when it rises in a lawless zone, as that one did.
    hold_boat_in_zone(boat, boat_in_lawless_zone(boat.spawn_where));
    open.owner_alignments = guild_service_ ? guild_service_->alignments(client_key, cs.char_id) : pawn_alignments(client_key);
    open.zone_combatant = boat.zone_combatant;
    std::vector<aoc::world::boats::BoatAttachment> attachments;
    const aoc::world::boats::StabledVehicle* row = nullptr;
    if (boat.kind == aoc::net::BoatKind::Rowboat) {
        const auto& rowboat = *catalog.rowboat();
        open.class_path = rowboat.class_path;
        open.scale3 = rowboat.scale;
        // Open settled in MOVE_Swimming at the waterline (#1975): our server does not simulate retail's MOVE_Falling drop.
        open.movement_mode = aoc::protocol::emit::ShipOpenCodec::kMoveSwimming;
        open.swimming_at_top = true;
        open.transform_time = static_cast<float>(world_seconds());
        open.guid_handle = aoc::protocol::emit::ShipOpenCodec::kItemInstanceGuid;
        open.actor_guid = boat_guid_words(boat.vehicle_guid);
        open.records_to_load = rowboat.records_to_load;
        const auto stat = [&](const char* name, double fallback) {
            const auto it = rowboat.stats.find(name);
            return static_cast<float>(it == rowboat.stats.end() ? fallback : it->second);
        };
        open.stats = aoc::net::boats::everyone_stats(stat("MaxHealth", 20000), catalog.ids().stat("Naval_SailSpeedMax"),
                                                     stat("Naval_SailSpeedMax", 250));
        if (rowboat.rider)
            open.rider = aoc::net::boats::RiderPoint{rowboat.rider->interaction_definition, rowboat.rider->socket,
                                                     rowboat.rider->detach_socket, rowboat.rider->rotation_leaf,
                                                     rowboat.rider->rotation_yaw, rowboat.rider->animation_class,
                                                     !boat.public_ride};
        open.exports = rowboat.exports;
        open.stabled_vehicle_component = true;
    } else {
        const auto* vessel = catalog.vessel(boat.record);
        if (!vessel) {
            spdlog::warn("[Boat] {}'s vessel {:#x} is in no design data; it does not rise", boat.name, boat.record);
            return finish_boat(cs, client_key, "its vessel is unknown");
        }
        const auto& wire = boat_wire_vessel(*vessel);
        if (auto* ships = stabled_ships(cs, *state)) row = aoc::world::boats::find_ship(*ships, boat.vehicle_guid);
        open.class_path = vessel->class_path;
        open.movement_mode = aoc::protocol::emit::ShipOpenCodec::kMoveSwimming;
        open.swimming_at_top = true;
        open.guid_handle = aoc::protocol::emit::ShipOpenCodec::kVehicleOwnersGuid;
        open.actor_guid = boat.owner;
        open.name = boat.name;
        open.records_to_load = wire.records_to_load;
        const auto health = vessel->stats.count("MaxHealth") ? vessel->stats.at("MaxHealth") : 300000.0;
        const auto speed = row ? aoc::world::boats::ship_stat(*vessel, *row, "Naval_SailSpeedMax",
                                                                [this](uint64_t id, uint32_t q, const std::string& s) {
                                                                    return boat_part_stat(id, q, s);
                                                                })
                               : (vessel->stats.count("Naval_SailSpeedMax") ? vessel->stats.at("Naval_SailSpeedMax") : 1000.0);
        open.stats = aoc::net::boats::everyone_stats(static_cast<float>(health), catalog.ids().stat("Naval_SailSpeedMax"),
                                                     static_cast<float>(speed));
        // The hull's MaxHealth, and the Health the open tells (row 17 at the MaxHealth); a ship that rises again keeps its
        // wounds and is told them after its open (settle_ship_hull, docs/boats.md 4.15).
        boat.hull_max = boat.hull_sent = static_cast<float>(health);
        if (wire.rider)
            open.rider = aoc::net::boats::RiderPoint{wire.rider->interaction_definition, wire.rider->socket,
                                                     wire.rider->detach_socket, wire.rider->rotation_leaf,
                                                     wire.rider->rotation_yaw, wire.rider->animation_class, true};
        open.exports = wire.exports;
        attachments = wire.attachments;
    }
    boat.everyone_stat_key = open.stat_key;
    aoc::protocol::emit::BunchWriter payload;
    size_t split = 0;
    try {
        const auto options = aoc::net::boats::ship_open_options(open);
        const auto actor_state = aoc::net::boats::ship_actor_state(open);
        aoc::net::NpcEmitter::build_class_payload(open.class_path, actor, open.location[0], open.location[1],
                                                  open.location[2], open.yaw, payload, &split, &actor_state, &options);
    } catch (const std::exception& ex) {
        spdlog::warn("[Boat] {} could not be built: {}", boat.name, ex.what());
        return finish_boat(cs, client_key, "its open could not be built");
    }
    // The deployable goes as the boat comes (the Rowboat's, captured; the
    // Corsair's `close_deployable_on_spawn`, INFERRED).
    if (boat.deployable && (boat.kind == aoc::net::BoatKind::Rowboat || settings.close_deployable_on_spawn)) {
        send_channel_close(cs, cs.addr, client_key, boat.deployable->channel, CloseKept::NotKept);
        boat.deployable.reset();
    }
    const auto opened = send_boat_open(cs, client_key, actor, open.class_path, payload, split, boat.name);
    if (!opened) return finish_boat(cs, client_key, "its open could not be sent");
    boat.ship = opened;
    boat.phase = aoc::net::BoatPhase::Afloat;
    boat.where = boat.spawn_where;
    boat.facing = boat.spawn_yaw;
    // Its other parts, right after the open: every boat's body (the mesh the
    // seat and the attachments hang on, the water shape the helmsman's
    // controller attaches to) and the Corsair's ramps, ladder and ports
    // (`ship_extra_components`).
    const bool deck = boat.kind == aoc::net::BoatKind::Ship && settings.ship_extra_components;
    size_t extra_bunches = 0;
    auto observer_open = std::make_shared<aoc::net::ShipObserverOpen>();
    observer_open->payload = payload;
    observer_open->split = split;
    observer_open->stat_key = open.stat_key;
    observer_open->health = boat.hull_max;
    std::optional<aoc::net::boats::StabledBoatData> stabled_boat;
    if (boat.kind == aoc::net::BoatKind::Ship) {
        stabled_boat = aoc::net::boats::StabledBoatData{boat.owner, boat.record, {}};
        // #1821: its parts, the Sail among them, as the 235 lists them; retail's open carries the same nine (pkt2669).
        if (row && settings.ship_parts) {
            try {
                stabled_boat->parts = boat_vehicle_wire(*row).components;
            } catch (const std::exception& ex) {
                spdlog::warn("[Boat] {}'s parts cannot be written: {}", boat.name, ex.what());
            }
        }
    }
    for (const auto& extras :
         aoc::net::boats::ship_extras_payloads(actor, open.exports, deck, open.stabled_vehicle_component, stabled_boat)) {
        observer_open->extras.push_back(extras);
        if (send_on_mount_channel_with_exports(cs, client_key, boat.ship->channel, extras)) ++extra_bunches;
        else spdlog::warn("[Boat] {}: a bunch of its other parts could not be sent", boat.name);
    }
    spdlog::info("[Boat] {}'s open: exports {} bits, content {}; {} bunch(es) of its other parts{}", boat.name, split,
                 payload.bit_pos() - split, extra_bunches, deck ? " (ramps, ladder, ports)" : "");
    if (boat.kind == aoc::net::BoatKind::Ship && row)
        open_boat_attachments(cs, client_key, *state, boat, *row, attachments, open, observer_open.get());
    // Kept for the other players' views (ShipView, INFERRED): the same open,
    // parts, fish tanks and radar, the ship a SimulatedProxy with no owner in it.
    boat.observer_open = std::move(observer_open);
    boat.maps_at = std::chrono::steady_clock::now();
    stand_ship_hull(boat, client_key);
    if (boat.kind == aoc::net::BoatKind::Ship) {
        cs.ship_radar.next_at = 0.0;
        sync_ship_radar(cs, client_key);
    }
    spdlog::info("[Boat] {} rises at ({:.0f}, {:.0f}, {:.0f}) yaw {:.1f} for {}: {} tank(s), {} weapon(s)", boat.name,
                 boat.spawn_where[0], boat.spawn_where[1], boat.spawn_where[2], boat.spawn_yaw, state->identity.name,
                 boat.tanks.size(), boat.weapons.size());
}

bool GameServer::boat_in_lawless_zone(const aoc::net::CharacterPosition& where) {
    return lawless_zones_ && lawless_zones_->holds(lawless_zoi_at(where[0], where[1], where[2]));
}

void GameServer::hold_boat_in_zone(aoc::net::ActiveBoat& boat, bool held) {
    // Retail's Corsair, both tanks and the radar carry four different guids (docs/lawless-zones.md section 2.2);
    // each Caravel potion launcher carries a Combatant guid of its own as well.
    const auto guid = [held] { return held ? new_commission_guid() : std::array<uint32_t, 4>{}; };
    boat.zone_combatant = guid();
    for (auto& tank : boat.tanks) tank.actor.zone_combatant = guid();
    for (auto& weapon : boat.weapons) weapon.actor.zone_combatant = guid();
}

void GameServer::settle_ship_zones() {
    std::vector<std::string> changed;
    for (auto& [key, cs] : clients_) {
        if (cs.bot || !cs.active_boat) continue;
        auto& boat = *cs.active_boat;
        if (boat.phase != aoc::net::BoatPhase::Afloat || !boat.ship) continue;
        const bool in = boat_in_lawless_zone(boat.where);
        if (in == (boat.zone_combatant != std::array<uint32_t, 4>{})) continue;
        hold_boat_in_zone(boat, in);
        spdlog::info("[Boat] {} {} a lawless zone at ({:.0f}, {:.0f}): its own Combatant {}", boat.name, in ? "enters" : "leaves",
                     boat.where[0], boat.where[1], in ? "is on" : "comes off");
        changed.push_back(key);
    }
    for (const auto& key : changed) refresh_ship_alignment(key, true);
}

void GameServer::open_boat_attachments(ClientState& cs, const std::string& client_key, const aoc::world::CharacterSnapshot& state,
                           aoc::net::ActiveBoat& boat, const aoc::world::boats::StabledVehicle& row,
                           const std::vector<aoc::world::boats::BoatAttachment>& attachments,
                           const aoc::net::boats::ShipOpen& ship, aoc::net::ShipObserverOpen* observer) {
    using aoc::world::boats::BoatAttachment;
    const auto effective = aoc::world::boats::effective_components(row);
    const bool is_caravel = aoc::net::is_caravel_vessel(boat.record, ship.class_path);
    for (const auto& attachment : attachments) {
        const auto held = effective.find(attachment.slot);
        if (held == effective.end()) continue;
        const uint64_t part_item = held->second->item.variant.item_id;
        const auto* tank = boat_catalog().fish_tank_of_part(part_item);
        const bool is_tank = attachment.kind == BoatAttachment::Kind::FishTank;
        if (is_tank && !tank) continue;
        if (attachment.kind == BoatAttachment::Kind::PotionLauncher && !boat_catalog().is_potion_launcher_part(part_item))
            continue;
        if (attachment.kind == BoatAttachment::Kind::Radar && boat_catalog().part(part_item) == nullptr) continue;
        const auto layout = attachment_slot_layout(attachment.slot);
        if (!layout) continue;
        const auto [offset, port] = *layout;
        const char* label = attachment_kind_label(attachment.kind);
        aoc::net::boats::AttachmentOpen open;
        open.kind = attachment.kind;
        open.actor = boat_actor_at(boat.block_base, offset);
        open.ship = ship.actor;
        open.class_path = attachment.class_path;
        open.offset_cm = attachment.offset_cm;
        open.yaw = attachment.yaw;
        open.ship_guid = boat.character_guid;
        open.ship_zone_combatant = boat.zone_combatant;
        open.own_guid = boat_guid_words(random_item_instance_id());
        if (boat.zone_combatant != std::array<uint32_t, 4>{}) open.zone_combatant = new_commission_guid();
        open.ship_name = boat.name;
        const auto anchor = attachment_world_anchor(ship.location, ship.yaw, attachment.offset_cm, is_caravel);
        aoc::protocol::emit::BunchWriter payload;
        size_t split = 0;
        try {
            const auto options = aoc::net::boats::attachment_open_options(open);
            const auto actor_state = aoc::net::boats::attachment_actor_state(open);
            aoc::net::NpcEmitter::build_class_payload(open.class_path, open.actor, anchor[0], anchor[1], anchor[2],
                                                      ship.yaw + attachment.yaw, payload, &split, &actor_state, &options);
        } catch (const std::exception& ex) {
            spdlog::warn("[Boat] {}'s {} could not be built: {}", boat.name, label, ex.what());
            continue;
        }
        auto opened = send_boat_open(cs, client_key, open.actor, open.class_path, payload, split,
                                     boat.name + "'s " + label + " in " +
                                         std::string(aoc::world::boats::equip_slot_name(attachment.slot)));
        if (!opened) continue;
        opened->character_guid = open.own_guid;
        opened->zone_combatant = open.zone_combatant;
        if (is_tank) boat.tanks.push_back({attachment.slot, *opened, tank->max_fish, tank->allowed_sizes_mask});
        else boat.weapons.push_back({attachment.slot, attachment.kind, *opened, {}});
        auto pointed = aoc::protocol::emit::ShipOpenCodec::child_actor(aoc::net::ShipLayout::at(ship.actor, port), open.actor);
        if (boat.ship && !send_on_mount_channel(cs, client_key, boat.ship->channel, pointed))
            spdlog::warn("[Boat] {}: its port could not be pointed at its {}", boat.name, label);
        // The same open and port for the other players' views of the ship: before
        // this, they were shown the hull and never its tanks, radar or launchers.
        if (observer)
            observer->attachments.push_back(
                {open.actor, std::move(payload), split, std::move(pointed),
                 is_tank ? uint16_t{0} : aoc::protocol::emit::MountLinkCodec::kRiderZone});
    }
    (void)state;
}

void GameServer::send_boat_maps(ClientState& cs, const std::string& client_key, aoc::net::ActiveBoat& boat) {
    using aoc::protocol::emit::ShipOpenCodec;
    if (!boat.ship) return;
    const auto& ship = boat.ship->actor;
    const auto owner = boat.owner;
    aoc::protocol::emit::BunchWriter blocks;
    const auto append = [&](const aoc::protocol::emit::BunchWriter& block) {
        blocks.write_bit_range(block.data(), 0, block.bit_pos());
    };
    append(ShipOpenCodec::ic_maps(aoc::net::ShipLayout::at(ship, aoc::net::ShipLayout::kInteractable), 2, owner, false,
                                  true));
    if (boat.kind == aoc::net::BoatKind::Ship && boat_settings().ship_extra_components) {
        const bool is_caravel = aoc::net::is_caravel_vessel(boat.record, boat.ship->class_path);
        if (is_caravel) {
            for (const auto offset : {aoc::net::ShipLayout::kCaravelLadderInteract1,
                                      aoc::net::ShipLayout::kCaravelLadderInteract2})
                append(ShipOpenCodec::ic_maps(aoc::net::ShipLayout::at(ship, offset), 0, owner, true, true));
        } else {
            for (const auto offset : {aoc::net::ShipLayout::kRampInteract1, aoc::net::ShipLayout::kRampInteract2,
                                      aoc::net::ShipLayout::kLadderInteract1})
                append(ShipOpenCodec::ic_maps(aoc::net::ShipLayout::at(ship, offset), 0, owner, true, true));
        }
    }
    if (!send_on_mount_channel(cs, client_key, boat.ship->channel, blocks))
        spdlog::warn("[Boat] {}'s input maps could not be sent", boat.name);
    for (const auto& tank : boat.tanks)
        send_on_mount_channel(cs, client_key, tank.actor.channel,
                              ShipOpenCodec::ic_maps(aoc::net::ShipLayout::at(tank.actor.actor,
                                                                              aoc::net::AttachmentLayout::kInteractable),
                                                     0, owner, true, true));
    for (const auto& weapon : boat.weapons)
        send_on_mount_channel(cs, client_key, weapon.actor.channel,
                              ShipOpenCodec::ic_maps(aoc::net::ShipLayout::at(weapon.actor.actor,
                                                                              aoc::net::AttachmentLayout::kInteractable),
                                                     2, owner, true, true));
}

void GameServer::close_boat_actors(ClientState& cs, const std::string& client_key, const std::string& why) {
    if (!cs.active_boat) return;
    release_ship_gunner(*cs.active_boat, why);   // everyone manning a weapon station, before its channel closes
    if (cs.active_boat->ridden) unboard_boat(cs, client_key, why, false);
    auto& boat = *cs.active_boat;
    // The guest this connection was shown at the helm goes off the ship before its channel closes, as close_ship_view takes a
    // viewer's rider off first: an unseat unboard_boat could not send is tried once more here (the helm is empty by now),
    // and the record goes with the channel either way (docs/boats.md 4.14).
    sync_own_boat_helm(cs, client_key);
    boat.guest_body_shown = 0;
    forget_ship_hull(boat);
    // Other players stop seeing it with it (ShipView, INFERRED).
    if (boat.ship) close_ship_views(boat.ship->actor.ObjectId);
    std::vector<uint32_t> channels;
    if (boat.deployable) channels.push_back(boat.deployable->channel);
    for (const auto& tank : boat.tanks) channels.push_back(tank.actor.channel);
    for (const auto& weapon : boat.weapons) channels.push_back(weapon.actor.channel);
    if (boat.ship) channels.push_back(boat.ship->channel);
    for (const auto channel : channels)
        if (!send_channel_close(cs, cs.addr, client_key, channel, CloseKept::NotKept))
            spdlog::warn("[Boat] {}'s channel {} could not be closed", boat.name, channel);
    spdlog::info("[Boat] {} is gone ({}): {} channel(s) closed, {} of its moves answered", boat.name, why,
                 channels.size(), boat.answered_moves);
    cs.active_boat.reset();
    cs.ship_radar.next_at = 0.0;
}

void GameServer::finish_boat(ClientState& cs, const std::string& client_key, const std::string& why) {
    if (!cs.active_boat) return;
    const auto boat = *cs.active_boat;
    close_boat_actors(cs, client_key, why);
    if (boat.kind != aoc::net::BoatKind::Ship) return;
    const auto state = character_states_.snapshot(client_key);
    if (!state) return;
    if (auto* ships = stabled_ships(cs, *state))
        if (auto* ship = aoc::world::boats::find_ship(*ships, boat.vehicle_guid)) {
            ship->state = aoc::world::boats::CaravanState::Stabled;
            ship->updated_at = synchronized_seconds();
            save_ship(*state, *ship);
        }
}

void GameServer::rowboat_put_away(ClientState& cs, const std::string& client_key, const std::string& why,
                                  const aoc::net::CharacterPosition* rider_place) {
    if (!cs.active_boat) return;
    // `rider_place` is where the teleport put the owner: a guest at the helm is not put down there, but at the boat.
    const bool is_owner = !cs.active_boat->guest_at_helm();
    if (cs.active_boat->ridden) unboard_boat(cs, client_key, why, false, is_owner ? rider_place : nullptr);
    send_reliable_blocks(cs, cs.addr, client_key, kControllerChannel,
                         aoc::protocol::emit::MountLinkCodec::summon_cooldown(world_seconds() + 1.0));
    close_boat_actors(cs, client_key, why);
}

void GameServer::boat_channel_failed(ClientState& cs, const std::string& client_key, uint32_t channel) {
    if (!cs.active_boat) return;
    const auto& boat = *cs.active_boat;
    const bool ours = (boat.ship && boat.ship->channel == channel) || (boat.deployable && boat.deployable->channel == channel) ||
                      std::any_of(boat.weapons.begin(), boat.weapons.end(),
                                  [&](const aoc::net::BoatWeapon& weapon) { return weapon.actor.channel == channel; }) ||
                      std::any_of(boat.tanks.begin(), boat.tanks.end(),
                                  [&](const aoc::net::BoatTank& tank) { return tank.actor.channel == channel; });
    if (!ours) return;
    spdlog::warn("[Boat] The client could not open channel {} of {}; the boat is taken down", channel, boat.name);
    finish_boat(cs, client_key, "the client could not open it");
}

void GameServer::boat_try_recover(ClientState& cs, const std::string& client_key, const aoc::world::CharacterSnapshot& state) {
    const std::string& who = state.identity.name;
    if (!boat_settings().recovery) {
        spdlog::info("[Boat] {} asks to recover their ship (991); off (config/boats.json recovery, INFERRED)", who);
        return;
    }
    if (!cs.active_boat || cs.active_boat->kind != aoc::net::BoatKind::Ship || !cs.active_boat->ship) {
        spdlog::info("[Boat] {} asks to recover a ship with none at sea; ignored", who);
        return;
    }
    const auto decision = boat_action_decision(cs, client_key, aoc::world::boats::ShipAction::RecoverPreview);
    if (!decision.allowed) {
        send_trade_callout(cs, client_key, decision.callout);
        spdlog::info("[Boat] {} asks to recover {}; refused ({})", who, cs.active_boat->name, decision.reason);
        return;
    }
    const auto* vessel = boat_catalog().vessel(cs.active_boat->record);
    if (!vessel || !vessel->recovery_deployable_id) return;
    aoc::items::ItemInstance placeholder;
    placeholder.id = cs.active_boat->vehicle_guid;
    placeholder.variant.item_id = vessel->deed_item_id;
    if (send_deploy_preview(cs, client_key, state, vessel->recovery_deployable_id, placeholder, false,
                            cs.active_boat->vehicle_guid) && cs.boats.pending_deploy)
        cs.boats.pending_deploy->recovery = true;
}

void GameServer::boat_recover_placed(ClientState& cs, const std::string& client_key, const aoc::world::CharacterSnapshot& state,
                         const aoc::protocol::emit::DeployableCodec::Placement& placement) {
    using aoc::protocol::emit::DeployableCodec;
    cs.boats.pending_deploy.reset();
    send_controller_rpc(cs, cs.addr, client_key, DeployableCodec::kClientCleanUpClientDeployPreview,
                        DeployableCodec::cleanup_preview(DeployableCodec::kSuccess));
    if (!cs.active_boat || cs.active_boat->kind != aoc::net::BoatKind::Ship) return;
    const auto& to = placement.has_data ? placement.deployed : placement.target;
    const double dist_cm = boat_ground_distance(cs.active_boat->where, to.location);
    const auto decision = boat_action_decision(cs, client_key, aoc::world::boats::ShipAction::RecoverPlace, dist_cm);
    if (!decision.allowed) {
        send_trade_callout(cs, client_key, decision.callout);
        spdlog::info("[Boat] {} places recovery for {}: refused ({})", state.identity.name, cs.active_boat->name,
                     decision.reason);
        return;
    }
    auto boat = *cs.active_boat;
    close_boat_actors(cs, client_key, "it is recovered");
    boat.forget_actors();   // the new ship actor starts its replicated arrays at key 0 (boat_state.h)
    boat.spawn_where = {to.location[0], to.location[1], to.location[2] + 96.0};
    boat.spawn_at = std::chrono::steady_clock::now();
    boat.phase = aoc::net::BoatPhase::Deploying;
    if (!start_boat_launch(cs, client_key, state, boat)) return;
    spdlog::info("[Boat] {} recovers {} to ({:.0f}, {:.0f}, {:.0f}) (INFERRED 991)", state.identity.name,
                 cs.active_boat->name, to.location[0], to.location[1], to.location[2]);
}

const aoc::world::boats::Vessel* GameServer::active_boat_vessel(const aoc::net::ActiveBoat& boat) {
    if (boat.kind != aoc::net::BoatKind::Ship) return nullptr;
    if (boat.record != 0)
        if (const auto* vessel = boat_catalog().vessel(boat.record)) return vessel;
    return boat.ship ? boat_catalog().vessel_by_class(boat.ship->class_path) : nullptr;
}

bool GameServer::handle_ship_climb_interact(ClientState& cs, const std::string& client_key,
                                const aoc::protocol::emit::HomeAttunementCodec::InteractRequest& request) {
    const auto& target = request.interactable;
    const auto* boat = deck_ship_of(target.ObjectId, target.ServerId, target.Randomizer);
    const auto* vessel = boat ? active_boat_vessel(*boat) : nullptr;
    if (!boat || !boat->ship || !vessel || !vessel->has_climb_splines) return false;
    const auto part = aoc::net::ship_part_of(boat->ship->actor, target.ObjectId, target.ServerId, target.Randomizer);
    const auto* climb = part ? aoc::net::ship_climb_by_interactable(*part) : nullptr;
    if (!climb) return false;
    if (request.zone_id.value_or(0) != 0 || cs.phase < ClientState::CONNECTED || !cs.world_bootstrap_complete ||
        !boat_settings().ship_extra_components || !ship_known_to(cs, *boat) ||
        !cs.position_current || !aoc::net::valid_character_position(*cs.position_current)) return true;
    const auto state = character_states_.snapshot(client_key);
    const auto now = std::chrono::steady_clock::now();
    if (!state || state->dead || now < cs.animation_free_at ||
        (cs.active_mount && cs.active_mount->ridden) || cs.at_a_boat_helm()) return true;
    const auto& effects = state->all_effects.empty() ? state->status_effects : state->all_effects;
    uint32_t control_flags = 0;
    for (const auto& effect : effects) {
        if (effect.expires <= now) continue;
        if (const auto* control = aoc::world::own_crowd_control(effect, effect_records(), crowd_control_records()))
            control_flags |= control->applied_status;
    }
    // Native protocol-ref/protocol-ref: movement1 and abilities4 together, or displacement32; a root alone permits climbing.
    if ((control_flags & 5) == 5 || (control_flags & 32) != 0 || aoc::world::standing_lock(effects, now)) return true;
    // GetInteractionLocation protocol-ref composes the ICD point with the actor root, not the mesh's Hull socket.
    const auto point = aoc::net::deck_world_point_below(boat->where, boat->facing, climb->interaction_point, 0.0);
    const auto& from = *cs.position_current;
    const double distance = std::hypot(from[0] - point[0], from[1] - point[1], from[2] - point[2]);
    if (distance > climb->radius_cm ||
        !sight_answer(sight_player_id(client_key), from.data(), boat->ship->actor.ObjectId, point.data(),
                      0.0, false, false, now)) return true;
    aoc::protocol::emit::BunchWriter parameters;
    parameters.write_bit(1); // ClientStartClimbing has one object parameter (native exec protocol-ref).
    const auto spline = aoc::net::ShipLayout::at(boat->ship->actor, climb->spline_part);
    aoc::protocol::emit::write_intrepid_guid(parameters, spline);
    if (send_pawn_rpc(cs, cs.addr, client_key, pawn_field("ClientStartClimbing"), parameters)) {
        cs.ship_climb_spline = spline;
        forget_breath_head(cs);
    }
    return true;
}

bool GameServer::handle_boat_interact(ClientState& cs, const std::string& client_key,
                          const aoc::protocol::emit::HomeAttunementCodec::InteractRequest& request) {
    if (handle_ship_climb_interact(cs, client_key, request)) return true;
    if (const auto tank = find_tank_by_interactable(request.interactable)) {
        open_fish_tank(cs, client_key, *tank);
        return true;
    }
    const auto& target = request.interactable;
    const auto same = [&](const aoc::protocol::emit::FIntrepidNetworkGUID& guid) {
        return guid.ObjectId == target.ObjectId && guid.ServerId == target.ServerId && guid.Randomizer == target.Randomizer;
    };
    const uint16_t zone = request.zone_id.value_or(aoc::protocol::emit::MountLinkCodec::kRiderZone);
    // A ship's radar station, the owner's or the owner's party's (docs/boats.md 4.16, #1785).
    if (handle_radar_interact(cs, client_key, target, zone)) return true;
    // Whether the helm of `boat` answers this interaction: in the rider zone, on a boat that is afloat and not docked.
    // Who may take it is `board_boat`'s: a taken helm, an Individual Rowboat, the dead.
    const auto helm_answers = [&](const aoc::net::ActiveBoat& boat) {
        spdlog::info("[Boat] {} interacts with {}'s helm in zone {}", client_key, boat.name, zone);
        if (zone != aoc::protocol::emit::MountLinkCodec::kRiderZone) return false;
        if (boat.phase != aoc::net::BoatPhase::Afloat || boat.docked) {
            spdlog::info("[Boat] {} is {}; nobody takes its helm", boat.name, boat.docked ? "docked" : "not afloat");
            return false;
        }
        return true;
    };
    if (cs.active_boat) {
        auto& boat = *cs.active_boat;
        if (boat.ship && same(aoc::net::ShipLayout::at(boat.ship->actor, aoc::net::ShipLayout::kInteractable))) {
            if (helm_answers(boat)) board_boat(cs, client_key, zone, cs, client_key);
            return true;
        }
    }
    // Route interaction on another player's Rowboat helm (found via viewer's ship views, ship_views.cpp)
    for (auto& [owner_key, owner_cs] : clients_) {
        if (owner_key == client_key || !owner_cs.active_boat || !owner_cs.active_boat->ship) continue;
        auto& boat = *owner_cs.active_boat;
        if (!same(aoc::net::ShipLayout::at(boat.ship->actor, aoc::net::ShipLayout::kInteractable))) continue;
        const auto view_it = cs.ship_views.find(boat.ship->actor.ObjectId);
        if (view_it == cs.ship_views.end() || !view_it->second.known(boat.block_base)) return false;
        // Only a Rowboat deployed with Public ride takes a guest (a ship's helm is its owner's alone).
        if (helm_answers(boat) && boat.kind == aoc::net::BoatKind::Rowboat)
            board_boat(cs, client_key, zone, owner_cs, owner_key);
        return true;
    }
    return false;
}

void GameServer::board_boat(ClientState& cs, const std::string& client_key, uint16_t zone, ClientState& owner_cs,
                            const std::string& owner_key) {
    namespace emit = aoc::protocol::emit;
    using emit::ShipOpenCodec;
    if (!owner_cs.active_boat || !owner_cs.active_boat->ship || owner_cs.active_boat->ridden) return;
    const auto state = character_states_.snapshot(client_key);
    if (!state) return;
    if (refused_while_dead(cs, client_key, "take a boat's helm")) return;
    auto& boat = *owner_cs.active_boat;
    if (boat.kind == aoc::net::BoatKind::Rowboat && !boat.public_ride && boat.owner != boat_guid_words(state->identity.id)) {
        spdlog::info("[Boat] {} is {}'s, not {}'s; refused", boat.name, boat.name, state->identity.name);
        return;
    }
    if (cs.active_mount && cs.active_mount->ridden) dismount_mount(cs, client_key, "the player takes a boat's helm");
    // A trade wagon's driver gets off it too (docs/caravans.md M7.2): one vehicle at a time, as with a mount.
    if (caravans_.drives_a_wagon(client_key)) caravans_.dismount(cs, client_key, "the player takes a boat's helm");
    if (cs.at_a_boat_helm() || cs.manning) {
        boat_dismount(cs, client_key, "the player takes a boat's helm");
    }
    end_rest(cs, cs.addr, client_key, "took a boat's helm");
    const bool is_owner = (client_key == owner_key);
    const uint32_t rider_boat_channel = is_owner
        ? boat.ship->channel
        : cs.population_channels.channel_of(boat.ship->actor.ObjectId);
    const auto& catalog = boat_catalog();
    const auto& ship = boat.ship->actor;
    const auto part = [&](uint64_t offset) { return aoc::net::ShipLayout::at(ship, offset); };
    const auto rider = pawn_reference(client_key);
    const emit::FIntrepidNetworkGUID rider_guid{rider.object_id, rider.server_id, rider.randomizer};
    std::vector<std::pair<int32_t, uint64_t>> bar;
    std::vector<uint64_t> abilities;
    std::string socket = "MountSocket";
    std::map<std::string, double> owner_stats;
    if (boat.kind == aoc::net::BoatKind::Rowboat) {
        const auto& rowboat = *catalog.rowboat();
        bar = rowboat.vehicle_bar;
        abilities = rowboat.records_to_load;
        if (rowboat.rider && !rowboat.rider->socket.empty()) socket = rowboat.rider->socket;
        for (const char* name : {"Naval_SailAcceleration", "Naval_RotationRateDegrees", "Naval_SailSpeedBackwards"})
            if (rowboat.stats.count(name)) owner_stats[name] = rowboat.stats.at(name);
    } else if (const auto* vessel = catalog.vessel(boat.record)) {
        const auto& wire = boat_wire_vessel(*vessel);
        bar = wire.vehicle_bar;
        abilities = wire.records_to_load;
        if (wire.rider && !wire.rider->socket.empty()) socket = wire.rider->socket;
        const aoc::world::boats::StabledVehicle* row = nullptr;
        if (auto* ships = stabled_ships(cs, *state)) row = aoc::world::boats::find_ship(*ships, boat.vehicle_guid);
        for (const char* name : {"Naval_SailAcceleration", "Naval_RotationRateDegrees", "Naval_SailSpeedBackwards"}) {
            if (row)
                owner_stats[name] = aoc::world::boats::ship_stat(*vessel, *row, name,
                                                                 [this](uint64_t id, uint32_t q, const std::string& s) {
                                                                     return boat_part_stat(id, q, s);
                                                                 });
            else if (vessel->stats.count(name))
                owner_stats[name] = vessel->stats.at(name);
        }
    }
    owner_stats["Naval_CargoCapacityHeight"] = 1;
    owner_stats["Naval_CargoCapacityWidth"] = 1;
    owner_stats["Power"] = 1;
    // 1. ClientRestart: the controller possesses the boat.
    const auto restart = aoc::wire::client_restart_parameters(ship.ObjectId, ship.ServerId, ship.Randomizer);
    emit::BunchWriter parameters;
    parameters.write_bit_range(restart.data(), 0, kClientRestartParameterBits);
    if (!send_controller_rpc(cs, cs.addr, client_key, kClientRestartField, parameters))
        spdlog::warn("[Boat] {} could not be given control of {}", state->identity.name, boat.name);
    // 2. The camera, 3-4. the boat's bar: Vehicle and Mount entries cleared,
    // then its abilities as the Vehicle instigator's.
    send_camera_mode(cs, client_key);
    using emit::ActionbarCodec;
    if (kClientClearActionbars)
        send_controller_rpc(cs, cs.addr, client_key, kClientClearActionbars,
                            ActionbarCodec::clear_for_instigators(
                                {ActionbarCodec::kInstigatorVehicle, ActionbarCodec::kInstigatorMount},
                                ActionbarCodec::kVehicleBar));
    std::vector<emit::ActionbarSlot> slots;
    for (const auto& [index, ability] : bar) {
        emit::ActionbarSlot slot;
        slot.bank = ActionbarCodec::kVehicleBar;
        slot.slot = index;
        slot.use_type = 1;
        slot.instigator = ActionbarCodec::kInstigatorVehicle;
        slot.ability_id = ability;
        slots.push_back(slot);
    }
    if (!slots.empty() &&
        !send_controller_rpc(cs, cs.addr, client_key, kClientReceiveActionbar, ActionbarCodec::slot_payload(slots, false)))
        spdlog::warn("[Boat] {}'s bar could not be sent", boat.name);
    // 5. The climb into the seat, played by the helm for its rider.
    {
        emit::BunchWriter animation;
        animation.write_bit(1);
        animation.write_uint64(rider.object_id);
        animation.write_uint32(rider.server_id);
        animation.write_uint32(rider.randomizer);
        animation.write_bit(1);
        animation.write_uint16(zone);
        if (!send_component_rpc(cs, cs.addr, client_key, rider_boat_channel, part(aoc::net::ShipLayout::kInteractable),
                                kInteractionAnimation, emit::MountLinkCodec::kInteractableFields, animation))
            spdlog::warn("[Boat] The climb onto {} could not be sent", boat.name);
    }
    // 6. Driven by this connection: AutonomousProxy, its Owner, PlayerState
    // and Controller.
    const auto player = allocate_player_block(client_key);
    const auto controller = actor_reference(player.player_controller);
    const auto player_state = actor_reference(player.player_state);
    send_on_mount_channel(cs, client_key, rider_boat_channel,
                          ShipOpenCodec::driven_by(2, {controller.object_id, controller.server_id, controller.randomizer},
                                                   {player_state.object_id, player_state.server_id,
                                                    player_state.randomizer}));
    // 7. Its rider (RiderPtr at InteractInfo +6, ShipLayout's as MountLayout's).
    send_on_mount_channel(cs, client_key, rider_boat_channel, aoc::net::NpcEmitter::rider_block(ship, rider_guid));
    // (A guest's owner is told of the rider as every other viewer of the ship is, by the body their client holds: the
    // guest's own pawn GUID, `rider_guid`, is not one it has. `sync_own_boat_helm`, below and every pass.)
    // 8. Its abilities known.
    if (!abilities.empty())
        send_on_mount_channel(cs, client_key, rider_boat_channel,
                              emit::AbilityComponentCodec::known_abilities_block_at(part(aoc::net::ShipLayout::kAbility),
                                                                                    abilities));
    // 9. Its owner sheet: the naval rows the client sails by (docs/boats.md
    // 5.5 #9; a ship that does not move is the first thing to check here).
    if (boat_settings().owner_stats == "naval" && (!boat.owner_stat_key || (!is_owner && rider_boat_channel))) {
        std::vector<ShipOpenCodec::StatRow> rows;
        uint32_t id = 0;
        for (const auto& [name, value] : owner_stats)
            if (const auto stat = catalog.ids().stat(name)) rows.push_back({++id, stat, static_cast<float>(value)});
        const bool new_key = !boat.owner_stat_key;
        if (new_key) boat.owner_stat_key = 1;
        const auto stat_block = ShipOpenCodec::delta_block(part(aoc::net::ShipLayout::kStats),
                                                          ShipOpenCodec::stat_rows(ShipOpenCodec::kOwnerStats,
                                                                                   boat.owner_stat_key, 0, rows));
        if (new_key) {
            if (!send_on_mount_channel(owner_cs, owner_key, boat.ship->channel, stat_block))
                spdlog::warn("[Boat] {}'s owner sheet could not be sent", boat.name);
            std::string listed;
            for (const auto& row : rows) listed += fmt::format("{}{:#x} {:.1f}", listed.empty() ? "" : ", ", row.stat, row.value);
            spdlog::info("[Boat] {}'s owner sheet: {}", boat.name, listed);
        }
        if (!is_owner && rider_boat_channel) {
            send_on_mount_channel(cs, client_key, rider_boat_channel, stat_block);
        }
    }
    // 10. Its ride input taken.
    const auto ride_taken = ShipOpenCodec::ride_input_taken(
        part(aoc::net::ShipLayout::kInteractable), zone, rider_guid,
        boat.public_ride ? std::optional<std::vector<std::array<uint32_t, 4>>>(std::vector<std::array<uint32_t, 4>>{{}})
                         : std::nullopt);
    send_on_mount_channel(cs, client_key, rider_boat_channel, ride_taken);
    // 11. The controller on the boat's water shape, its Pawn the boat.
    {
        const auto water = part(aoc::net::ShipLayout::kWaterShape);
        const auto drives = emit::MountLinkCodec::controller_drives(
            {ship.ObjectId, ship.ServerId, ship.Randomizer}, {water.ObjectId, water.ServerId, water.Randomizer},
            {ship.ObjectId, ship.ServerId, ship.Randomizer});
        if (!send_reliable_blocks(cs, cs.addr, client_key, kControllerChannel, drives))
            spdlog::warn("[Boat] {} could not be attached to {}", state->identity.name, boat.name);
    }
    // 13. Only now the rider's own seat, on the boat's mesh, and 14. MountPtr.
    const auto mesh = part(aoc::net::ShipLayout::kMesh);
    if (!send_pawn_blocks(cs, cs.addr, client_key,
                          emit::MountLinkCodec::seated_on(ship.ObjectId, ship.ServerId, ship.Randomizer, socket,
                                                          {mesh.ObjectId, mesh.ServerId, mesh.Randomizer}, zone)))
        spdlog::warn("[Boat] The seat on {} could not be sent", boat.name);
    boat.rider_socket = socket;   // the seat other players are shown (ShipView)
    boat.ride_zone = zone;
    // The seat clears the rider's Controller: its Owner keeps the pawn's
    // server RPCs flowing at the helm, as ride_mount says it again (8b there).
    if (!send_pawn_blocks(cs, cs.addr, client_key, emit::MountLinkCodec::owned_by(controller)))
        spdlog::warn("[Boat] {}'s pawn could not be kept its controller's", state->identity.name);
    if (!send_pawn_blocks(cs, cs.addr, client_key,
                          emit::MountLinkCodec::mounted(interact_info_guid(client_key), ship.ObjectId, ship.ServerId,
                                                        ship.Randomizer)))
        spdlog::warn("[Boat] The boat link of {} could not be sent", state->identity.name);
    if (is_owner) {
        boat.seat_owner();
    } else {
        boat.seat_guest(client_key, state->identity.id);
        // By name: the channel is the one this connection holds the boat on (rider_boat_channel, a population channel),
        // which the owner's key before it once pushed into the wrong field (the old `boat_actor_id`).
        cs.riding_boat = ClientState::RiddenBoat{.owner_key = owner_key, .channel = rider_boat_channel};
        // The owner's own client is shown the guest by the body it holds (ship_views.cpp), not by `rider`.
        sync_own_boat_helm(owner_cs, owner_key);
    }
    cs.deck_stepped_off = true;
    cs.moves.deck.reset();
    forget_breath_head(cs);
    cs.moves.velocity = {};
    cs.moves.acceleration = {};
    cs.moves.input = 0;
    spdlog::info("[Boat] {} takes {}'s helm (zone {}, socket {}): {} ability(ies) on the bar", state->identity.name,
                 boat.name, zone, socket, slots.size());
}

// `owner_key` is a copy, never a reference: a guest's callers pass `cs.riding_boat->owner_key`, and the guest's
// `riding_boat` is reset below, before this function has done with the key.
void GameServer::unboard_boat(ClientState& owner_cs, std::string owner_key, const std::string& why, bool docked,
                              const aoc::net::CharacterPosition* place) {
    namespace emit = aoc::protocol::emit;
    if (!owner_cs.active_boat || !owner_cs.active_boat->ridden || !owner_cs.active_boat->ship) {
        if (owner_cs.active_boat) owner_cs.active_boat->clear_helm();
        return;
    }
    auto& boat = *owner_cs.active_boat;
    const auto& ship = boat.ship->actor;
    const std::string rider_key = boat.helmsman_key(owner_key);
    const bool is_owner = !boat.guest_at_helm();
    auto* rider_cs = is_owner ? &owner_cs : clients_.find(rider_key);

    const aoc::net::CharacterPosition at = place ? *place : boat.where;
    const auto* vessel = boat_catalog().vessel(boat.record);
    const auto dismount_offset = vessel && vessel->rider ? vessel->rider->dismount_offset_cm : std::nullopt;
    const aoc::net::CharacterPosition detach_at = place
        ? aoc::net::CharacterPosition{(*place)[0], (*place)[1], (*place)[2] + emit::MountLinkCodec::kRiderSeatHeightCm}
        : aoc::net::ship_helm_dismount_point(boat.where, boat.facing, dismount_offset);
    // What a connection that was shown the helm's driver is sent when the driver leaves, on the channel it holds the
    // ship on: nobody rides, nobody drives, the ship at rest where it is (`as_docked`: in its docked state), and the
    // helm's interaction as it was deployed, Public or the owner's alone.
    const auto close_out = [&](ClientState& conn, const std::string& key, uint32_t channel, bool as_docked) {
        send_on_mount_channel(conn, key, channel, aoc::net::NpcEmitter::rider_block(ship, {}));
        if (as_docked) {
            emit::BunchWriter block;
            const auto properties = emit::ShipOpenCodec::docked_state(at, boat.facing, static_cast<float>(world_seconds()));
            block.write_bit(1);
            block.write_bit(1);
            block.write_sip(properties.bit_pos());
            block.write_bit_range(properties.data(), 0, properties.bit_pos());
            send_on_mount_channel(conn, key, channel, block);
        } else {
            send_on_mount_channel(conn, key, channel, emit::ShipOpenCodec::driven_by(1, {}, {}));
            send_on_mount_channel(conn, key, channel,
                                  aoc::net::NpcEmitter::movement_update(boat.where[0], boat.where[1], boat.where[2], boat.facing, 0, 0, 0, false,
                                                                        static_cast<float>(world_seconds()), uint8_t{0}));
        }
        const auto ic = aoc::net::ShipLayout::at(ship, aoc::net::ShipLayout::kInteractable);
        send_on_mount_channel(conn, key, channel,
                              emit::MountLinkCodec::interaction_state(
                                  {ic.ObjectId, ic.ServerId, ic.Randomizer}, emit::MountLinkCodec::kRiderZone,
                                  boat.public_ride ? emit::MountLinkCodec::kPublicInteraction
                                                   : emit::MountLinkCodec::kIndividualInteractionOnly,
                                  boat.public_ride ? std::nullopt : std::optional<std::array<uint32_t, 4>>(boat.owner)));
    };
    if (rider_cs) {
        const auto rider = pawn_reference(rider_key);
        const auto restart = aoc::wire::client_restart_parameters(rider.object_id, rider.server_id, rider.randomizer);
        emit::BunchWriter parameters;
        parameters.write_bit_range(restart.data(), 0, kClientRestartParameterBits);
        if (!send_controller_rpc(*rider_cs, rider_cs->addr, rider_key, kClientRestartField, parameters))
            spdlog::warn("[Boat] {} could not be given its own character back", rider_key);
        send_camera_mode(*rider_cs, rider_key);
        const auto player = allocate_player_block(rider_key);
        const auto controller = actor_reference(player.player_controller);
        const auto player_state = actor_reference(player.player_state);
        send_reliable_blocks(*rider_cs, rider_cs->addr, rider_key, kControllerChannel,
                             emit::MountLinkCodec::controller_drives({rider.object_id, rider.server_id, rider.randomizer}, {},
                                                                     {rider.object_id, rider.server_id, rider.randomizer}));
        if (!send_pawn_blocks(*rider_cs, rider_cs->addr, rider_key,
                              emit::MountLinkCodec::unseated(detach_at[0], detach_at[1], detach_at[2],
                                                             boat.facing, controller, player_state)))
            spdlog::warn("[Boat] {} could not be taken off the seat", rider_key);
        send_pawn_blocks(*rider_cs, rider_cs->addr, rider_key, emit::MountLinkCodec::mounted(interact_info_guid(rider_key), 0, 0, 0));
        if (!is_owner) {
            // The guest's vehicle bar goes with its seat. The owner's own ride sends what it always did, no clear on the
            // way off: nothing cited shows retail sending one when the owner leaves the helm (docs/boats.md 4.9).
            if (kClientClearActionbars) {
                send_controller_rpc(*rider_cs, rider_cs->addr, rider_key, kClientClearActionbars,
                                    emit::ActionbarCodec::clear_for_instigators(
                                        {emit::ActionbarCodec::kInstigatorVehicle, emit::ActionbarCodec::kInstigatorMount},
                                        emit::ActionbarCodec::kVehicleBar));
            }
            const uint32_t rider_boat_channel = rider_cs->riding_boat
                ? rider_cs->riding_boat->channel
                : rider_cs->population_channels.channel_of(ship.ObjectId);
            // A guest sails a Rowboat, which never docks (`boat_dock`): its close-out is never the docked one.
            if (rider_boat_channel) close_out(*rider_cs, rider_key, rider_boat_channel, false);
            rider_cs->riding_boat.reset();
        }
    }

    close_out(owner_cs, owner_key, boat.ship->channel, docked);

    // The guest the owner's client was shown at the helm is taken off the way any viewer's is (ship_views.cpp), at the
    // place they were put down: the body that client holds, not the guest's own pawn.
    boat.clear_helm();
    sync_own_boat_helm(owner_cs, owner_key, &at);
    spdlog::info("[Boat] {} leaves {}'s helm at ({:.0f}, {:.0f}, {:.0f}){}: {}", rider_key, boat.name, detach_at[0], detach_at[1], detach_at[2],
                 docked ? ", docked" : "", why);
}

void GameServer::guest_leaves_helm(ClientState& guest, const std::string& why, const aoc::net::CharacterPosition* place) {
    auto* owner_cs = clients_.find(guest.riding_boat->owner_key);
    if (!owner_cs) {
        guest.riding_boat.reset();
        return;
    }
    unboard_boat(*owner_cs, guest.riding_boat->owner_key, why, false, place);
}

bool GameServer::boat_dismount(ClientState& cs, const std::string& client_key, const std::string& why) {
    if (cs.manning) {   // a radar station's seat first: its gunner sits at no helm (docs/boats.md 4.16)
        leave_ship_weapon(cs, client_key, why);
        return true;
    }
    if (cs.riding_boat) {
        guest_leaves_helm(cs, why);
        return true;
    }
    // Only the owner at their own helm: a guest sailing their Rowboat is not theirs to get off (the guest's own button
    // is the `riding_boat` branch above), and the owner's dismount finds nothing ridden, which leaves it to the mount.
    if (!cs.active_boat || !cs.active_boat->owner_at_helm()) return false;
    unboard_boat(cs, client_key, why, false);
    return true;
}

bool GameServer::handle_boat_component_rpc(ClientState& cs, const std::string& client_key, uint32_t channel, const uint8_t* data,
                               size_t data_len, size_t pos, size_t end) {
    // The radar station this connection mans, on the channel it holds the station on (docs/boats.md 4.16).
    if (handle_ship_weapon_rpc(cs, client_key, channel, data, data_len, pos, end)) return true;
    if (!cs.active_boat || !cs.active_boat->ship || cs.active_boat->ship->channel != channel) return false;
    // The block's header is read the way every component handler reads it (aoc::net::rpc::read_component_call: the
    // lengths compared by subtraction, so a crafted SIP cannot wrap), the field indices are the net function table's
    // (kServerTriggerAbility, kRequestHitVerification) and the trigger's record is read as the wagons' is.
    const auto call = aoc::net::rpc::read_component_call(data, data_len, pos, end, kAbilityComponentFieldMax);
    if (!call) return false;
    auto& boat = *cs.active_boat;
    if (call->object_id != aoc::net::ShipLayout::at(boat.ship->actor, aoc::net::ShipLayout::kAbility).ObjectId) {
        spdlog::info("[Boat] {} sent a block on {}'s part {:#x}; nothing here answers it", client_key, boat.name,
                     call->object_id);
        return false;
    }
    if (call->field == kRequestHitVerification) return true;
    std::optional<uint64_t> record;
    if (call->field == kServerTriggerAbility) record = aoc::net::rpc::read_triggered_ability(data, data_len, *call, end);
    if (!record) {
        spdlog::info("[Boat] {} sent field {} on {}'s AbilityComponent ({} bits); nothing here answers it", client_key,
                     call->field, boat.name, call->parameter_bits);
        return true;
    }
    const auto& ids = boat_catalog().ids();
    if (*record == ids.drop_anchor) boat_anchor(cs, client_key, true);
    else if (*record == ids.raise_anchor) boat_anchor(cs, client_key, false);
    else if (*record == ids.dock) boat_dock(cs, client_key, false);
    else if (*record == ids.turn_in) boat_dock(cs, client_key, true);
    else if (*record == ids.recovery) {
        if (const auto state = character_states_.snapshot(client_key)) boat_try_recover(cs, client_key, *state);
    } else
        spdlog::info("[Boat] {} triggered {:#x} on {}, which has no rule here", client_key, *record, boat.name);
    return true;
}

void GameServer::boat_anchor(ClientState& cs, const std::string& client_key, bool drop) {
    using aoc::protocol::emit::ShipOpenCodec;
    auto& boat = *cs.active_boat;
    if (drop == boat.anchored) {
        spdlog::info("[Boat] {} {} the anchor of {}, which is {} already; ignored", client_key, drop ? "drops" : "raises",
                     boat.name, drop ? "anchored" : "free");
        return;
    }
    const auto& ids = boat_catalog().ids();
    const auto& ship = boat.ship->actor;
    const double now = synchronized_seconds();
    // The cooldown: the next item of the array.
    const auto cooldown_base = boat.cooldown_key;
    const auto item = ++boat.cooldown_item;
    const auto cooldown = ShipOpenCodec::cooldown(++boat.cooldown_key, static_cast<int32_t>(cooldown_base), item,
                                                  drop ? ids.drop_anchor : ids.raise_anchor, now, 1.0);
    // The sheet: MoveSpeedMult, and the Anchored effect with it.
    aoc::protocol::emit::BunchWriter stats;
    const auto stat_base = boat.everyone_stat_key;
    const auto speed = ShipOpenCodec::stat_rows(ShipOpenCodec::kEveryoneStats, ++boat.everyone_stat_key,
                                                static_cast<int32_t>(stat_base),
                                                {{aoc::net::boats::kMoveSpeedMultRow, aoc::net::boats::kMoveSpeedMultStat,
                                                  drop ? 0.0f : 1.0f}});
    stats.write_bit_range(speed.data(), 0, speed.bit_pos());
    const auto effects_base = boat.effects_key;
    if (drop) {
        boat.anchored_item = ++boat.effect_item;
        const auto added = ShipOpenCodec::effect_added(++boat.effects_key, static_cast<int32_t>(effects_base),
                                                       boat.anchored_item, boat.next_effect_id++, ids.anchored_effect, now,
                                                       boat.character_guid);
        stats.write_bit_range(added.data(), 0, added.bit_pos());
    } else if (boat.anchored_item) {
        boat.effects_key += 2;
        const auto removed = ShipOpenCodec::effect_removed(boat.effects_key, static_cast<int32_t>(effects_base),
                                                           boat.anchored_item);
        stats.write_bit_range(removed.data(), 0, removed.bit_pos());
        boat.anchored_item = 0;
    }
    bool sent = send_on_mount_channel(cs, client_key, boat.ship->channel,
                                      ShipOpenCodec::delta_block(aoc::net::ShipLayout::at(ship, aoc::net::ShipLayout::kAbility),
                                                                 cooldown));
    sent = send_on_mount_channel(cs, client_key, boat.ship->channel,
                                 ShipOpenCodec::delta_block(aoc::net::ShipLayout::at(ship, aoc::net::ShipLayout::kStats),
                                                            stats)) && sent;
    boat.cooldowns_ending.emplace_back(std::chrono::steady_clock::now() + std::chrono::seconds(1), item);
    boat.anchored = drop;
    spdlog::info("[Boat] {} {} the anchor of {}{}", client_key, drop ? "drops" : "raises", boat.name,
                 sent ? "" : " (a block could not be sent)");
}

bool GameServer::boat_in_shallow_water(const aoc::net::ActiveBoat& boat) {
    const auto* water = water_volumes();
    const auto* vessel = active_boat_vessel(boat);
    if (!water || !boat.ship || !vessel || !(vessel->water_shape_half_height_cm > 0.0) ||
        !(vessel->max_docking_depth_cm > 0.0)) return false;
    const double half_height_cm = vessel->water_shape_half_height_cm;
    const double max_depth_cm = vessel->max_docking_depth_cm;
    const auto& at = boat.where;
    const auto surface = water->surface_at(at[0], at[1], at[2] + half_height_cm, {2 * half_height_cm, 0});
    if (!surface) return false;
    const double bottom = surface->surface_z - max_depth_cm;
    const auto floor = aoc::world::water_floor_at(terrain(), &node_platforms(), at[0], at[1]);
    if (floor && *floor <= surface->surface_z && *floor >= bottom) return true;
    const double from[3] = {at[0], at[1], surface->surface_z};
    const double to[3] = {at[0], at[1], bottom};
    return structures().segment(from, to).has_value();
}

void GameServer::boat_dock(ClientState& cs, const std::string& client_key, bool turn_in) {
    const auto state = character_states_.snapshot(client_key);
    if (!state) return;
    auto& boat = *cs.active_boat;
    const auto& settings = boat_settings();
    const std::string& who = state->identity.name;
    const char* what = turn_in ? "turns in" : "docks";
    if (boat.kind != aoc::net::BoatKind::Ship) {
        spdlog::info("[Boat] {} {} the Rowboat, which neither docks nor turns in; ignored", who, what);
        return;
    }
    if (boat.phase != aoc::net::BoatPhase::Afloat || !boat.ship || boat.docked) return;
    if (turn_in && !settings.turn_in) {
        spdlog::info("[Boat] {} turns in {}; off (config/boats.json turn_in, INFERRED)", who, boat.name);
        return;
    }
    const auto decision = boat_action_decision(
        cs, client_key, turn_in ? aoc::world::boats::ShipAction::TurnIn : aoc::world::boats::ShipAction::Dock);
    if (!decision.allowed) {
        send_trade_callout(cs, client_key, decision.callout);
        spdlog::info("[Boat] {} {} {}: refused ({})", who, what, boat.name, decision.reason);
        return;
    }
    const auto* harbor = boat_catalog().harbor_near(boat.where, settings.dock_range_slack_cm);
    if (!harbor && (turn_in || (settings.dock_requires_harbour && !boat_in_shallow_water(boat)))) {
        send_trade_callout(cs, client_key, turn_in ? "You must be near a Harbor to turn in."
                                                 : "Move to shallow water or a Harbor to dock.");
        spdlog::info("[Boat] {} {} {} at ({:.0f}, {:.0f}): refused, no harbour or permitted shallow water", who,
                     what, boat.name, boat.where[0], boat.where[1]);
        return;
    }
    auto* ships = stabled_ships(cs, *state);
    if (!ships) return boat_ships_unread(cs, client_key, who, what);
    auto* ship = aoc::world::boats::find_ship(*ships, boat.vehicle_guid);
    if (!ship) return;
    // FishTank.CanDock (protocol-ref -> protocol-ref) vetoes a tank with any occupied item slot.
    if (!turn_in)
        for (const auto& tank : boat.tanks)
            for (const auto& fish : ship->fish)
                if (fish.tank_slot == tank.slot && fish.slot < (tank.max_fish ? tank.max_fish : 2) &&
                    fish.item.variant.item_id) {
                    send_trade_callout(cs, client_key, "Empty the fish tanks before docking.");
                    return;
                }
    const uint64_t node = harbor ? harbor->node_id : boat.home_node;
    unboard_boat(cs, client_key, std::string(what) + " at " + boat_harbour_words(node), true);
    boat.docked = true;
    boat.phase = aoc::net::BoatPhase::Leaving;
    cs.ship_radar.next_at = 0.0;
    sync_ship_radar(cs, client_key);
    boat.close_at = std::chrono::steady_clock::now() + std::chrono::milliseconds(settings.dock_close_ms);
    ship->state = aoc::world::boats::CaravanState::Stabled;
    ship->home_node = node;
    ship->updated_at = synchronized_seconds();
    save_ship(*state, *ship);
    if (turn_in)
        send_controller_rpc(cs, cs.addr, client_key,
                            aoc::protocol::emit::StabledVehicleCodec::kClientShowStabledVehicleTurnInToast,
                            aoc::protocol::emit::StabledVehicleCodec::turn_in_toast(boat.record));
    spdlog::info("[Boat] {} {} {} at {}: it goes in {} ms, stabled there", who, what, boat.name, boat_harbour_words(node),
                 settings.dock_close_ms);
}

std::optional<GameServer::BoatTankTarget> GameServer::find_tank_by_interactable(
    const aoc::protocol::emit::FIntrepidNetworkGUID& ic) {
    const auto matches = [&](const aoc::net::BoatTank& tank) {
        const auto guid = aoc::net::ShipLayout::at(tank.actor.actor, aoc::net::AttachmentLayout::kInteractable);
        return guid.ObjectId == ic.ObjectId && guid.ServerId == ic.ServerId && guid.Randomizer == ic.Randomizer;
    };
    for (auto& [key, owner] : clients_) {
        if (!owner.active_boat) continue;
        const auto& boat = *owner.active_boat;
        if (boat.phase != aoc::net::BoatPhase::Afloat || boat.docked || !boat.ship) continue;
        for (size_t i = 0; i < boat.tanks.size(); ++i)
            if (matches(boat.tanks[i])) return BoatTankTarget{&boat, &owner, key, owner.char_id, i};
    }
    for (const auto& [char_id, parked] : parked_ships_.all()) {
        const auto& boat = parked.boat;
        if (boat.phase != aoc::net::BoatPhase::Afloat || boat.docked || !boat.ship) continue;
        for (size_t i = 0; i < boat.tanks.size(); ++i)
            if (matches(boat.tanks[i])) return BoatTankTarget{&boat, nullptr, {}, char_id, i};
    }
    return std::nullopt;
}

std::optional<GameServer::BoatTankTarget> GameServer::find_tank_by_storage(uint64_t storage_object_id) {
    if (!storage_object_id) return std::nullopt;
    const auto matches = [&](const aoc::net::BoatTank& tank) {
        return aoc::net::ShipLayout::at(tank.actor.actor, aoc::net::AttachmentLayout::kStorage).ObjectId == storage_object_id;
    };
    for (auto& [key, owner] : clients_) {
        if (!owner.active_boat) continue;
        const auto& boat = *owner.active_boat;
        if (boat.phase != aoc::net::BoatPhase::Afloat || boat.docked || !boat.ship) continue;
        for (size_t i = 0; i < boat.tanks.size(); ++i)
            if (matches(boat.tanks[i])) return BoatTankTarget{&boat, &owner, key, owner.char_id, i};
    }
    for (const auto& [char_id, parked] : parked_ships_.all()) {
        const auto& boat = parked.boat;
        if (boat.phase != aoc::net::BoatPhase::Afloat || boat.docked || !boat.ship) continue;
        for (size_t i = 0; i < boat.tanks.size(); ++i)
            if (matches(boat.tanks[i])) return BoatTankTarget{&boat, nullptr, {}, char_id, i};
    }
    return std::nullopt;
}

bool GameServer::can_access_fish_tank(const std::string& client_key, const aoc::world::CharacterSnapshot& state,
                          const aoc::net::ActiveBoat& boat, const std::string& owner_char_id) const {
    if (boat.owner == boat_guid_words(state.identity.id)) return true;
    if (!owner_char_id.empty() && party_service_.same_group(state.identity.id, owner_char_id)) return true;
    if (lawless_zones_ && lawless_zones_->lawless_at(client_key)) return true;
    return false;
}

aoc::world::boats::StabledVehicle* GameServer::boat_tank_ship_row(const BoatTankTarget& target,
                                                      std::optional<aoc::world::boats::StabledVehicle>& parked_row) {
    if (!target.boat) return nullptr;
    if (target.owner_cs) {
        const auto owner_state = character_states_.snapshot(target.owner_key);
        if (!owner_state) return nullptr;
        auto* ships = stabled_ships(*target.owner_cs, *owner_state);
        return ships ? aoc::world::boats::find_ship(*ships, target.boat->vehicle_guid) : nullptr;
    }
    if (target.owner_char_id.empty()) return nullptr;
    try {
        auto rows = stabled_ship_store().load(target.owner_char_id);
        if (auto* found = aoc::world::boats::find_ship(rows, target.boat->vehicle_guid)) {
            parked_row = std::move(*found);
            return &*parked_row;
        }
    } catch (const std::exception& ex) {
        spdlog::warn("[Boat] Stored ship {} of {} could not be read for tank access: {}", target.boat->vehicle_guid,
                     target.owner_char_id, ex.what());
    }
    return nullptr;
}

aoc::protocol::emit::FishTankCodec::Storage GameServer::boat_tank_storage(const aoc::world::boats::StabledVehicle* ship,
                                                              const aoc::net::BoatTank& tank) {
    aoc::protocol::emit::FishTankCodec::Storage storage;
    storage.capacity = tank.max_fish ? tank.max_fish : 2;
    if (ship)
        for (const auto& fish : ship->fish)
            if (fish.tank_slot == tank.slot && fish.slot < storage.capacity) {
                auto wire = aoc::protocol::emit::ItemInstanceCodec::from_owned(fish.item);
                storage.slots[fish.slot] = std::move(wire);
            }
    return storage;
}

void GameServer::send_fish_tank_storage_to(ClientState& cs, const std::string& client_key, const BoatTankTarget& target,
                               const aoc::world::boats::StabledVehicle* ship) {
    if (!target.boat || target.tank_index >= target.boat->tanks.size()) return;
    const auto& tank = target.boat->tanks[target.tank_index];
    uint32_t channel = 0;
    if (target.owner_cs == &cs) {
        channel = tank.actor.channel;
    } else if (target.boat->ship) {
        const auto view = cs.ship_views.find(target.boat->ship->actor.ObjectId);
        if (view != cs.ship_views.end() && view->second.known(target.boat->block_base)) {
            const auto part = std::find_if(view->second.parts.begin(), view->second.parts.end(),
                                           [&](const aoc::net::ShipPartView& p) {
                                               return p.actor == tank.actor.actor.ObjectId && p.opened;
                                           });
            if (part != view->second.parts.end()) channel = cs.population_channels.channel_of(tank.actor.actor.ObjectId);
        }
    }
    if (!channel) return;
    send_on_mount_channel(cs, client_key, channel,
                          aoc::protocol::emit::FishTankCodec::multicast_block(boat_tank_storage(ship, tank)));
}

void GameServer::broadcast_fish_tank_storage(const BoatTankTarget& target, const aoc::world::boats::StabledVehicle* ship) {
    if (!target.boat || target.tank_index >= target.boat->tanks.size()) return;
    const auto& tank = target.boat->tanks[target.tank_index];
    const auto block = aoc::protocol::emit::FishTankCodec::multicast_block(boat_tank_storage(ship, tank));
    if (target.owner_cs && target.owner_cs->active_boat && &*target.owner_cs->active_boat == target.boat &&
        tank.actor.channel)
        send_on_mount_channel(*target.owner_cs, target.owner_key, tank.actor.channel, block);
    if (!target.boat->ship) return;
    const uint64_t ship_id = target.boat->ship->actor.ObjectId;
    const uint64_t tank_id = tank.actor.actor.ObjectId;
    for (auto& [viewer_key, viewer] : clients_) {
        if (&viewer == target.owner_cs) continue;
        const auto view = viewer.ship_views.find(ship_id);
        if (view == viewer.ship_views.end() || !view->second.known(target.boat->block_base)) continue;
        const bool holds_tank = std::any_of(view->second.parts.begin(), view->second.parts.end(),
                                            [tank_id](const aoc::net::ShipPartView& p) {
                                                return p.actor == tank_id && p.opened;
                                            });
        if (!holds_tank) continue;
        if (const auto channel = viewer.population_channels.channel_of(tank_id))
            send_on_mount_channel(viewer, viewer_key, channel, block);
    }
}

void GameServer::open_fish_tank(ClientState& cs, const std::string& client_key, const BoatTankTarget& target) {
    const auto state = character_states_.snapshot(client_key);
    if (!state || !target.boat || target.tank_index >= target.boat->tanks.size()) return;
    const auto& boat = *target.boat;
    if (!ship_known_to(cs, boat)) return;
    const auto& tank = boat.tanks[target.tank_index];
    if (!boat_settings().fish_tank) {
        spdlog::info("[Boat] {} opens a fish tank of {}; off (config/boats.json fish_tank)", state->identity.name, boat.name);
        return;
    }
    if (!can_access_fish_tank(client_key, *state, boat, target.owner_char_id)) {
        send_trade_callout(cs, client_key, "You don't have permission to access this Fish Holding Tank.");
        return;
    }
    std::optional<aoc::world::boats::StabledVehicle> parked_row;
    const aoc::world::boats::StabledVehicle* ship = boat_tank_ship_row(target, parked_row);
    const auto storage = boat_tank_storage(ship, tank);
    aoc::protocol::emit::BunchWriter parameters;
    try {
        parameters = aoc::protocol::emit::FishTankCodec::open_menu(tank.actor.actor, storage);
    } catch (const std::exception& ex) {
        spdlog::warn("[Boat] {}'s tank cannot be written: {}", boat.name, ex.what());
        return;
    }
    if (!send_controller_rpc(cs, cs.addr, client_key, aoc::protocol::emit::FishTankCodec::kClientOpenSportFishingStorageMenu,
                             parameters))
        spdlog::warn("[Boat] {}'s tank could not be opened for {}", boat.name, state->identity.name);
    spdlog::info("[Boat] {} opens the fish tank in {} of {}: {} of {} held (203, {} bits)", state->identity.name,
                 aoc::world::boats::equip_slot_name(tank.slot), boat.name, storage.slots.size(), storage.capacity,
                 parameters.bit_pos());
}

bool GameServer::boat_storage_event(ClientState& cs, const sockaddr_in& addr, const std::string& client_key,
                        const aoc::world::CharacterSnapshot& state,
                        const aoc::protocol::emit::ItemStorageEventWire& event) {
    if (event.targets.size() != 1) return false;
    const auto into_target = find_tank_by_storage(event.targets[0].storage.ObjectId);
    const auto out_target = find_tank_by_storage(event.source.storage.ObjectId);
    if (!into_target && !out_target) return false;
    const auto& target = into_target ? *into_target : *out_target;
    const auto& boat = *target.boat;
    const auto* into = into_target ? &into_target->boat->tanks[into_target->tank_index] : nullptr;
    const auto* out_of = out_target ? &out_target->boat->tanks[out_target->tank_index] : nullptr;
    const std::string& who = state.identity.name;
    const auto refuse = [&](const std::string& callout, const std::string& why) {
        send_trade_callout(cs, client_key, callout);
        // The client moved the crate already: the back goes out again with
        // the next delivery, and the tank is told what it really holds.
        cs.equipment_restore_sent = false;
        std::optional<aoc::world::boats::StabledVehicle> parked_row;
        const aoc::world::boats::StabledVehicle* row = boat_tank_ship_row(target, parked_row);
        send_fish_tank_storage_to(cs, client_key, target, row);
        spdlog::info("[Boat] {} moves a crate {} a tank of {}: refused -- {}", who, into ? "into" : "out of", boat.name, why);
        return true;
    };
    if (!ship_known_to(cs, boat))
        return refuse("You don't have permission to access this Fish Holding Tank.", "the ship is not known to this client");
    if (!boat_settings().fish_tank) return refuse("The holding tank is closed.", "off (config/boats.json fish_tank)");
    if (!can_access_fish_tank(client_key, state, boat, target.owner_char_id))
        return refuse("You don't have permission to access this Fish Holding Tank.", "not permitted");
    if (event.source.slots.size() != 1 || event.targets[0].slots.size() != 1)
        return refuse("That cannot be moved.", "not one slot to one slot");
    constexpr uint32_t kCargoHold = static_cast<uint32_t>(aoc::items::EquipSlot::CargoHold);
    if (into && event.source.slots[0].slot != kCargoHold)
        return refuse("Only the crate on your back goes in the holding tank.",
                      "from slot " + std::to_string(event.source.slots[0].slot) + ", not the back (53)");
    if (out_of && event.targets[0].slots[0].slot != kCargoHold)
        return refuse("A crate comes out of the holding tank onto your back.",
                      "to slot " + std::to_string(event.targets[0].slots[0].slot) + ", not the back (53)");
    std::optional<aoc::world::boats::StabledVehicle> parked_row;
    auto* ship = boat_tank_ship_row(target, parked_row);
    if (!ship) return refuse("The holding tank could not be read.", "the ship's row is not known");
    std::optional<aoc::items::InventorySnapshot> before;
    try { before = inventory_repository().load(state.identity.id); }
    catch (const std::exception& ex) { return refuse("The holding tank could not be used.", ex.what()); }
    if (!before) return true;
    if (into) {
        const auto back = before->equipment.find(aoc::items::EquipSlot::CargoHold);
        if (back == before->equipment.end()) return refuse("There is no crate on your back.", "nothing in slot 53");
        const auto crate = back->second;
        const uint32_t slot = event.targets[0].slots[0].slot;
        size_t held = 0;
        bool taken = false;
        for (const auto& fish : ship->fish)
            if (fish.tank_slot == into->slot) {
                ++held;
                taken = taken || fish.slot == slot;
            }
        const aoc::world::boats::FishTank limits{0, "", into->max_fish, into->sizes_mask, ""};
        if (const auto refusal = aoc::world::boats::tank_refusal(
                limits, held, aoc::world::boats::fish_size_bit(boat_item_record_name(crate.variant.item_id)),
                boat_settings().fish_tank_allow_titanic))
            return refuse(*refusal, "the tank refuses " + item_display_name(crate.variant.item_id));
        if (taken || slot >= into->max_fish) return refuse("That slot is taken.", "tank slot " + std::to_string(slot));
        // The crate leaves the back and the tank's row takes it in ONE transaction (the removal's inventory save, the
        // ship's row as its companion): a failed write neither loses the crate nor leaves it on the back and in the
        // tank. The list takes the staged ship only after the commit.
        auto staged = *ship;
        staged.fish.push_back({into->slot, slot, crate});
        staged.updated_at = synchronized_seconds();
        aoc::items::InventorySnapshot after;
        try {
            postgres_inventory().with_companion(
                [&](aoc::storage::pg::Session& session) { aoc::storage::pg::StabledShipStore::save(session, staged); },
                [&] {
                    postgres_inventory().with_reason({aoc::storage::pg::ItemReason::VehicleCargo}, [&] {
                        after = equipment_service().remove_item(state.identity.id, state.identity.class_name,
                                                                kBackpackStorage.capacity, crate.id);
                    });
                });
        } catch (const std::exception& ex) {
            boat_reread(cs, state);
            if (target.owner_cs && target.owner_cs != &cs) target.owner_cs->boats.stabled_loaded = false;
            return refuse("The crate could not be put in the holding tank.", ex.what());
        }
        *ship = std::move(staged);
        aoc::net::world_state::CharacterEquipmentSync{character_states_, &equipment_service()}.apply(state.identity.id, after);
        if (!send_storage_change(cs, addr, client_key, *before, after, "", "Boat")) cs.equipment_restore_sent = false;
        broadcast_fish_tank_storage(target, ship);
        spdlog::info("[Boat] {} puts {} into the tank in {} of {} (slot {}): {} of {} held, the back free", who,
                     item_display_name(crate.variant.item_id), aoc::world::boats::equip_slot_name(into->slot), boat.name,
                     slot, held + 1, into->max_fish);
        return true;
    }
    // Out of the tank onto the back.
    const uint32_t slot = event.source.slots[0].slot;
    auto found = std::find_if(ship->fish.begin(), ship->fish.end(), [&](const aoc::world::boats::StoredFish& fish) {
        return fish.tank_slot == out_of->slot && fish.slot == slot;
    });
    if (found == ship->fish.end()) return refuse("That slot is empty.", "nothing in tank slot " + std::to_string(slot));
    if (before->equipment.contains(aoc::items::EquipSlot::CargoHold))
        return refuse("Only one crate may be carried.", "a crate is on the back already");
    const auto crate = found->item;
    // The crate goes onto the back and out of the tank's row in ONE transaction (the placement's inventory save, the
    // ship's row as its companion): a failed write neither keeps the crate in the stored tank after the back has it
    // (a crate to take out again) nor loses it. The list takes the staged ship only after the commit.
    auto staged = *ship;
    staged.fish.erase(staged.fish.begin() + (found - ship->fish.begin()));
    staged.updated_at = synchronized_seconds();
    aoc::items::EquipmentService::SlotGrant grant;
    try {
        postgres_inventory().with_companion(
            [&](aoc::storage::pg::Session& session) { aoc::storage::pg::StabledShipStore::save(session, staged); },
            [&] {
                postgres_inventory().with_reason({aoc::storage::pg::ItemReason::VehicleCargo}, [&] {
                    grant = equipment_service().place_equipped(state.identity.id, state.identity.class_name,
                                                               kBackpackStorage.capacity, crate,
                                                               aoc::items::EquipSlot::CargoHold);
                });
            });
    } catch (const std::exception& ex) {
        boat_reread(cs, state);
        if (target.owner_cs && target.owner_cs != &cs) target.owner_cs->boats.stabled_loaded = false;
        return refuse("The crate could not be taken out.", ex.what());
    }
    *ship = std::move(staged);
    aoc::net::world_state::CharacterEquipmentSync{character_states_, &equipment_service()}.apply(state.identity.id,
                                                                                             grant.inventory);
    // A crate taken out of a container sends no Drop Crate 213: KT pkt791 (probe P4, docs/trading.md "The Drop Crate button").
    if (!send_trade_storage_events(cs, addr, client_key, state, grant.before, grant.inventory))
        cs.equipment_restore_sent = false;
    broadcast_fish_tank_storage(target, ship);
    spdlog::info("[Boat] {} takes {} out of the tank in {} of {} onto the back", who, item_display_name(crate.variant.item_id),
                 aoc::world::boats::equip_slot_name(out_of->slot), boat.name);
    return true;
}

void GameServer::boat_fit_as_retail(aoc::world::boats::StabledVehicle& ship, const aoc::world::boats::Vessel& vessel) {
    struct Fit {
        uint8_t slot;
        uint64_t item;
        uint32_t quality;
    };
    static constexpr Fit kRetail[] = {{62, 0x5429e8da527f0001ULL, 1}, {63, 0x5429e8da527f0001ULL, 1},
                                      {56, 0x5429e9136f53003bULL, 1}, {58, 0x5429e9136ec00039ULL, 2},
                                      {57, 0x5429e8c469a30003ULL, 1}};
    for (const auto& fit : kRetail) {
        if (!vessel.has_slot(fit.slot)) continue;
        if (fit.slot >= 62 && !vessel.blocked_component_tags.empty()) continue;   // the Caravel's FishTank block
        aoc::world::boats::StabledComponent part;
        part.slot = fit.slot;
        part.base = false;
        part.item.id = random_item_instance_id();
        part.item.variant = {fit.item, 0};
        part.item.quantity = 1;
        part.item.creation = aoc::items::ItemCreationState{fit.quality, 0.0f, fdatetime_now_ticks()};
        ship.components.push_back(std::move(part));
    }
}

void GameServer::add_boat_commands(ChatCommandTable& table, ClientState& cs, const std::string& client_key, const std::string& id) {
    table.add({"!harbor", "[harbour]",
               "opens the Harbor Master window of the named harbour, or the one you stand in",
               [this, &cs, client_key](const ChatCommandInvocation& in, const ChatCommandTable&) {
                   const auto& catalog = boat_catalog();
                   const aoc::world::boats::Harbor* harbor = nullptr;
                   if (!in.empty()) harbor = catalog.harbor_named(in.join(0));
                   else if (const auto at = boat_player_position(cs)) harbor = catalog.harbor_near(*at, 100000.0);
                   if (!harbor) {
                       std::string names;
                       for (const auto& each : catalog.harbors())
                           if (each.takes_boats()) names += (names.empty() ? "" : ", ") + each.display;
                       return in.reply(in.empty() ? "No boat harbour within a kilometre; name one: " + names
                                                  : "No harbour \"" + in.join(0) + "\": " + names);
                   }
                   if (boats_open_harbour_window(cs, client_key, *harbor, "!harbor"))
                       in.reply("The Harbor Master window of " + harbor->display + " is open");
                   else
                       in.reply("The window of " + harbor->display + " could not be sent");
               }});
    table.add({"!ship", "give [corsair|caravel] [bare] | list | reset",
               "gives a ship stabled at the harbour you stand in (fitted as retail's captured Corsair, or bare), "
               "lists your ships, or puts them all back",
               [this, &cs, client_key, id](const ChatCommandInvocation& in, const ChatCommandTable&) {
                   const auto state = character_states_.snapshot(client_key);
                   if (!state) return in.reply("Character is no longer in the world");
                   auto* ships = stabled_ships(cs, *state);
                   if (!ships) return in.reply("Your ships could not be read");
                   const std::string verb = in.empty() ? "list" : in.arguments[0];
                   if (verb == "list") {
                       if (ships->empty()) return in.reply("You have no ships");
                       std::string listed;
                       for (const auto& ship : *ships)
                           listed += fmt::format("{}{} {} at {} ({})", listed.empty() ? "" : "; ",
                                                 boat_vessel_words(ship.template_id), ship.guid.substr(0, 8),
                                                 boat_harbour_words(ship.home_node),
                                                 aoc::world::boats::caravan_state_name(ship.state));
                       return in.reply(std::to_string(ships->size()) + " ship(s): " + listed);
                   }
                   if (verb == "reset")
                       return in.reply(std::to_string(boats_reset_ships(cs, client_key, "!ship reset")) +
                                       " ship(s) back in harbour");
                   if (verb != "give") return in.reply("Usage: !ship give [corsair|caravel] [bare] | list | reset");
                   const bool bare = in.size() > 1 && in.arguments.back() == "bare";
                   const std::string named = in.size() > 1 && in.arguments[1] != "bare" ? in.arguments[1] : "corsair";
                   const auto* vessel = boat_catalog().vessel_named(named);
                   if (!vessel) return in.reply("No vessel \"" + named + "\"");
                   const auto at = boat_player_position(cs);
                   const auto* harbor = cs.boats.window_node ? boat_catalog().harbor(cs.boats.window_node) : nullptr;
                   if (!harbor && at) harbor = boat_catalog().harbor_near(*at, 100000.0);
                   if (!harbor) return in.reply("Stand in a boat harbour first (or open its window with !harbor)");
                   auto ship = aoc::world::boats::new_ship(random_item_instance_id(), id, *vessel, harbor->node_id,
                                                           synchronized_seconds(), &GameServer::random_item_instance_id,
                                                           fdatetime_now_ticks());
                   if (!bare) boat_fit_as_retail(ship, *vessel);
                   save_ship(*state, ship);
                   ships->push_back(ship);
                   spdlog::info("[Harbour] {} is given a {} stabled at {} (!ship give{}): ship {}, {} part(s)",
                                state->identity.name, vessel->display_name, harbor->display, bare ? " bare" : "",
                                ship.guid, ship.components.size());
                   in.reply("A " + vessel->display_name + " is stabled for you at " + harbor->display +
                            (bare ? " with its base parts"
                                  : (vessel->has_slot(57) ? ", fitted with two fish tanks, a radar and the Advanced "
                                                            "Helm and Rudder,"
                                                          : ", fitted with the Advanced Helm and Rudder,")) +
                            " -- open the Harbor Master window to launch it");
               }});
    table.add({"!rowboat", "", "puts a Rowboat in your backpack",
               [this, &cs, client_key, id](const ChatCommandInvocation& in, const ChatCommandTable&) {
                   const auto state = character_states_.snapshot(client_key);
                   if (!state) return in.reply("Character is no longer in the world");
                   const auto& rowboat = boat_catalog().rowboat();
                   if (!rowboat) return in.reply("No Rowboat in design/boats.json");
                   aoc::items::EquipmentService::CraftResult made;
                   try {
                       aoc::items::EquipmentService::CraftOutput output;
                       output.item_id = rowboat->item_id;
                       output.quantity = 1;
                       output.quality = 1;
                       postgres_inventory().with_reason({aoc::storage::pg::ItemReason::GmGive, id}, [&] {
                           made = equipment_service().craft_items(id, state->identity.class_name, kBackpackStorage.capacity, {},
                                                                  {output}, &GameServer::random_item_instance_id,
                                                                  fdatetime_now_ticks());
                       });
                   } catch (const std::exception& ex) {
                       return in.reply(std::string("The Rowboat does not fit: ") + ex.what());
                   }
                   aoc::net::world_state::CharacterEquipmentSync{character_states_, &equipment_service()}.apply(id, made.inventory);
                   if (!send_trade_storage_events(cs, cs.addr, client_key, *state, made.before, made.inventory))
                       cs.equipment_restore_sent = false;
                   const auto durability = made.made.empty() || !made.made.front().creation
                                               ? 0.0f : made.made.front().creation->durability;
                   spdlog::info("[Boat] {} is given a Rowboat (!rowboat): durability {:.0f}", state->identity.name, durability);
                   in.reply(fmt::format("A Rowboat is in your backpack (durability {:.0f}); use it near water", durability));
               }});
}

std::optional<GameServer::DeckMove> GameServer::caravan_deck_move(ClientState& cs, const std::string& client_key,
                                          const aoc::wire::PackedCharacterMove& based, bool accept_movement,
                                          std::string_view who) {
    const auto wagon = caravans_.deck_wagon_of(based);
    if (!wagon) return std::nullopt;
    const bool valid_bone = !based.has_base_bone || based.base_bone_root ||
                            (wagon->character_mesh && based.base_bone_hull);
    if (!valid_bone) return DeckMove{};
    if (wagon->character_mesh) caravans_.ensure_character_mesh_exported(wagon->actor);
    if (!caravans_.wagon_part_known_to(cs, *wagon)) return DeckMove{};
    auto offset = based.location;
    if (!aoc::anticheat::deck_offset_in_bounds(offset)) {
        if (accept_movement)
            aoc::anticheat::report(aoc::anticheat::Kind::movement, client_key,
                                   fmt::format("stands {:.0f}, {:.0f}, {:.0f} cm from caravan {:#x} mesh {:#x} (clamped)",
                                               offset[0], offset[1], offset[2], wagon->actor, based.base_object));
        offset = aoc::anticheat::clamp_deck_offset(offset);
    }
    const auto world = aoc::net::deck_world_point_below(wagon->where, wagon->yaw_deg, offset, wagon->below_root_cm);
    if (!aoc::net::valid_character_position(world)) return DeckMove{};
    if (!accept_movement) return DeckMove{true, std::nullopt};
    const auto now = std::chrono::steady_clock::now();
    const bool boarding = cs.deck_ship != wagon->actor || now - cs.deck_at > std::chrono::seconds(2);
    const bool new_ride = boarding || cs.deck_stepped_off;
    if (new_ride && cs.position_current) {
        auto at = *cs.position_current;
        if (cs.deck_ship == wagon->actor && at == cs.deck_where)
            at = aoc::net::deck_world_point_below(wagon->where, wagon->yaw_deg, cs.deck_offset, cs.deck_below_root_cm);
        const double reach = std::sqrt((world[0] - at[0]) * (world[0] - at[0]) + (world[1] - at[1]) * (world[1] - at[1]) +
                                       (world[2] - at[2]) * (world[2] - at[2]));
        if (reach > kDeckBoardReachCm) {
            if (cs.deck_refused != wagon->actor) {
                cs.deck_refused = wagon->actor;
                aoc::anticheat::report(aoc::anticheat::Kind::movement, client_key,
                                       fmt::format("boards caravan {:#x}{} {:.0f} m from where it was (not taken)",
                                                   wagon->actor, who.empty() ? "" : " mounted", reach / 100.0));
            }
            return DeckMove{};
        }
    }
    cs.deck_refused = 0;
    if (boarding)
        spdlog::info("[Caravan] {}{} stands on wagon {:#x}: relative ({:.1f}, {:.1f}, {:.1f}) on mesh {:#x} is ({:.1f}, {:.1f}, {:.1f})",
                     client_key, who, wagon->actor, offset[0], offset[1], offset[2], based.base_object, world[0], world[1], world[2]);
    cs.deck_ship = wagon->actor;
    cs.deck_base_part = 0;
    cs.deck_at = now;
    cs.deck_stepped_off = false;
    cs.deck_where = world;
    cs.deck_offset = offset;
    cs.deck_below_root_cm = wagon->below_root_cm;
    cs.deck_on_mesh = wagon->below_root_cm > 0.0;
    auto in_world = based;
    if (based.base_inline) {
        in_world.base_object = aoc::protocol::emit::CaravanOpenCodec::character_mesh(
            {wagon->actor, based.base_server, based.base_randomizer}).ObjectId;
        in_world.base_inline = false;
        in_world.base_cylinder = false;
        in_world.base_subobject = aoc::wire::PackedCharacterMove::BaseSubobject::Unknown;
    }
    in_world.based = false;
    in_world.location = world;
    in_world.on_deck = true;
    in_world.deck_location = offset;
    in_world.deck_ship_yaw_deg = wagon->yaw_deg;
    return DeckMove{true, in_world};
}

std::optional<GameServer::DeckMove> GameServer::ship_attachment_deck_move(
    ClientState& cs, const std::string& client_key, const aoc::wire::PackedCharacterMove& based,
    bool accept_movement, std::string_view who) {
    const auto same = [&](const aoc::protocol::emit::FIntrepidNetworkGUID& actor) {
        return actor.ObjectId == based.base_object && actor.ServerId == based.base_server &&
               actor.Randomizer == based.base_randomizer;
    };
    const aoc::net::ActiveBoat* found_boat = nullptr;
    uint8_t found_slot = 0;
    aoc::world::boats::BoatAttachment::Kind found_kind = aoc::world::boats::BoatAttachment::Kind::FishTank;
    const auto scan = [&](const aoc::net::ActiveBoat& boat) -> bool {
        if (boat.phase != aoc::net::BoatPhase::Afloat || !boat.ship) return false;
        for (const auto& tank : boat.tanks) {
            if (same(tank.actor.actor)) {
                found_boat = &boat;
                found_slot = tank.slot;
                found_kind = aoc::world::boats::BoatAttachment::Kind::FishTank;
                return true;
            }
        }
        for (const auto& weapon : boat.weapons) {
            if (same(weapon.actor.actor)) {
                found_boat = &boat;
                found_slot = weapon.slot;
                found_kind = weapon.kind;
                return true;
            }
        }
        return false;
    };
    for (const auto& [_, owner] : clients_)
        if (owner.active_boat && scan(*owner.active_boat)) break;
    if (!found_boat)
        for (const auto& [_, parked] : parked_ships_.all())
            if (scan(parked.boat)) break;
    if (!found_boat || !ship_known_to(cs, *found_boat)) return std::nullopt;
    const auto* vessel = active_boat_vessel(*found_boat);
    if (!vessel) return std::nullopt;
    const aoc::world::boats::BoatAttachment* att = nullptr;
    for (const auto& a : boat_wire_vessel(*vessel).attachments) {
        if (a.kind == found_kind && a.slot == found_slot) {
            att = &a;
            break;
        }
    }
    if (!att) return std::nullopt;
    auto offset = based.location;
    if (!aoc::anticheat::deck_offset_in_bounds(offset)) offset = aoc::anticheat::clamp_deck_offset(offset);
    const bool is_caravel = aoc::net::is_caravel_vessel(found_boat->record, found_boat->ship->class_path);
    const auto anchor = attachment_world_anchor(found_boat->where, found_boat->facing, att->offset_cm, is_caravel);
    const double att_yaw = found_boat->facing + att->yaw;
    const auto world = aoc::net::deck_world_point_below(anchor, att_yaw, offset, 0.0);
    if (!aoc::net::valid_character_position(world)) return DeckMove{};
    if (!accept_movement) return DeckMove{true, std::nullopt};
    const auto now = std::chrono::steady_clock::now();
    const uint64_t ship_id = found_boat->ship->actor.ObjectId;
    const bool boarding = cs.deck_ship != ship_id || now - cs.deck_at > std::chrono::seconds(2);
    if ((boarding || cs.deck_stepped_off) && cs.position_current) {
        const auto& at = *cs.position_current;
        const double reach = std::hypot(world[0] - at[0], world[1] - at[1], world[2] - at[2]);
        if (reach > kDeckBoardReachCm) return DeckMove{};
    }
    cs.deck_refused = 0;
    cs.deck_ship = ship_id;
    cs.deck_base_part = 0;
    cs.deck_at = now;
    cs.deck_stepped_off = false;
    cs.deck_where = world;
    cs.deck_offset = offset;
    cs.deck_on_mesh = false;
    cs.deck_below_root_cm = 0.0;
    auto in_world = based;
    in_world.based = false;
    in_world.location = world;
    in_world.on_deck = true;
    in_world.deck_location = offset;
    in_world.deck_ship_yaw_deg = att_yaw;
    (void)client_key;
    (void)who;
    return DeckMove{true, in_world};
}

GameServer::DeckMove GameServer::deck_move(ClientState& cs, const std::string& client_key, const aoc::wire::PackedCharacterMove& based,
                   bool accept_movement, std::string_view who) {
    if (!based.based || aoc::config::dev_settings::flag("AOC_SHIP_DECK_OFF")) return {};
    const auto* boat = deck_ship_of(based.base_object, based.base_server, based.base_randomizer);
    if (!boat) {
        if (const auto wagon_deck = caravan_deck_move(cs, client_key, based, accept_movement, who)) return *wagon_deck;
        if (const auto att_deck = ship_attachment_deck_move(cs, client_key, based, accept_movement, who)) return *att_deck;
        // No lift's platform (`ride_elevator` asked first, and says its own
        // inside a shaft) and no part of a ship that is out: said once.
        if (accept_movement && cs.elevator_unknown_base != based.base_object) {
            cs.elevator_unknown_base = based.base_object;
            spdlog::warn("[Boat] {}{} moves on a base that is no lift's platform and no part of a ship that is out: "
                         "({:#x}, {}, {:#x}){}, relative ({:.1f}, {:.1f}, {:.1f})", client_key, who, based.base_object,
                         based.base_server, based.base_randomizer,
                         based.has_base_bone ? (based.base_bone_root ? " on bone Root" : " on another bone") : "",
                         based.location[0], based.location[1], based.location[2]);
        }
        return {};
    }
    const auto& ship = boat->ship->actor;
    const bool is_rowboat = boat->kind == aoc::net::BoatKind::Rowboat;
    const bool is_caravel = !is_rowboat && aoc::net::is_caravel_vessel(boat->record, boat->ship->class_path);
    auto in_world = based;
    if (!aoc::net::normalize_ship_deck_base(ship, is_rowboat, in_world, is_caravel)) return {};
    const auto part = *aoc::net::ship_part_of(ship, in_world.base_object, in_world.base_server, in_world.base_randomizer);
    if (aoc::net::ship_climb_by_base(part)) {
        const auto* vessel = active_boat_vessel(*boat);
        if (!vessel || !vessel->has_climb_splines || !cs.ship_climb_spline ||
            cs.ship_climb_spline->ObjectId != in_world.base_object || cs.ship_climb_spline->ServerId != in_world.base_server ||
            cs.ship_climb_spline->Randomizer != in_world.base_randomizer ||
            (cs.active_mount && cs.active_mount->ridden) || cs.at_a_boat_helm()) return {};
    }
    // A bone that is not the mesh's root (or Hull on CharacterMesh0, identity in SK_MerchantShip_Type1_Skeleton) is unknown.
    if (based.has_base_bone && !based.base_bone_root && !(part == aoc::net::ShipLayout::kMesh && based.base_bone_hull)) return {};
    // The ship as this connection has it: its own, or the open the viewers get.
    if (!ship_known_to(cs, *boat)) return {};
    auto offset = in_world.location;
    if (!aoc::anticheat::deck_offset_in_bounds(offset)) {
        if (accept_movement)
            aoc::anticheat::report(aoc::anticheat::Kind::movement, client_key,
                                   fmt::format("stands {:.0f}, {:.0f}, {:.0f} cm from {}'s part +{} (clamped)", offset[0],
                                               offset[1], offset[2], boat->name, part));
        offset = aoc::anticheat::clamp_deck_offset(offset);
    }
    const double below_root = aoc::net::deck_base_below_root_cm(part, is_rowboat, is_caravel);
    const auto world = aoc::net::ship_deck_world_point(boat->where, boat->facing, offset, part, is_rowboat, is_caravel);
    if (!aoc::net::valid_character_position(world)) return {};
    // Decoded on a ship this connection holds: even a stale packet's timestamp is answered. It moves nothing.
    if (!accept_movement) return {true, std::nullopt};
    const auto now = std::chrono::steady_clock::now();
    // A boarding: another ship, or the first move on this one for a while. Said once.
    const bool boarding = cs.deck_ship != ship.ObjectId || now - cs.deck_at > std::chrono::seconds(2);
    // A new ride, which the boarding gate measures: a boarding, or the first deck move since a move off the deck was
    // followed (`ClientState::deck_stepped_off`). Without it, a client that holds a ship could put a move anywhere between
    // deck moves under 2 s apart: the movement judge anchors itself again at each, as the deck moved the player, and so
    // judges none.
    const bool new_ride = boarding || cs.deck_stepped_off;
    if (new_ride && cs.position_current) {
        // Where the server last had the player. While that is still the place the last move on this ship put them, they
        // have stood on its deck since and the ship carried them: they are at that place on the deck as the ship is now,
        // however far it sailed in the gap (a stall, a burst of lost packets, a view of the ship closed and opened again).
        // Measured from where the gap began, a sailing ship is out of reach within seconds, and as a refusal moves
        // nothing, every later move would be measured from there too.
        auto at = *cs.position_current;
        if (cs.deck_ship == ship.ObjectId && at == cs.deck_where)
            at = aoc::net::ship_deck_world_point(boat->where, boat->facing, cs.deck_offset, cs.deck_base_part,
                                               is_rowboat, is_caravel);
        const double reach = std::sqrt((world[0] - at[0]) * (world[0] - at[0]) + (world[1] - at[1]) * (world[1] - at[1]) +
                                       (world[2] - at[2]) * (world[2] - at[2]));
        if (reach > kDeckBoardReachCm) {
            if (cs.deck_refused != ship.ObjectId) {
                cs.deck_refused = ship.ObjectId;
                aoc::anticheat::report(aoc::anticheat::Kind::movement, client_key,
                                       fmt::format("boards {}{} {:.0f} m from where it was (not taken)", boat->name,
                                                   who.empty() ? "" : " mounted", reach / 100.0));
            }
            return {};
        }
    }
    cs.deck_refused = 0;
    if (boarding)
        spdlog::info("[Boat] {}{} stands on {}: relative ({:.1f}, {:.1f}, {:.1f}) on part +{} is ({:.1f}, {:.1f}, {:.1f})",
                     client_key, who, boat->name, offset[0], offset[1], offset[2], part, world[0], world[1], world[2]);
    cs.deck_ship = ship.ObjectId;
    cs.deck_base_part = part;
    cs.deck_at = now;
    cs.deck_stepped_off = false;
    cs.deck_where = world;
    cs.deck_offset = offset;
    cs.deck_on_mesh = below_root > 0.0;
    cs.deck_below_root_cm = below_root;
    in_world.based = false;
    in_world.location = world;
    in_world.on_deck = true;
    in_world.deck_location = offset;
    in_world.deck_ship_yaw_deg = boat->facing;
    if (const auto* climb = aoc::net::ship_climb_by_base(part)) {
        in_world.deck_ship_yaw_deg += climb->yaw_deg;
        in_world.deck_base_pitch_deg = climb->pitch_deg;
    }
    return {true, in_world};
}

bool GameServer::ride_deck(ClientState& cs, const std::string& client_key, const aoc::wire::PackedCharacterMove& based,
               std::vector<aoc::wire::PackedCharacterMove>* teleport_moves,
               std::vector<aoc::wire::PackedCharacterMove>* rides, bool accept_movement) {
    if (!rides) return false;
    const auto deck = deck_move(cs, client_key, based, accept_movement, "");
    if (!deck.answer || !deck.in_world) return deck.answer;
    if (cs.teleport && teleport_moves) {
        teleport_moves->push_back(*deck.in_world);
        return true;
    }
    // The character is sending accepted moves (a teleport asks).
    cs.pawn_move_at = std::chrono::steady_clock::now();
    rides->push_back(*deck.in_world);
    return true;
}

