// ============================================================================
//  features/caravans/net/caravan_service.cpp -- see caravan_service.h and docs/caravans.md (M7.1 "as built").
// ============================================================================
#include "features/caravans/net/caravan_service.h"
#include "features/caravans/data/basic_caravan.h"
#include "features/caravans/data/stabled_vehicle.h"
#include "features/caravans/net/caravan_event.h"
#include "features/caravans/net/caravan_master.h"
#include "features/caravans/net/caravan_placement.h"
#include "features/caravans/net/caravan_util.h"
#include "features/caravans/wire/caravan_boost_codec.h"
#include "features/caravans/wire/caravan_collect_codec.h"
#include "features/caravans/wire/caravan_death_codec.h"
#include "features/caravans/wire/caravan_ride_codec.h"
#include "features/caravans/wire/caravan_turn_in_codec.h"
#include "features/live_rates/data/balance_settings.h"
#include "features/live_rates/data/live_rates.h"
#include "net/boats/ship_view.h"
#include "net/character/player_teleport.h"
#include "net/npc/npc_emitter.h"
#include "net/npc/player_body.h"
#include "protocol/emit/boats/deployable_codec.h"
#include "protocol/emit/character_guid_codec.h"
#include "protocol/emit/cooldown_codec.h"
#include "protocol/emit/effect_instance_codec.h"
#include "protocol/emit/guid_hex.h"
#include "protocol/emit/item_instance_codec.h"
#include "protocol/emit/item_storage_event_codec.h"
#include "protocol/emit/mount_link_codec.h"
#include "protocol/emit/mount_move_ack_codec.h"
#include "protocol/emit/package_map_exporter.h"
#include "world/monster_population.h"

#include <fmt/format.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <chrono>
#include <charconv>
#include <cmath>
#include <numbers>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace aoc::net {

using aoc::protocol::emit::AbilityCooldown;
using aoc::protocol::emit::BunchWriter;
using aoc::protocol::emit::CaravanBoostCodec;
using aoc::protocol::emit::CaravanComponentItem;
using aoc::protocol::emit::CaravanCargoCodec;
using aoc::protocol::emit::CaravanCollectCodec;
using aoc::protocol::emit::CaravanConversionCodec;
using aoc::protocol::emit::CaravanDeath;
using aoc::protocol::emit::CaravanDeathCodec;
using aoc::protocol::emit::CaravanEffectRemoval;
using aoc::protocol::emit::CaravanOpenCodec;
using aoc::protocol::emit::CaravanOpenExports;
using aoc::protocol::emit::CaravanOpenParams;
using aoc::protocol::emit::CaravanQuest;
using aoc::protocol::emit::CaravanRideCodec;
using aoc::protocol::emit::CaravanTurnInCodec;
using aoc::protocol::emit::CaravanUnstuckCodec;
using aoc::protocol::emit::CharacterGuidCodec;
using aoc::protocol::emit::CooldownCodec;
using aoc::protocol::emit::DeployableCodec;
using aoc::protocol::emit::DeployStateChange;
using aoc::protocol::emit::EventRowKeys;
using aoc::protocol::emit::ExportEntry;
using aoc::protocol::emit::FIntrepidNetworkGUID;
using aoc::protocol::emit::ItemInstanceCodec;
using aoc::protocol::emit::ItemStorageEventCodec;
using aoc::protocol::emit::ItemStorageEventWire;
using aoc::protocol::emit::MountLinkCodec;
using aoc::protocol::emit::MountMoveAckCodec;
using aoc::protocol::emit::PackageMapExporter;
using aoc::protocol::emit::StabledVehicleCodec;
using aoc::protocol::emit::VehicleMode;
using aoc::protocol::emit::VehiclePlace;
using aoc::protocol::emit::VehicleState;
using caravan_util::seconds_between;
using caravan_util::seconds_of;
using caravan_util::wrapped_degrees;

namespace {

// A vehicle's mode as the database column holds it (ParkedAt::mode, migration 49's `vehicle_mode`: 1 a wagon on the ground, 2 a raft) and back. That numbering is the column's own and is NOT
// EVehicleMode's (Ground 2, Water 3): the translation is these two functions, and only these.
uint8_t parked_mode_of(VehicleMode mode) { return mode == VehicleMode::Water ? ParkedAt::kRaft : ParkedAt::kGround; }
VehicleMode vehicle_mode_of(uint8_t parked_mode) { return parked_mode == ParkedAt::kRaft ? VehicleMode::Water : VehicleMode::Ground; }

// What an open exported, for the log line a live probe is read from.
std::string describe(const CaravanClassExports& carried) {
    if (!carried.any()) return "no class exported (this connection has them)";
    std::string out;
    const auto add = [&out](const char* what) {
        if (!out.empty()) out += ", ";
        out += what;
    };
    if (carried.wagon) add("the wagon class");
    if (carried.rider_animation) add("the rider's animation class");
    if (carried.vehicle_component) add("CaravanVehicleComponent's class");
    return "exports " + out;
}

// What the log says of a wagon's Mana: the sheet it holds, and that the sheet is a GM wagon's and not retail's Basic sheet (docs/caravans.md M7.7d).
std::string mana_note(const aoc::protocol::emit::CaravanStats& sheet) {
    const auto retail = BasicCaravan::stats();
    return fmt::format("Mana {:.0f} of {:.0f} (a GM wagon's: retail's Basic sheet holds {:.0f} of {:.0f}, docs/caravans.md M7.7d)", sheet.mana, sheet.max_mana,
                       retail.mana, retail.max_mana);
}

// An open is cut into pieces of retail's own size: three of 7616 bits and the rest for the wagon's content
// (docs/caravans-actor.md 2.1), after the export section, which goes whole while it fits a packet.
std::vector<BunchWriter> frame(const BunchWriter& payload, size_t split, uint32_t channel, uint32_t sequence) {
    // Installed parts exceed open_pieces' 28,000-bit content cap; open_fragments keeps the same packet sizes without it.
    return NpcEmitter::open_fragments(payload, split, channel, sequence);
}

}  // namespace

CharacterPosition CaravanService::ahead_of(const CharacterPosition& from, double facing_deg) {
    const double bearing = facing_deg * std::numbers::pi / 180.0;
    return {from[0] + kAheadCm * std::cos(bearing), from[1] + kAheadCm * std::sin(bearing), from[2]};
}

CaravanService::Spawned CaravanService::spawn(const std::string& owner_key, double x_cm, double y_cm, double z_cm,
                                              double yaw_deg) {
    Spawned out;
    const auto owner = sink_.player(owner_key);
    if (!owner) {
        out.error = "the owner is not in the world";
        return out;
    }
    const std::string block_key = "caravan:" + std::to_string(++spawned_);
    const auto block = sink_.allocate_block(block_key);
    if (!block.is_valid()) {
        out.error = "the server has no NetGUID block to give the wagon";
        return out;
    }
    // From here the block is the wagon's, and goes back if the wagon cannot stand.
    const auto refuse = [&](std::string why) {
        sink_.release_block(block_key);
        out.error = std::move(why);
        return out;
    };
    // The ids are the sink's. What a usable one is, and how often the source is asked again for one before the wagon is given up, is VehicleMint's
    // (data/stabled_vehicle.h): the first live `!caravan` of 2026-10-01 was refused because one of its seven ids was four zero words, and a purchase
    // mints its vehicle the same way.
    const VehicleMint::IdSource ask = [this] { return sink_.random_instance_id(); };

    // The vehicle it stands for, minted as a purchase mints one: its own guid first, then its six base parts -- the guids, the quantity and quality, the second they were made --
    // Active from the start, and with the node a GM's wagon has: none, the one OwnerInfo's active storage names for it too. Retail's vehicle names the node it was stabled at
    // (Winstead in L__Equip_Crate_onto_Wagon's 235); this wagon was never stabled, and whether the window wants a real node is a probe (docs/caravans.md M7.3).
    const auto own = VehicleMint::guid(ask);
    if (!own) return refuse("the server could not mint a CharacterGuid for the wagon");
    const auto parts = VehicleMint::basic_caravan_parts(ask, sink_.now_ticks());
    if (!parts) return refuse("the server could not mint an item guid for a part of the wagon");
    StabledVehicle record;
    record.guid = own->text;
    record.type = StabledVehicle::kCaravan;
    record.template_id = BasicCaravan::kRecord;
    record.stabled_node = CaravanCargo::kGmWagonNode;
    record.state = StabledVehicle::kActive;
    record.created_ticks = parts->front().item.creation->creation_time;   // the second the six parts were made: the same in every one (VehicleMint)
    record.parts = *parts;
    const auto [initial_width, initial_height] = caravan_crate_dimensions(
        record.template_id, record.parts,
        [this](uint64_t item_id, uint32_t quality, uint64_t stat_id) { return sink_.part_stat(item_id, quality, stat_id); });
    record.crates = initial_width && initial_height ? CrateStore::of_size(initial_width, initial_height) : empty_crate_store(record.template_id);
    // A GM's wagon is a row like any other (slice 5): `raise` stores it -- once its open is known to be sayable -- and it stands only if that worked.
    return raise(block_key, block, record, owner->guid, owner->name, owner_key, x_cm, y_cm, z_cm, yaw_deg, VehicleMode::Ground, Row::New);
}

CaravanService::Spawned CaravanService::raise(const std::string& block_key, const aoc::protocol::PlayerNetGuidBlock& block, const StabledVehicle& record,
                                              const std::array<uint32_t, 4>& owner_guid, const std::string& owner_name, const std::string& owner_key, double x_cm, double y_cm,
                                              double z_cm, double yaw_deg, VehicleMode mode, Row row) {
    Spawned out;
    // From here the block is the wagon's, and goes back if the wagon cannot stand.
    const auto refuse = [&](std::string why) {
        sink_.release_block(block_key);
        out.error = std::move(why);
        return out;
    };
    // The wagon's own CharacterGuid IS the vehicle's guid: the one the 235 lists, OwnerInfo's active storage and the 195 name (docs/caravans-master.md A.3).
    const auto own = CharacterGuidCodec::parse(record.guid);
    if (!own) return refuse("the vehicle's guid is no FGuid: " + record.guid);

    CaravanOpenParams wagon;
    // The actor's id and the randomizer its components share, as every actor this server mints.
    wagon.actor = NpcEmitter::mint(block, 0, false).actor;
    wagon.x_cm = x_cm;
    wagon.y_cm = y_cm;
    wagon.z_cm = z_cm;
    wagon.yaw_deg = yaw_deg;
    // The transform clock: the wagon was put here now. The based movement (h23, h28) is left out: it names a static
    // level component the viewer's client must know, and whether a wagon without it is drawn is a probe.
    wagon.server_time = static_cast<float>(sink_.world_seconds());
    wagon.caravan_guid = *own;
    wagon.owner_guid = owner_guid;
    wagon.owner_name = owner_name;
    // BaseCharacterInfo.ServerId is the actor's own in every capture (docs/caravans-actor.md 2.4 row 5), as a
    // mount's is (summoned_mount_options).
    wagon.server_id = static_cast<int32_t>(wagon.actor.ServerId);
    // Retail's Basic sheet but for the Mana: a wagon holds the boost's cost, so that the boost is affordable (BasicCaravan::gm_stats). A wagon that came from a record has it too: it
    // is the wagon the GM's was made to stand in for, and its Mana is no more nor less a reason for the client to refuse the boost's slot (docs/caravans.md M7.7d's probe).
    wagon.stats = BasicCaravan::gm_stats();
    const WagonSheet sheet = build_sheet(record, wagon.stats);
    const double hp_scale = aoc::live_rates::dynamic_factor(aoc::live_rates::DynamicRate::CaravanHp);
    if (std::isfinite(hp_scale) && hp_scale > 0.0 && hp_scale != 1.0) {
        wagon.stats.max_health =
            (std::max)(1.0f, static_cast<float>(std::round(static_cast<double>(wagon.stats.max_health) * hp_scale)));
        wagon.stats.health = wagon.stats.max_health;
    }
    wagon.road_effect_record = 0; // the codec's protocol observations default is never a runtime fallback
    wagon.road_effect_start = sink_.effect_seconds();
    // Its parts, from the record: the six the purchase minted -- the same guids and the same second --, in the order the 235 lists them.
    wagon.caravan_base = record.template_id;
    wagon.stabled_vehicle_type = record.type;
    // Unloaded and with no quest: the first probe's open, which leaves out what is not needed to draw the wagon (caravan_service.h). With a CaravanEvent behind the sink the wagon gets its
    // event below, once it stands (`start_event`), and its open the quest and `loaded`.

    // The open built once, for the viewer it is largest for: another player's, on a connection that knows no wagon
    // class. Every other viewer's is smaller (the owner's has no state maps, a connection that knows a class takes
    // its export out), so what this accepts no tick can refuse.
    try {
        for (const auto& part : record.parts)
            wagon.components.push_back({static_cast<aoc::protocol::emit::CaravanSlot>(part.slot), ItemInstanceCodec::from_owned(part.item), part.base});
        auto largest = wagon;
        largest.viewer_is_owner = false;
        // The open the event makes (`start_event`) holds the quest and field 8 as well: checked with them, so that what the event adds to it no tick can refuse either. The quest's values are plain ones -- the
        // wagon's own guid for each guid (the reward's item is encoded, and a zero guid is no item), a clock and a creation time that are not zero.
        if (sink_.events()) {
            CaravanQuest probe;
            probe.instance = probe.source_actor = probe.reward_item = largest.caravan_guid;
            probe.objectives = {largest.caravan_guid, largest.caravan_guid};
            probe.start_time = 1.0;
            probe.reward_created = 1;
            largest.loaded = true;
            largest.quest = probe;
        }
        BunchWriter payload;
        size_t split = 0;
        CaravanOpenCodec::build_payload(largest, CaravanOpenExports{}, payload, &split);
        frame(payload, split, 1, NpcEmitter::kFirstChannelSequence);
    } catch (const std::exception& error) {
        return refuse(error.what());
    }

    // The record it stands for, which the 507's 235 lists (`fetch_deployed_vehicles`): the guid and the parts the open carries, Active, the node it was stabled at and its crate store -- the record's: the
    // grid its template gives it (VehicleMint, `StabledVehicleStore::read_vehicle`: a Basic caravan's 3 x 1, docs/caravans-rules.md 2.3) with the crates its rows hold (a restart's, a birth's). Its rows are the
    // database's: the wagon's moves write them in the transaction that moves the crate (ICaravanSink::move_crate), and this store takes what the database holds once it has committed.
    StabledVehicle stands_for = record;
    stands_for.state = StabledVehicle::kActive;
    if (row == Row::New) {
        // A GM's wagon is stored before it stands -- its row, its parts and where it stands, in ONE transaction -- or it is not made: never a wagon that is in memory and not in the database,
        // which a restart would lose (the user, 2026-10-04: "Im not seeing that caravan that I spawned ealeir"). The open has been checked above, so nothing is stored for a wagon the wire cannot say.
        stands_for.parked = ParkedAt{x_cm, y_cm, z_cm, yaw_deg, parked_mode_of(mode)};
        if (!sink_.store_vehicle(owner_key, stands_for)) {
            spdlog::warn("[Caravan] {}'s wagon (vehicle {}) is not made: its row could not be stored", owner_name, record.guid);
            return refuse("its row could not be stored: the character's vehicles were not read this session or the database refused it (the log says which)");
        }
    }

    out.actor = wagon.actor;
    const CrateStore& crates = stands_for.crates;
    if (row == Row::Existing)
        spdlog::info("[Caravan] {}'s Basic caravan (vehicle {}, stabled at node {:#x}) stands: actor={:#x} at ({:.0f}, {:.0f}, {:.0f}) facing {:.1f} deg{} in block {}, with {}, and a crate store of {} x {} "
                     "holding {}",
                     owner_name, record.guid, record.stabled_node, out.actor.ObjectId, x_cm, y_cm, z_cm, yaw_deg, mode == VehicleMode::Water ? ", a raft" : "", block_key,
                     mana_note(wagon.stats), crates.width, crates.height, crates.held());
    else
        spdlog::info("[Caravan] {}'s Basic caravan stands: actor={:#x} at ({:.0f}, {:.0f}, {:.0f}) in block {}, with {}, and an empty crate store of {} x {}; its row is stored (vehicle {}, "
                     "stabled at no node: a GM's), so it stands again after a restart", owner_name, out.actor.ObjectId, x_cm, y_cm, z_cm, block_key, mana_note(wagon.stats),
                     BasicCaravan::kCrateStoreWidth, BasicCaravan::kCrateStoreHeight, record.guid);
    auto stands = wagons_.emplace(out.actor.ObjectId, Wagon{std::move(wagon), owner_key, block_key});
    Wagon& made = stands.first->second;
    made.sheet = sheet;
    made.mode = mode;
    made.vehicle = std::move(stands_for);
    made.mana_synced = made.params.stats.mana;
    for (const auto& part : made.vehicle.parts) {
        if (auto spec = sink_.utility_ability_for_part(part.item.variant.item_id); spec && spec->ability_id) {
            const bool dup = std::any_of(made.utilities.begin(), made.utilities.end(),
                                         [&](const Wagon::UtilitySlot& s) { return s.spec.ability_id == spec->ability_id; });
            if (!dup) {
                const uint32_t item_id = 6u + static_cast<uint32_t>(made.utilities.size());
                made.utilities.push_back({std::move(*spec), TimePoint{}, item_id});
            }
        }
    }
    // The wagon's Health is CaravanDamage's from now: `hit` is how a wound comes in, `retire` lets go.
    if (damage_.stand(event_key(out.actor.ObjectId), made.params.stats)) {
        // Its body stands in the combat world at the same time, so that nothing can hit a wagon that has no death to die.
        stand_body(made);
    } else {
        spdlog::warn("[Caravan] the wagon actor={:#x} cannot be hurt: its Health {} of {} is no number CaravanDamage holds", out.actor.ObjectId, made.params.stats.health, made.params.stats.max_health);
    }
    start_event(made, owner_key);
    refresh_road(made);
    return out;
}

CaravanService::Spawned CaravanService::stand(const Standing& standing) {
    Spawned out;
    // The vehicle's wagon stands already -- the birth is asked for again until its row is stored -- and is not made twice.
    for (const auto& [actor, wagon] : wagons_)
        if (wagon.vehicle.guid == standing.vehicle.guid) {
            out.actor = wagon.params.actor;
            return out;
        }
    const std::string block_key = "caravan:" + std::to_string(++spawned_);
    const auto block = sink_.allocate_block(block_key);
    if (!block.is_valid()) {
        out.error = "the server has no NetGUID block to give the wagon";
        return out;
    }
    return raise(block_key, block, standing.vehicle, standing.owner_guid, standing.owner_name, standing.owner_key, standing.x_cm, standing.y_cm, standing.z_cm, standing.yaw_deg,
                 standing.mode, Row::Existing);
}

size_t CaravanService::restore(const std::vector<WorldVehicle>& vehicles) {
    size_t stood = 0;
    for (const auto& world : vehicles) {
        const StabledVehicle& vehicle = world.vehicle;
        if (vehicle.type != StabledVehicle::kCaravan || vehicle.state != StabledVehicle::kActive || !vehicle.parked) continue;
        const auto owner = CharacterGuidCodec::parse(world.character_id);
        if (!owner) {
            spdlog::warn("[Caravan] The wagon of vehicle {} is not restored: its owner's id {} is no FGuid", vehicle.guid, world.character_id);
            continue;
        }
        Standing standing;
        standing.vehicle = vehicle;
        standing.owner_guid = *owner;
        standing.owner_name = world.character_name;
        standing.x_cm = vehicle.parked->x_cm;
        standing.y_cm = vehicle.parked->y_cm;
        standing.z_cm = vehicle.parked->z_cm;
        standing.yaw_deg = vehicle.parked->yaw_deg;
        standing.mode = vehicle_mode_of(vehicle.parked->mode);
        const auto made = stand(standing);
        if (!made.ok()) {
            spdlog::warn("[Caravan] The wagon of vehicle {} ({}'s) is not restored: {}", vehicle.guid, world.character_name, made.error);
            continue;
        }
        ++stood;
    }
    return stood;
}

bool CaravanService::stands(const std::string& vehicle_guid) const {
    return std::any_of(wagons_.begin(), wagons_.end(), [&](const auto& entry) { return entry.second.vehicle.guid == vehicle_guid; });
}

void CaravanService::persist(Wagon& wagon) {
    if (wagon.logout_unresolved) return;
    if (wagon.row_gone || wagon.row_deleted) {   // the Caravan Master's reset or `clear` deleted its row, or the turn-in stabled the vehicle: there is nothing to save it into
        wagon.unsaved = false;
        return;
    }
    // The mode it stands in: while a conversion runs the vehicle is still what it started from, and the end of the construction saves the new one.
    const VehicleMode shown = wagon.conversion ? wagon.conversion->from : wagon.mode;
    const ParkedAt at{wagon.params.x_cm, wagon.params.y_cm, wagon.params.z_cm, wagon.params.yaw_deg, parked_mode_of(shown)};
    if (!sink_.save_parked(wagon.vehicle.guid, at)) {
        // Said once: the tick's retries (`retry_unsaved`) stay quiet until the database takes it.
        if (!wagon.unsaved)
            spdlog::warn("[Caravan] The place of the wagon actor={:#x} (vehicle {}) could not be saved: it stands at ({:.0f}, {:.0f}, {:.0f}) and is saved again every {:.0f} s until the database takes it, or at the next settled change",
                         wagon.params.actor.ObjectId, wagon.vehicle.guid, at.x_cm, at.y_cm, at.z_cm, kSaveRetrySeconds);
        wagon.unsaved = true;
        return;
    }
    if (wagon.unsaved)
        spdlog::info("[Caravan] The place of the wagon actor={:#x} (vehicle {}) that could not be saved is saved at last: ({:.0f}, {:.0f}, {:.0f})", wagon.params.actor.ObjectId, wagon.vehicle.guid, at.x_cm, at.y_cm,
                     at.z_cm);
    wagon.unsaved = false;
    wagon.vehicle.parked = at;
}

void CaravanService::retry_unsaved(TimePoint now) {
    for (auto& entry : wagons_) {
        Wagon& wagon = entry.second;
        // A wagon that is driven stands wherever the drive has it from one move to the next: the end of the ride -- the one teardown of a ride -- is the settled change that saves it.
        if (!wagon.unsaved || wagon.ride || now < wagon.save_retry_at) continue;
        persist(wagon);
        if (wagon.unsaved) wagon.save_retry_at = now + std::chrono::milliseconds(static_cast<int64_t>(kSaveRetrySeconds * 1000.0));
    }
}

size_t CaravanService::clear(const std::string& owner_key) {
    // The owner by the character it plays, so a character that logged in again on another port still finds its own
    // wagons; by the connection that spawned them when it plays none any more.
    const auto who = sink_.player(owner_key);
    size_t count = 0;
    for (auto it = wagons_.begin(); it != wagons_.end();) {
        if (!owned_by(it->second, owner_key, who)) {
            ++it;
            continue;
        }
        Wagon& wagon = it->second;
        // The database FIRST (the reviewer review CR4a of the caravans, finding 4): every wagon is a stored vehicle and is taken down for good -- its row, its parts and its crates go with it (nothing ever returns to the stable
        // by itself or by `clear`, docs/caravans-master.md C.8), or it would stand again at the next start with its crates. The wagon is the only live object that can try the deletion again, so a deletion the database
        // REFUSES keeps it standing -- not counted, its driver not got off, the log says so -- and `clear` run again takes it down; a row that was not there is gone already and the wagon goes. The row of a vehicle that
        // is in the stable (a turn-in's fading wagon: `row_gone`) is not the wagon's to delete.
        if (!wagon.row_gone) {
            const auto deletion = sink_.delete_vehicle(wagon.vehicle.guid);
            if (deletion == ICaravanSink::RowDeletion::Failed) {
                spdlog::warn("[Caravan] the vehicle {} of the wagon actor={:#x} could NOT be deleted from the database (it refused): the wagon stays standing and is not taken down; `!caravan clear` takes it down when the database answers",
                             wagon.vehicle.guid, it->first);
                ++it;
                continue;
            }
            spdlog::info("[Caravan] the vehicle {} of the wagon actor={:#x} is {}", wagon.vehicle.guid, it->first,
                         deletion == ICaravanSink::RowDeletion::Deleted ? "deleted from the database" : "not in the database any more (it was gone already)");
            wagon.row_deleted = true;
        }
        it = retire(it, Retirement::Cleared);
        ++count;
    }
    return count;
}

bool CaravanService::take_down(const std::string& vehicle_guid, const std::array<uint32_t, 4>& owner) {
    for (auto it = wagons_.begin(); it != wagons_.end(); ++it) {
        if (it->second.vehicle.guid != vehicle_guid || it->second.params.owner_guid != owner) continue;
        retire(it, Retirement::Deleted);
        return true;
    }
    return false;
}

CaravanService::Reopened CaravanService::reopen(ClientState& cs, const std::string& client_key) {
    Reopened out;
    // A wagon somebody drives, and the one whose crate window is open, are held by their channel: the ride and the window are on it.
    if (driven_by(client_key)) {
        out.refused = "you are on a wagon: get off it first";
        return out;
    }
    if (cs.caravan_views.cargo.window) {
        out.refused = "a crate window is open: close it first";
        return out;
    }
    auto& views = cs.caravan_views.views;
    for (auto it = views.begin(); it != views.end();) {
        // An open still going out is finished by the tick, and closed only if its wagon leaves.
        if (!it->second.delivery.opened) {
            ++it;
            continue;
        }
        unseat_closing_view(cs, client_key, it->first, it->second);
        const bool closed = sink_.close_and_release(cs, client_key, it->second.channel, it->first);
        spdlog::info("[Caravan] close actor={:#x} ch={} to {} (reopened on its owner's request{})", it->first, it->second.channel, client_key, closed ? "" : "; abandoned: the close could not be sent");
        it = views.erase(it);
        ++out.closed;
    }
    return out;
}

std::map<uint64_t, CaravanService::Wagon>::iterator CaravanService::retire(std::map<uint64_t, Wagon>::iterator it, Retirement how) {
    auto& wagon = it->second;
    const bool deleted = how == Retirement::Deleted;
    // A wagon whose row the reset's transaction deleted has none to save while its ride ends, and none to delete below.
    if (deleted) wagon.row_gone = true;
    // CaravanDamage lets go of the wagon (quiet when `closed` is what brought us here: it erased its own entry first), and so does the crates' component: a wagon taken down while its crates were undecided
    // (`clear` deleted the row, the reset's transaction did) must not leave the list of what it laid behind.
    damage_.forget(event_key(it->first));
    sink_.body_gone(it->first);
    if (wagon.dead) sink_.forget_wagon_cargo(wagon.vehicle.guid);
    // Whatever takes the wagon away fails its event, unless the turn-in completed it already: an event ends once, and a second end is quiet.
    end_event(wagon, EventOutcome::Failed);
    // Whoever drives it gets off first, while its view of the wagon is still open to be told so on.
    if (wagon.ride) end_ride(wagon, sink_.connection(wagon.ride->driver_key), deleted ? "the vehicle is deleted" : how == Retirement::TurnedIn ? "its vehicle is turned in" : how == Retirement::LoggedOut ? "its owner's logout timer expired" : "the wagon is taken down");
    // A crate window open on it is closed, and the crates in it go with it -- all but a turn-in's, which are rows of a vehicle that is in the stable.
    take_down_cargo(it->first, wagon, how);
    // A driver a teleport got off is not put back on a wagon that is gone: the carry goes with it.
    if (wagon.carry)
        spdlog::info("[Caravan] {} is not put back on the wagon actor={:#x}: it is taken down; the player stays on foot", wagon.carry->name, it->first);
    spdlog::info("[Caravan] actor={:#x} is taken down{}", it->first,
                 deleted ? ": its vehicle was deleted by the Caravan Master's reset" : how == Retirement::TurnedIn ? ": its vehicle was turned in and is in the stable" : how == Retirement::Destroyed ? ": its wreck is over" : how == Retirement::LoggedOut ? ": its owner's logout timer expired and it is in storage" : "");
    if (deleted) {
        spdlog::info("[Caravan] the vehicle {} of the wagon actor={:#x} was deleted from the database by the reset's own transaction", wagon.vehicle.guid, it->first);
    } else if (how == Retirement::Destroyed) {
        spdlog::info("[Caravan] the vehicle {} of the wagon actor={:#x} {}: nothing is saved, deleted or lost here", wagon.vehicle.guid, it->first,
                     wagon.row_gone ? "was destroyed by the transaction that laid its crates on the ground" : "stays in its row: the database refused the destruction and the crates stayed in it");
    } else if (wagon.row_gone && wagon.dead) {
        // A GM's `clear` that finds a wreck whose crates are down: the row is the destruction's (Destroyed), not a vehicle in the stable, and it is not this wagon's to delete either.
        spdlog::info("[Caravan] the vehicle {} of the wagon actor={:#x} was destroyed by the transaction that laid its crates on the ground: its row is not touched", wagon.vehicle.guid, it->first);
    } else if (wagon.row_gone) {
        // The vehicle is in the stable (a turn-in stabled it): its row is not this wagon's to delete, even for a GM's `clear` that finds the wagon fading -- nothing ever returns a vehicle to the world by the same way it left it.
        spdlog::info("[Caravan] the vehicle {} of the wagon actor={:#x} is in the stable: its row, its parts and its crates are not touched", wagon.vehicle.guid, it->first);
    }
    // (A cleared wagon's row was deleted by `clear` before this teardown began: the database first, so that a deletion it refuses keeps the wagon.)
    const std::array<double, 3> retired_at{wagon.params.x_cm, wagon.params.y_cm, wagon.params.z_cm};
    const auto retired_detach = grounded_detach_of(wagon, retired_at, wagon.params.yaw_deg);
    retired_.emplace(it->first, RetiredWagon{wagon.block_key, retired_detach, wagon.params.yaw_deg});
    return wagons_.erase(it);
}

void CaravanService::start_event(Wagon& wagon, const std::string& preferred_owner) {
    CaravanEvent* events = sink_.events();
    if (!events) return;
    const uint64_t actor = wagon.params.actor.ObjectId;
    // The Defender is the connection that plays the wagon's owner -- found by the character (`owner_connection`), never by a key a connection once had.
    const std::string owner = owner_connection(wagon, preferred_owner);
    // The owner is back (a relog on another port, a re-handshake on the same one: the drop came first): the wagon's event kept running without them (CaravanEvent::disconnected), and the connection that plays
    // them now takes its seat again and is told as a started event tells its owner. This is where a relog rebinds the wagon, the tick that shows it to its owner; a raft's event is rebound too (it is kept
    // across the conversion), so it is before the check of the mode. Nothing for an event whose owner is here.
    if (!owner.empty() && events->rebind_owner(event_key(actor), owner))
        spdlog::info("[Caravan] the wagon actor={:#x} ({}'s) has its owner back in its event: the connection {} is its Defender again", actor, wagon.params.owner_name, owner);
    // A wagon that is dead has had its event, ended Failed at the crate step (`crates_down`) or about to be: its owner being shown it late starts none.
    if (wagon.mode != VehicleMode::Ground || wagon.dead) return;
    // A wagon stood by a restart has no owner connection yet: no event, and the log says so.
    if (owner.empty()) {
        if (!wagon.params.quest) spdlog::info("[Caravan] the wagon actor={:#x} ({}'s) has no event yet: no connection plays its owner", actor, wagon.params.owner_name);
        return;
    }
    // The quest the open carries is the running event's. One whose event is not running (nothing but an end stops an event: the owner's disconnect does not) is stale, and made again below.
    if (wagon.params.quest && !events->of_wagon(event_key(actor))) wagon.params.quest.reset();
    // The quest's own guids, besides the pair the event holds: its two objectives and its reward item (CaravanOpenCodec writes them from the CaravanQuest). Drawn only for an open that does not carry the quest yet,
    // and by VehicleMint::guid like every id a mint draws: a source that gives four zero words (a third of the draws on the machine that found it) is asked again, not given up on. The event is handed this quest
    // (its instance and source actor are put in by `start`): the owner's HUD row, sent with the start, and every member's after are made of it.
    CaravanQuest made;
    if (!wagon.params.quest) {
        std::array<aoc::protocol::emit::CaravanGuid, 3> own{};
        const VehicleMint::IdSource ask = [this] { return sink_.random_instance_id(); };
        for (auto& guid : own) {
            const auto minted = VehicleMint::guid(ask);
            if (!minted) {
                spdlog::warn("[Caravan] the wagon actor={:#x} ({}'s) has no event: the sink gave no guid for its quest", actor, wagon.params.owner_name);
                return;
            }
            guid = minted->words;
        }
        made.objectives = {own[0], own[1]};
        made.start_time = sink_.effect_seconds();   // ActivationStartTime is on the synchronized clock (caravans-actor.md, "Two clocks in one open")
        made.reward_item = own[2];
        made.reward_created = sink_.now_ticks();
    }
    // The SourceActorGuid is the wagon's own CharacterGuid: what both loaded captures hold (caravan_open_loaded_pkt602, caravan_open_other_pkt117, test_caravan_open_codec). The empty capture's (pkt733) is a
    // guid that is none of the wagon's, and unexplained; every wagon here uses its own.
    const auto started = events->start(event_key(actor), owner, wagon.params.caravan_guid, wagon.params.quest ? nullptr : &made);
    if (!started) {
        spdlog::warn("[Caravan] the wagon actor={:#x} ({}'s) has no event: the component refused to start it", actor, wagon.params.owner_name);
        return;
    }
    if (!wagon.params.quest) {
        made.instance = started->instance;
        made.source_actor = started->source_actor;
        wagon.params.quest = made;
    }
    // Loaded -- Event_Defender and field 8 in the open -- follows the EVENT, not the cargo. UNANSWERED by any source: whether an empty wagon's open holds them (retail's one empty open, pkt733, has the quest and
    // neither). The user's decision is an event on every launched wagon, and the alignment is what makes a wagon something the Attackers' side can be set against, so a wagon with an event is shown as a Defender,
    // empty or not. INFERRED.
    wagon.params.loaded = true;
    if (started->created)
        spdlog::info("[Caravan] the wagon actor={:#x} ({}'s) has its event: the owner connection {} is a Defender; the open carries the quest and Event_Defender from now", actor, wagon.params.owner_name, owner);
}

void CaravanService::end_event(Wagon& wagon, EventOutcome outcome) {
    CaravanEvent* events = sink_.events();
    if (!events) return;
    // The component tells the members itself (the toast, the row's delete, the alignment off: CaravanEvent::finish).
    events->end(event_key(wagon.params.actor.ObjectId), outcome);
    wagon.params.quest.reset();
    wagon.params.loaded = false;
    for (auto& [key, cs] : sink_.connections()) {
        const auto view = cs.caravan_views.views.find(wagon.params.actor.ObjectId);
        if (view != cs.caravan_views.views.end()) {
            view->second.event_offer_refresh_owed = false;
            view->second.event_offer_checkpoint = 0;
        }
    }
}

void CaravanService::open(ClientState& cs, const std::string& client_key, uint64_t actor, Wagon& wagon,
                          uint32_t channel, bool viewer_is_owner, TimePoint now) {
    auto params = wagon.params;
    params.viewer_is_owner = viewer_is_owner;
    // Everyone is sent the interactable's state maps, the owner too. Retail's owner open has none and the maps follow
    // seconds later (caravans-actor.md section 3); here the first live `!caravan` of 2026-10-01 drew the wagon and
    // offered no F, the client's own CurrentInputStates staying Busy without them (docs/mounts.md, "Getting on:
    // CurrentInputStates and the F prompt"), and no 78 ever arrived.
    params.state_maps = true;
    const auto& sent = cs.caravan_views.exported;
    CaravanOpenExports known;
    known.class_known = sent.wagon;
    known.rider_animation_class_known = sent.rider_animation;
    known.vehicle_component_class_known = sent.vehicle_component;
    BunchWriter payload;
    size_t split = 0;
    const size_t bits = CaravanOpenCodec::build_payload(params, known, payload, &split);
    auto fragments = frame(payload, split, channel, sink_.open_sequence(cs, channel));
    const size_t count = fragments.size();

    auto& view = cs.caravan_views.views[actor];
    view.channel = channel;
    view.carried.wagon = !known.class_known;
    view.carried.rider_animation = !known.rider_animation_class_known;
    view.carried.vehicle_component = !known.vehicle_component_class_known;
    view.delivery.fragments = std::move(fragments);
    // The open describes the wagon as it was spawned, standing where it stands: a raft, or a wagon under construction, is owed one
    // block that says what it is now, once the open is whole.
    // A dead wagon is owed it too: the open writes the inputs as an idle owner's wagon has them, and the dead wagon's are Busy (`state_block`).
    view.owes_state = wagon.mode != VehicleMode::Ground || wagon.turn_in.pending.has_value() || wagon.dead;
    // And its public stat array is the open's -- key 24, the speeds the wagon has at rest -- whatever the wagon's boost is doing now: a boost
    // that runs is sent to the view once the open is whole, as a change on that key (`reconcile_boost`).
    view.stats_key = CaravanOpenCodec::kStatsArrayKey;
    view.boost_shown = false;
    // What the open says of the wagon's life (INFERRED, docs/caravans-kill.md section 6): `params` carries the Health the wagon has now (0 when dead), bIsDead and Attack Count 1 for a dead wagon, and the quest for as long as
    // its event runs. The combat is NOT in the open: it writes the speed at rest, so a wagon still in combat is brought to the halved one (and bInCombat) by `reconcile_boost`, as any view that lags.
    view.health_shown = params.stats.health;
    view.mana_shown = params.stats.mana;   // the Mana the wagon holds now: a boost's charge is in the open
    view.combat_info_shown = false;
    view.dead_shown = wagon.dead;
    view.second_owed = false;
    view.quest_held = params.quest.has_value();
    view.event_offer_refresh_owed = false;
    view.event_offer_checkpoint = 0;
    view.failed_shown = wagon.failed;
    view.reopen_owed = false;
    view.unstuck_cooldown_shown = false;
    view.utility_cooldowns_shown = 0;
    view.road_mod_shown = wagon.road_mod;
    view.node_mod_shown = wagon.node_boons.base_mod;
    view.road_effect_shown = params.road_effect_record;
    view.node_effects_shown.clear();
    view.effects_key = params.road_effect_record ? CaravanOpenCodec::kEffectsArrayKey : 0;
    sink_.deliver(cs, client_key, channel, view.delivery);
    // The client holds the classes once the open that carried them is whole.
    if (view.delivery.opened) {
        cs.caravan_views.exported.add(view.carried);
        if (view.owes_state) settle_owed(cs, client_key, actor, wagon, view, now);
        if (wagon.character_mesh_needed && !view.character_mesh_exported)
            export_character_mesh(cs, client_key, wagon, view);
        reconcile_boost(cs, client_key, wagon, view);
        reconcile_rider(cs, client_key, wagon, view);
        reconcile_unstuck_cooldown(cs, client_key, wagon, view, viewer_is_owner, now);
    }
    spdlog::info("[Caravan] open actor={:#x} ch={} to {} as {} ({} bits in {} fragments, {}{})", actor, channel,
                 client_key, viewer_is_owner ? "its owner's" : "another player's", bits, count, describe(view.carried),
                 wagon.mode == VehicleMode::Ground ? "" : wagon.mode == VehicleMode::Water ? "; a raft" : "; under construction");
}

bool CaravanService::step_relic_deliveries(::ClientTable& clients, TimePoint now,
                                          const std::array<uint32_t, 4>& turning_in_owner) {
    // Once per wagon, not per viewer. Restored wagons and offline owners use
    // the same durable transfer as a wagon currently being driven.
    std::map<std::array<uint32_t, 4>, std::vector<StabledVehicle>> recovered;
    for (auto& [actor, wagon] : wagons_) {
        // A queued snapshot must not be followed by a sibling's new write;
        // adopting that earlier snapshot would put its removed cargo back.
        if (recovered.count(wagon.params.owner_guid)) continue;
        if (wagon.row_gone || wagon.row_deleted || wagon.logout_unresolved || wagon.vehicle.state != StabledVehicle::kActive ||
            wagon.vehicle.type != StabledVehicle::kCaravan)
            continue;
        // A wreck delivers no relic cargo, but one whose delivery ended unresolved (the COMMIT's reply lost, the re-read failed) is READ AGAIN until its store is known: the crates are laid on the ground from that copy
        // (`crates_down`), and a crate the delivery took may be in the Reliquary already. Only the recovery runs for it, never a delivery, until its death is decided (`failed`).
        if (wagon.dead ? (!wagon.relic_cargo_unresolved || wagon.failed)
                       : (wagon.turn_in.active() || wagon.conversion || wagon.unstuck.casting() || wagon.unstuck.previewing()))
            continue;
        if ((wagon.vehicle.crates.held() || wagon.relic_cargo_unresolved) && now >= wagon.relic_delivery_retry) {
            try {
                const auto result = sink_.deliver_relic_cargo(
                    wagon.params.owner_guid, wagon.vehicle,
                    {wagon.params.x_cm, wagon.params.y_cm, wagon.params.z_cm}, wagon.relic_cargo_unresolved);
                if (result.recovered_vehicles && !result.unresolved)
                    recovered.emplace(wagon.params.owner_guid, *result.recovered_vehicles);
                wagon.relic_cargo_unresolved = result.unresolved;
                wagon.relic_delivery_refused = !result.why.empty();
                if (result.store && !result.unresolved) {
                    if (*result.store != wagon.vehicle.crates) wagon.relic_cargo_dirty = true;
                    wagon.vehicle.crates = *result.store;
                }
                if (result.unresolved || !result.why.empty())
                    wagon.relic_delivery_retry = now + seconds_of(kSaveRetrySeconds);
                else
                    wagon.relic_delivery_retry = {};
            } catch (const std::exception& error) {
                wagon.relic_cargo_unresolved = true;
                wagon.relic_delivery_refused = true;
                wagon.relic_delivery_retry = now + seconds_of(kSaveRetrySeconds);
                spdlog::warn("[NodeRelics] caravan {} cargo delivery needs an authoritative read: {}",
                             wagon.vehicle.guid, error.what());
            }
        }
        if (wagon.dead || !wagon.relic_cargo_dirty || wagon.relic_cargo_unresolved) continue;
        bool sent = true;
        for (auto& [key, cs] : clients)
            if (cs.caravan_views.cargo.containers.count(actor))
                sent = cargo_.send_storage(cs, key, wagon.params, wagon.vehicle.crates) && sent;
        wagon.relic_cargo_dirty = !sent;
    }
    // Reconciliation can retire missing actors, so defer it until iteration
    // ends. The full owner list also repairs other uncertain cargo moves.
    for (const auto& [owner, vehicles] : recovered) vehicles_read(owner, vehicles);
    return !recovered.count(turning_in_owner);
}

void CaravanService::tick(::ClientTable& clients, double radius_cm, int tick_ms, int opens_per_tick, TimePoint now) {
    step_logouts(now);
    // A place the database refused to save is saved again, on every call and at its own cadence: nothing else would ever save it while the wagon idles (the reviewer review CR4a, finding 3).
    retry_unsaved(now);
    // The constructions first, and on their own step: a countdown every ~67 ms is asked of every call, where the rest waits for the
    // world objects' cadence below.
    step_conversions(clients, now);
    // A driver a teleport got off, and a boost whose 15 s are up, are as little a matter for the world objects' cadence as a countdown -- nor is the end of
    // the Unstuck's cast, and the landing 64 ms after its relocation is a step of a few frames.
    step_carries(now);
    step_boosts(now);
    step_mana_regen(now);
    step_utility_auras(now);
    step_unstucks(clients, now);
    // A turn-in's countdown and the fade after it are as little a matter for the world objects' cadence: the set-down is due when it is due.
    step_turn_ins(clients, now);
    // A killed wagon's crates, its failure, the speed restore of a wagon in combat and the close of its wreck are as little a matter for the world objects' cadence: they are due when they are due (CaravanDamage).
    step_damage(clients, now);
    // The drive's relay to the other connections is on its own ~67 ms step, as retail's simulated proxy updates are.
    step_relays(clients, now);
    // Physical wagon coordinates, even at rest; node level changes are observed on the very next call.
    for (auto& [actor, wagon] : wagons_) refresh_road(wagon);
    if (now < next_tick_) return;
    next_tick_ = now + std::chrono::milliseconds(tick_ms);
    end_lost_rides();
    if (wagons_.empty() && retired_.empty()) return;
    step_relic_deliveries(clients, now);

    const double close_radius = radius_cm * aoc::world::MonsterPopulation::kCloseRadiusScale;
    for (auto& [client_key, cs] : clients) {
        if (cs.phase < ClientState::CONNECTED || !cs.world_bootstrap_complete || !cs.position_current) continue;
        const auto& at = *cs.position_current;
        // Whose connection this is by the character it plays, not by its address: an owner who logs in again on
        // another port is still the owner of its wagons.
        const auto viewer = CharacterGuidCodec::parse(cs.char_id);
        const auto owns = [&viewer](const Wagon& wagon) { return viewer && *viewer == wagon.params.owner_guid; };
        const auto distance = [&at](const Wagon& wagon) {
            return std::hypot(wagon.params.x_cm - at[0], wagon.params.y_cm - at[1]);
        };
        auto& views = cs.caravan_views.views;

        sink_.reclaim_channels(cs);

        // Pass 0: what `clear` took down, views flagged for Unstuck landing reopen, and the wagons its viewer has left behind --
        // not the viewer's own, which is in reach wherever it stands. Never mid-delivery: an open still going out is pass 1's to
        // finish and a later tick's to close. Not held for the traffic window: a close is not one of the sends it holds back.
        for (auto it = views.begin(); it != views.end();) {
            if (!it->second.delivery.opened) {
                ++it;
                continue;
            }
            const auto live = wagons_.find(it->first);
            if (live != wagons_.end() && !it->second.reopen_owed && (owns(live->second) || distance(live->second) <= close_radius)) {
                ++it;
                continue;
            }
            if (it->second.reopen_owed && cs.caravan_views.cargo.window && *cs.caravan_views.cargo.window == it->first) {
                cs.caravan_views.cargo.window.reset();
                if (!cargo_.tell_closed(cs, client_key))
                    spdlog::warn("[Caravan] the close of the crate window of the wagon actor={:#x} could not be sent to {}", it->first, client_key);
            }
            // Closed, or abandoned where the close could not go out: either way nothing is left of it here.
            unseat_closing_view(cs, client_key, it->first, it->second);
            const bool closed = sink_.close_and_release(cs, client_key, it->second.channel, it->first);
            spdlog::info("[Caravan] close actor={:#x} ch={} to {} ({}{})", it->first, it->second.channel, client_key,
                         live == wagons_.end() ? "taken down" : it->second.reopen_owed ? "reopened after Unstuck landing" : "out of range",
                         closed ? "" : "; abandoned: the close could not be sent");
            it = views.erase(it);
        }

        // A full ack window holds every send below (world_traffic_window.h).
        if (!cs.world_traffic_ready(client_key)) continue;

        // Pass 1: an open still in flight, and the state a view that is whole is owed (a wagon that changed mode while its open
        // was going out, or that is a raft or under construction as the open was built).
        for (auto& [actor, view] : views) {
            if (!view.delivery.opened) {
                sink_.deliver(cs, client_key, view.channel, view.delivery);
                if (view.delivery.opened) cs.caravan_views.exported.add(view.carried);
            }
            // Doomed pre-Unstuck view: wait for Pass 0 next tick to close and Pass 2 to reopen fresh instead of sending ReplicatedMovement.
            if (view.reopen_owed) continue;
            if (view.delivery.opened && view.owes_state) {
                const auto live = wagons_.find(actor);
                if (live == wagons_.end()) {   // taken down: pass 0 closes it
                    view.owes_state = false;
                    view.owes_completion = false;
                } else {
                    settle_owed(cs, client_key, actor, live->second, view, now);
                }
            }
            // The speed boost, for a view that is whole: the speeds its connection holds are brought to the wagon's own -- a viewer whose open
            // went out while a boost ran, and a change whose send did not go -- and so are the driver's own.
            if (view.delivery.opened) {
                if (const auto live = wagons_.find(actor); live != wagons_.end()) {
                    // Keep delivered quest data separate from the local UI refresh, so death still deletes it if that refresh fails.
                    if (!live->second.params.quest) {
                        view.event_offer_refresh_owed = false;
                        view.event_offer_checkpoint = 0;
                    } else if (!view.quest_held) {
                        auto blocks = CaravanOpenCodec::quest_consumer_block(live->second.params);
                        const auto alignment = CaravanOpenCodec::alignment_block(live->second.params);
                        blocks.write_bit_range(alignment.data(), 0, alignment.bit_pos());
                        if (sink_.wagon_blocks(cs, client_key, view.channel, blocks)) {
                            view.quest_held = true;
                            view.event_offer_refresh_owed = true;
                            view.event_offer_checkpoint = cs.reliable_resend.checkpoint();
                        }
                    }
                    // Channel sequencing is independent (protocol notes); wait for the consumer and earlier wagon receipts.
                    if (view.event_offer_refresh_owed && !cs.reliable_resend.pending_through(view.channel, view.event_offer_checkpoint) &&
                        !cs.reliable_resend.ever_forgotten(view.channel) && sink_.refresh_event_offer(client_key))
                        view.event_offer_refresh_owed = false;
                    if (live->second.character_mesh_needed && !view.character_mesh_exported)
                        export_character_mesh(cs, client_key, live->second, view);
                    reconcile_owner_boost(cs, client_key, live->second);   // the driver's own array first, as `sync_boost` sends it
                    reconcile_boost(cs, client_key, live->second, view);
                    reconcile_rider(cs, client_key, live->second, view);
                    reconcile_unstuck_cooldown(cs, client_key, live->second, view, owns(live->second), now);
                }
            }
        }

        // Pass 2: wagons newly in reach.
        int opened = 0;
        for (auto& [actor, wagon] : wagons_) {
            if (opened >= opens_per_tick) break;
            if (views.count(actor)) continue;
            // A wagon that is leaving -- its vehicle is in the stable, it only fades -- is shown to nobody who comes into range late, the owner included.
            if (wagon.turn_in.retiring || wagon.logout_unresolved) continue;
            const bool owner = owns(wagon);
            if (!owner && distance(wagon) > radius_cm) continue;
            // A wagon a restart stood had nobody to be its Defender: its owner is here now, and the open that goes out below carries the event this starts. (A wagon that has its event answers at once.)
            if (owner) start_event(wagon, client_key);
            // Not while its last channel here is still closing, and not at all once that channel was retired with
            // the close unsettled: the pool's rule, with a `continue` -- a `break` would let one waiting wagon hold
            // back every wagon after it (world_objects.inl).
            if (!cs.population_channels.may_open(actor)) continue;
            // None free: the pool is spent, and the next tick asks again.
            const auto channel = sink_.acquire_channel(cs, actor);
            if (!channel) break;
            open(cs, client_key, actor, wagon, channel, owner, now);
            ++opened;
        }
    }

    // A retired wagon no connection has a view of any more: its block goes back.
    for (auto it = retired_.begin(); it != retired_.end();) {
        const uint64_t actor = it->first;
        const bool viewed = std::any_of(clients.begin(), clients.end(), [actor](const auto& connection) {
            return connection.second.caravan_views.views.count(actor) > 0;
        });
        if (viewed) {
            ++it;
            continue;
        }
        sink_.release_block(it->second.block_key);
        it = retired_.erase(it);
    }
}

// ---- driving (docs/caravans.md M7.2 "as built"; docs/caravans-driving.md sections 2, 4 and 6) ----------------------------

namespace {

void append(BunchWriter& out, const BunchWriter& block) { out.write_bit_range(block.data(), 0, block.bit_pos()); }

// The name design/ability-definitions.json gives one of the wagon's six abilities, for the log; the record itself when it is none of them.
std::string ability_name(uint64_t record) {
    for (size_t slot = 0; slot < CaravanOpenCodec::kAbilities.size(); ++slot)
        if (CaravanOpenCodec::kAbilities[slot] == record) return CaravanOpenCodec::kAbilityNames[slot];
    return fmt::format("an ability of record {:#x}", record);
}

}  // namespace

std::optional<CaravanService::Pose> CaravanService::pose(uint64_t actor) const {
    const auto found = wagons_.find(actor);
    if (found == wagons_.end()) return std::nullopt;
    const auto& params = found->second.params;
    return Pose{{params.x_cm, params.y_cm, params.z_cm}, params.yaw_deg};
}

std::optional<CaravanService::Pose> CaravanService::driven_pose(const std::string& client_key) const {
    const auto* wagon = driven_by(client_key);
    if (!wagon) return std::nullopt;
    const auto& params = wagon->params;
    return Pose{{params.x_cm, params.y_cm, params.z_cm}, params.yaw_deg};
}

std::string CaravanService::driver_of(uint64_t actor) const {
    const auto found = wagons_.find(actor);
    if (found == wagons_.end() || !found->second.ride) return std::string();
    return found->second.ride->driver_key;
}

CaravanService::Wagon* CaravanService::driven_by(const std::string& client_key) {
    for (auto& [actor, wagon] : wagons_)
        if (wagon.ride && wagon.ride->driver_key == client_key) return &wagon;
    return nullptr;
}

const CaravanService::Wagon* CaravanService::driven_by(const std::string& client_key) const {
    for (const auto& [actor, wagon] : wagons_)
        if (wagon.ride && wagon.ride->driver_key == client_key) return &wagon;
    return nullptr;
}

bool CaravanService::drives(const std::string& client_key, uint32_t channel) const {
    const auto* wagon = driven_by(client_key);
    return wagon && wagon->ride->channel == channel;
}

bool CaravanService::drives_a_wagon(const std::string& client_key) const { return driven_by(client_key) != nullptr; }

double CaravanService::max_move_speed(const std::string& client_key) const {
    const double basic_cap = static_cast<double>(BasicCaravan::boosted().move_speed);
    const auto* wagon = driven_by(client_key);
    if (!wagon) return basic_cap;
    const auto boosted = speeds_of(*wagon, true);
    return (std::max)({basic_cap, static_cast<double>(boosted.move_speed), static_cast<double>(boosted.move_speed_water)});
}

std::optional<CaravanService::DeckWagon> CaravanService::deck_wagon_of(uint64_t object, uint32_t server,
                                                                       uint32_t randomizer) const {
    for (const auto& [actor, wagon] : wagons_) {
        if (wagon.dead || (wagon.mode != VehicleMode::Ground && wagon.mode != VehicleMode::Water)) continue;
        const auto& id = wagon.params.actor;
        if (id.ServerId != server || id.Randomizer != randomizer) continue;
        if (wagon.mode == VehicleMode::Ground && CaravanOpenCodec::trailer_mesh(id).ObjectId == object) {
            return DeckWagon{actor, wagon.mode, {wagon.params.x_cm, wagon.params.y_cm, wagon.params.z_cm},
                             wagon.params.yaw_deg, 0.0, false};
        }
        if (CaravanOpenCodec::character_mesh(id).ObjectId == object) {
            return DeckWagon{actor, wagon.mode, {wagon.params.x_cm, wagon.params.y_cm, wagon.params.z_cm},
                             wagon.params.yaw_deg, kCaravanMeshBelowRootCm, true};
        }
    }
    return std::nullopt;
}

std::optional<CaravanService::DeckWagon> CaravanService::deck_wagon_of(const aoc::wire::PackedCharacterMove& move) const {
    if (!move.base_inline) return deck_wagon_of(move.base_object, move.base_server, move.base_randomizer);
    // Convert to Raft packets 398/403 name CharacterMesh0 inline before its export at packet 406.
    if (move.base_subobject != aoc::wire::PackedCharacterMove::BaseSubobject::CharacterMesh0) return std::nullopt;
    const auto mesh = CaravanOpenCodec::character_mesh({move.base_object, move.base_server, move.base_randomizer});
    return deck_wagon_of(mesh.ObjectId, mesh.ServerId, mesh.Randomizer);
}

std::optional<CaravanService::DeckWagon> CaravanService::deck_wagon_of_actor(uint64_t actor,
                                                                             bool character_mesh) const {
    const auto found = wagons_.find(actor);
    if (found == wagons_.end()) return std::nullopt;
    const auto& wagon = found->second;
    if (wagon.dead || (wagon.mode != VehicleMode::Ground && wagon.mode != VehicleMode::Water)) return std::nullopt;
    if (!character_mesh && wagon.mode != VehicleMode::Ground) return std::nullopt;
    return DeckWagon{actor, wagon.mode, {wagon.params.x_cm, wagon.params.y_cm, wagon.params.z_cm},
                     wagon.params.yaw_deg, character_mesh ? kCaravanMeshBelowRootCm : 0.0, character_mesh};
}

bool CaravanService::wagon_part_known_to(const ClientState& viewer, const DeckWagon& deck) const {
    const auto found = viewer.caravan_views.views.find(deck.actor);
    if (found == viewer.caravan_views.views.end() || !found->second.delivery.opened) return false;
    return !deck.character_mesh || found->second.character_mesh_exported;
}

void CaravanService::export_character_mesh(ClientState& cs, const std::string& client_key, const Wagon& wagon,
                                           CaravanViews::View& view) {
    if (view.character_mesh_exported || !view.delivery.opened) return;
    std::vector<ExportEntry> entries;
    entries.push_back(CaravanRideCodec::character_mesh_export(wagon.params.actor));
    BunchWriter exports;
    PackageMapExporter::write_export_section(exports, entries);
    if (sink_.controller_exports(cs, client_key, exports)) view.character_mesh_exported = true;
}

void CaravanService::ensure_character_mesh_exported(uint64_t actor) {
    const auto found = wagons_.find(actor);
    if (found == wagons_.end()) return;
    Wagon& wagon = found->second;
    wagon.character_mesh_needed = true;
    for (auto& [key, cs] : sink_.connections()) {
        const auto view = cs.caravan_views.views.find(actor);
        if (view != cs.caravan_views.views.end() && view->second.delivery.opened &&
            !view->second.character_mesh_exported) {
            export_character_mesh(cs, key, wagon, view->second);
        }
    }
}

std::string CaravanService::why_not_ride(const ClientState& cs, const std::string& client_key, const Wagon& wagon,
                                         const std::optional<CaravanPlayer>& player) const {
    if (!player) return "its connection plays no character in the world";
    if (player->guid != wagon.params.owner_guid) return "the wagon is " + wagon.params.owner_name + "'s";
    if (wagon.dead) return "the wagon is destroyed";
    if (wagon.logout_unresolved) return "the caravan's logout outcome is not known yet";
    if (wagon.ride) return "it is ridden already, by " + wagon.ride->rider.name;
    if (driven_by(client_key)) return "it drives another wagon";
    if (cs.active_mount && cs.active_mount->ridden) return "it is on a mount";
    // At a boat's helm (the boats lane, net/game_server/boats.inl): one vehicle at a time; taking a helm gets a driver off its wagon first.
    // Its own boat's, or a guest's at another player's -- not its own boat's while a guest sails it (docs/boats.md 4.14).
    if (cs.at_a_boat_helm()) return "it is at a boat's helm";
    const auto view = cs.caravan_views.views.find(wagon.params.actor.ObjectId);
    if (view == cs.caravan_views.views.end() || !view->second.delivery.opened)
        return "the wagon is not open on its connection";
    return std::string();
}

bool CaravanService::interact(ClientState& cs, const std::string& client_key, const FIntrepidNetworkGUID& interactable,
                              std::optional<uint16_t> zone_id) {
    // A wagon's InteractableComponent is its actor's id + 18, under the actor's own server id and randomizer.
    if (interactable.ObjectId < CaravanOpenCodec::kInteractableOffset) return false;
    const uint64_t actor = interactable.ObjectId - CaravanOpenCodec::kInteractableOffset;
    const auto found = wagons_.find(actor);
    if (found == wagons_.end()) return false;
    Wagon& wagon = found->second;
    if (interactable.ServerId != wagon.params.actor.ServerId || interactable.Randomizer != wagon.params.actor.Randomizer)
        return false;

    const uint16_t zone = zone_id.value_or(0);
    const auto player = sink_.player(client_key);
    const std::string who = player ? player->name : client_key;
    // Which of F and G is which is what this line settles at the first live press (caravans-driving.md section 2).
    spdlog::info("[Caravan] {} presses zone {} on wagon actor={:#x}{}", who, zone, actor, zone_id ? "" : " (none sent)");
    if (wagon.dead) {
        // Its four inputs are Busy (the death tick's interactable): the client offers nothing, and a press that gets here -- a modified client's -- is answered with nothing, whichever key it is (F, the ride, or the crowbar).
        spdlog::info("[Caravan] the wagon actor={:#x} is destroyed: nothing is offered", actor);
        return true;
    }
    if (wagon.turn_in.active()) {
        // Its inputs are Busy (the turn-in's own blocks): the client offers nothing, and a press that gets here -- a modified client's -- is answered with nothing.
        spdlog::info("[Caravan] the wagon actor={:#x} is {}: nothing is offered", actor, wagon.turn_in.retiring ? "closing, its vehicle is in the stable" : "being turned in");
        return true;
    }
    if (wagon.conversion) {
        // The crate store's input offers Caravan_Conversion_Cancel while the wagon is built, and the ride input is shut: whichever
        // key it was, there is nothing to answer yet (docs/caravans.md M7.7).
        spdlog::info("[Caravan] the wagon actor={:#x} is under construction: Caravan_Conversion_Cancel (the interaction its zone 0 offers "
                     "now) is not built yet, and nothing else is offered", actor);
        return true;
    }
    if (zone == CaravanRideCodec::kCargoInput) {
        // F: the crate window (docs/caravans.md M7.3). The owner's, at an idle wagon whose open is whole on its connection; anyone else's press is the
        // crowbar's, which is not built.
        const auto refusal = why_not_cargo(cs, wagon, player);
        if (!refusal.empty()) {
            spdlog::info("[Caravan] {} is not let at the crate store of the wagon actor={:#x}: {}", who, actor, refusal);
            return true;
        }
        // A store the wagon does not know is not shown (the reviewer review CR4b, finding A): its copy may be what the database held before a move that committed.
        if (const auto unknown = why_store_unknown(client_key); !unknown.empty()) {
            spdlog::info("[Caravan] {} is not let at the crate store of the wagon actor={:#x}: {}", who, actor, unknown);
            return true;
        }
        // OwnerInfo's active storage names the node the vehicle was stabled at, as retail's does (a GM's wagon has none, `kGmWagonNode`).
        cargo_.open(cs, client_key, wagon.params, wagon.vehicle.crates, cs.caravan_views.views.at(actor), wagon.vehicle.stabled_node);
        return true;
    }
    if (zone != CaravanRideCodec::kRideInput) {
        spdlog::info("[Caravan] zone {} of a wagon is no input this server answers", zone);
        return true;
    }
    const auto refusal = why_not_ride(cs, client_key, wagon, player);
    if (!refusal.empty()) {
        spdlog::info("[Caravan] {} is not let on the wagon actor={:#x}: {}", who, actor, refusal);
        return true;
    }
    const auto rider = sink_.rider(client_key);
    if (!rider) {
        spdlog::info("[Caravan] {} is not let on the wagon actor={:#x}: the server has no pawn for it", who, actor);
        return true;
    }
    ride(cs, client_key, wagon, *rider, cs.caravan_views.views.at(actor).channel);
    return true;
}

void CaravanService::ride(ClientState& cs, const std::string& client_key, Wagon& wagon, const CaravanRider& rider,
                          uint32_t channel) {
    refresh_road(wagon);
    const FIntrepidNetworkGUID& id = wagon.params.actor;

    // A player that gets on has left the crate window it had open (the client closes its own: no capture shows a 438 for it).
    if (cs.caravan_views.cargo.window) {
        spdlog::info("[Caravan] {} gets on the wagon actor={:#x}: its crate window of the wagon actor={:#x} is closed", rider.name, id.ObjectId,
                     *cs.caravan_views.cargo.window);
        cs.caravan_views.cargo.window.reset();
    }

    // The ride is the wagon's from the first send on: moves on its channel are read for it from here, and a failed send
    // below is still undone by getting off.
    CaravanDrive::Handling handling;
    handling.turn_rate_deg_per_second = wagon.sheet.turn_rate;
    wagon.ride = Ride{client_key,
                      rider,
                      channel,
                      CaravanDrive({wagon.params.x_cm, wagon.params.y_cm, wagon.params.z_cm}, wagon.params.yaw_deg,
                                   handling),
                      0,
                      0};
    // The driver's owner-only stat array is sent whole below; its key advances only if that send succeeds.

    // The order is ride_mount's, which is retail's (game_server_inventory.inl: the controller first, the rider's own seat
    // last -- sent the other way round the client is told its own pawn has no controller while it still possesses it and
    // lets go of a character it has nothing to replace with).
    // 0. What the character ran on foot ends: once the controller is the wagon's the client sends no release for it.
    sink_.leave_foot(cs, client_key);
    // 1. ClientRestart: the controller possesses the wagon.
    if (!sink_.possess(cs, client_key, id)) spdlog::warn("[Caravan] {} could not be given control of the wagon", rider.name);
    // 2. The riding camera, and the wagon's own bar (plus any installed Caravan_Utility_* ability at slot 7).
    sink_.camera_mode(cs, client_key);
    std::vector<uint64_t> extra_abilities;
    if (aoc::balance::caravan_utility_abilities_enabled()) {
        for (const auto& slot : wagon.utilities)
            if (slot.spec.ability_id) extra_abilities.push_back(slot.spec.ability_id);
    }
    const auto bar = extra_abilities.empty() ? CaravanRideCodec::vehicle_bar() : CaravanRideCodec::vehicle_bar(extra_abilities);
    const bool bar_sent = sink_.vehicle_bar(cs, client_key, bar);
    if (!bar_sent) spdlog::warn("[Caravan] The vehicle bar could not be sent to {}", rider.name);
    // What the bar is, slot by slot, as it went out -- the line the next live round reads the UI against -- and what the one ability with a stat
    // cost needs: the boost costs Mana, and the wagon's public sheet holds 1 of 1 (docs/caravans.md M7.7d, "the vehicle bar").
    {
        std::string slots;
        for (const auto& slot : bar) slots += fmt::format("{}slot {} {}", slots.empty() ? "" : ", ", slot.slot, ability_name(slot.ability_id));
        spdlog::info("[Caravan] {}'s vehicle bar (bank {}, instigator Vehicle) {}: {}; {} costs {} Mana, and the wagon's public sheet holds {}", rider.name,
                     static_cast<int>(aoc::protocol::emit::ActionbarCodec::kVehicleBar), bar_sent ? "was sent" : "could not be sent", slots,
                     CaravanOpenCodec::kAbilityNames[CaravanOpenCodec::kSpeedBoostSlot], BasicCaravan::kBoostManaCost, mana_note(wagon.params.stats));
    }
    // 3. The animation of getting on, which the interactable plays for the character that used it.
    if (!sink_.component_rpc(cs, client_key, channel, CaravanOpenCodec::component_at(id, CaravanOpenCodec::kInteractableOffset),
                             CaravanRideCodec::kInteractionAnimationField, MountLinkCodec::kInteractableFields,
                             CaravanRideCodec::interaction_animation(CaravanOpenCodec::reference_of(rider.pawn), CaravanRideCodec::kRideInput)))
        spdlog::warn("[Caravan] The mounting animation for {} could not be sent", rider.name);
    // 4. The controller attached to the wagon's capsule with the wagon as its Pawn. The capsule is not in the wagon's open:
    //    its export goes first, in a bunch of its own. A raft's driver is seated on the wagon's CharacterMesh0 -- the hull the raft is
    //    drawn on -- which the open does not export either (retail's conversion does, to the player's pawn channel): that export goes in
    //    the same bunch, once per connection (docs/caravans-driving.md section 3).
    const bool raft = wagon.mode == VehicleMode::Water;
    CaravanViews::View* view = nullptr;
    if (const auto found = cs.caravan_views.views.find(id.ObjectId); found != cs.caravan_views.views.end()) view = &found->second;
    const bool exports_hull = raft && !(view && view->character_mesh_exported);
    {
        std::vector<ExportEntry> entries;
        entries.push_back(CaravanRideCodec::collision_cylinder_export(id));
        if (exports_hull) entries.push_back(CaravanRideCodec::character_mesh_export(id));
        BunchWriter exports;
        PackageMapExporter::write_export_section(exports, entries);
        const bool exported = sink_.controller_exports(cs, client_key, exports);
        // An export that could not go out is owed again to the next ride: the seat below names a component the client does not know yet.
        if (exported && exports_hull && view) view->character_mesh_exported = true;
        if (!exported || !sink_.controller_blocks(cs, client_key, CaravanRideCodec::controller_attached(id)))
            spdlog::warn("[Caravan] {} could not be attached to the wagon it drives", rider.name);
    }
    // 5. The wagon becomes its driver's: handed over, who is on it, what it can do, what the client predicts with, and its
    //    ride input shut. One reliable burst on its channel.
    {
        BunchWriter blocks;
        append(blocks, CaravanRideCodec::handed_over(CaravanOpenCodec::reference_of(rider.controller), CaravanOpenCodec::reference_of(rider.player_state)));
        append(blocks, CaravanRideCodec::rider_ptr(id, CaravanOpenCodec::reference_of(rider.pawn)));
        append(blocks, extra_abilities.empty() ? CaravanRideCodec::known_abilities(id)
                                               : CaravanRideCodec::known_abilities(id, extra_abilities));
        const auto speeds = speeds_of(wagon, wagon.boost.has_value());
        append(blocks, CaravanRideCodec::owner_stats(id, owner_stats_of(wagon, speeds), BasicCaravan::kOwnerStatsArrayKey));
        append(blocks, CaravanRideCodec::ride_interaction(id, CaravanOpenCodec::reference_of(rider.pawn)));
        if (!sink_.wagon_blocks(cs, client_key, channel, blocks)) {
            spdlog::warn("[Caravan] The wagon could not be handed to {}", rider.name);
        } else {
            wagon.ride->owner_stats_opened = true;
            wagon.ride->owner_stats_key = BasicCaravan::kOwnerStatsArrayKey;
            wagon.ride->boost_shown = wagon.boost.has_value();
            wagon.ride->road_mod_shown = wagon.road_mod;
            wagon.ride->node_mod_shown = wagon.node_boons.base_mod;
        }
    }
    // 6. Only now the rider's own seat, on the wagon's mesh at its socket -- TrailerMesh on land, the hull (CharacterMesh0) on a raft --
    //    and its MountPtr.
    if (!sink_.pawn_blocks(cs, client_key, raft ? CaravanRideCodec::raft_seat(id) : CaravanRideCodec::seat(id)))
        spdlog::warn("[Caravan] The seat for {} could not be sent", rider.name);
    if (!sink_.pawn_blocks(cs, client_key, MountLinkCodec::mounted(rider.interact_info, id.ObjectId, id.ServerId, id.Randomizer)))
        spdlog::warn("[Caravan] The wagon link for {} could not be sent", rider.name);
    // What the live round is read from: which vehicle it was, which of its meshes the rider was seated on, at which socket, and whether the
    // hull's export went out with this ride (a raft's second ride finds it sent).
    spdlog::info("[Caravan] {} gets on the wagon actor={:#x} (zone {}, channel {}, {}seated on its {} at socket {}{})", rider.name,
                 id.ObjectId, CaravanRideCodec::kRideInput, channel, raft ? "a raft: " : "",
                 raft ? "CharacterMesh0" : "TrailerMesh", CaravanRideCodec::kSeatSocket,
                 !raft ? "" : exports_hull ? "; its CharacterMesh0 was exported with this ride" : "; its CharacterMesh0 was exported before");
    reconcile_riders(sink_.connections(), wagon);
    sink_.driver_ride_started(client_key);
}

void CaravanService::drove(ClientState& cs, const std::string& client_key, uint32_t channel,
                           const aoc::wire::PackedCharacterMove& move, bool accept_movement) {
    auto* wagon = driven_by(client_key);
    if (!wagon || wagon->ride->channel != channel) return;
    Ride& ride = *wagon->ride;
    // The client is trusted, as retail trusts it (3 corrections in 2513 moves): the wagon is where the move says. A place
    // outside the world is not followed; the move is answered all the same, or the client's saved moves pile up to its
    // limit of 96. Reordered/duplicate packets likewise leave the drive alone, including its input and timestamp.
    if (accept_movement && valid_character_position(move.location)) {
        ride.drive.apply(move);
        const auto& at = ride.drive.location();
        wagon->params.x_cm = at[0];
        wagon->params.y_cm = at[1];
        wagon->params.z_cm = at[2];
        wagon->params.yaw_deg = ride.drive.yaw_deg();
        cs.facing_deg = ride.drive.yaw_deg();
        body_follows(*wagon);
        // Where the driver would stand if it got off here is its position to save, as a mount's saddle is: the driver sends no step of its
        // own while it drives. No owner check per move -- only the owner can ride (`interact` refuses anyone else) and `end_lost_rides` ends a
        // ride whose connection plays another character, so the character on this connection is the owner.
        sink_.rider_stands(client_key, grounded_detach_of(*wagon, at, ride.drive.yaw_deg()));
    }
    // About one answer to every two moves, naming the newest (caravans-driving.md 6.3).
    if (++ride.seen % 2 == 0 &&
        sink_.wagon_unreliable(cs, client_key, channel, MountMoveAckCodec::block(move.timestamp_bits)))
        ++ride.answered;
}

bool CaravanService::dismount(ClientState& cs, const std::string& client_key, const std::string& why) {
    auto* wagon = driven_by(client_key);
    if (!wagon) return false;
    end_ride(*wagon, &cs, why);
    return true;
}

void CaravanService::forget_connection(const std::string& client_key) {
    if (auto* wagon = driven_by(client_key)) end_ride(*wagon, nullptr, "its connection is gone");
    // A driver a teleport got off and was to put back on is not put back on a connection that is gone, or starts again.
    for (auto& [actor, wagon] : wagons_) {
        if (!wagon.carry || wagon.carry->driver_key != client_key) continue;
        spdlog::info("[Caravan] {} is not put back on the wagon actor={:#x}: its connection is gone; the player stays on foot and the wagon stays where it "
                     "was, at ({:.0f}, {:.0f}, {:.0f})", wagon.carry->name, actor, wagon.params.x_cm, wagon.params.y_cm, wagon.params.z_cm);
        wagon.carry.reset();
    }
}

void CaravanService::set_logout_despawn_delay(std::chrono::milliseconds delay) {
    if (delay.count() < 0) throw std::invalid_argument("A caravan logout delay cannot be negative");
    logout_delay_ = delay;
}

void CaravanService::owner_logged_out(const std::string& client_key, TimePoint now) {
    if (!logout_delay_) return;
    const auto owner = sink_.player(client_key);
    for (auto& [actor, wagon] : wagons_) {
        if (!owned_by(wagon, client_key, owner) || wagon.logout_unresolved || wagon.dead || wagon.row_gone || wagon.row_deleted) continue;
        wagon.logout_deadline = now + *logout_delay_;
        wagon.logout_retry_at = {};
    }
}

void CaravanService::step_logouts(TimePoint now) {
    if (!logout_delay_) return;
    for (auto it = wagons_.begin(); it != wagons_.end();) {
        auto& wagon = it->second;
        if (wagon.dead || wagon.row_gone || wagon.row_deleted || wagon.turn_in.active()) {
            ++it;
            continue;
        }
        if (!owner_connection(wagon, wagon.owner_key).empty() && !wagon.logout_unresolved) {
            wagon.logout_deadline.reset();
            wagon.logout_retry_at = {};
            ++it;
            continue;
        }
        // Restored Active rows have no departure callback in this process, but must expire while their owner stays offline.
        if (!wagon.logout_deadline) wagon.logout_deadline = now + *logout_delay_;
        if (now < *wagon.logout_deadline || now < wagon.logout_retry_at) {
            ++it;
            continue;
        }
        if (wagon.ride) end_ride(wagon, nullptr, "its owner's logout timer expired");
        CommitOutcome outcome;
        try {
            outcome = sink_.restable_after_logout(wagon.params.owner_guid, wagon.vehicle.guid, wagon.vehicle.stabled_node);
        } catch (const std::exception& error) {
            outcome.unresolved = true;
            outcome.why = error.what();
        }
        if (!outcome.done) {
            // A later rollback cannot settle an earlier unknown COMMIT; only an authoritative read can reopen this wagon.
            if (outcome.healed) wagon.logout_unresolved = outcome.unresolved;
            else wagon.logout_unresolved = wagon.logout_unresolved || outcome.unresolved;
            if (wagon.logout_retry_at == TimePoint{})
                spdlog::warn("[Caravan] {} remains after its owner's logout timer: {}; storage is retried every {:.0f} s",
                             wagon.vehicle.guid, outcome.why.empty() ? "storage refused the change" : outcome.why, kSaveRetrySeconds);
            wagon.logout_retry_at = now + seconds_of(kSaveRetrySeconds);
            ++it;
            continue;
        }
        wagon.row_gone = true;
        wagon.unsaved = false;
        wagon.vehicle.state = StabledVehicle::kStabled;
        wagon.vehicle.parked.reset();
        wagon.vehicle.placed.reset();
        wagon.vehicle.deploy_item.clear();
        it = retire(it, Retirement::LoggedOut);
    }
}

void CaravanService::end_lost_rides() {
    for (auto& [actor, wagon] : wagons_) {
        if (!wagon.ride) continue;
        const std::string driver = wagon.ride->driver_key;
        ClientState* cs = sink_.connection(driver);
        std::string lost;
        if (!cs) {
            lost = "its connection is gone";
        } else if (cs->phase < ClientState::CONNECTED || !cs->world_bootstrap_complete) {
            lost = "its connection is no longer in the world";
        } else if (const auto view = cs->caravan_views.views.find(actor);
                   view == cs->caravan_views.views.end() || !view->second.delivery.opened) {
            lost = "the wagon is no longer open on its connection";
        } else if (const auto player = sink_.player(driver); !player || player->guid != wagon.params.owner_guid) {
            lost = "its connection plays another character now";
        }
        // Not told: what it would have to be sent to is gone, or is another session's.
        if (!lost.empty()) end_ride(wagon, nullptr, lost);
    }
}

std::array<double, 3> CaravanService::detach_of(const Wagon& wagon, const std::array<double, 3>& at, double yaw_deg) {
    // A conversion's start ends the ride of what the vehicle WAS.
    const VehicleMode was = wagon.conversion ? wagon.conversion->from : wagon.mode;
    return CaravanRideCodec::detach_point(
        at, yaw_deg, was == VehicleMode::Water ? CaravanRideCodec::kRaftDetachOffset : CaravanRideCodec::kDetachOffset);
}

CharacterPosition CaravanService::grounded_detach_of(const Wagon& wagon, const std::array<double, 3>& at, double yaw_deg) const {
    const VehicleMode was = wagon.conversion ? wagon.conversion->from : wagon.mode;
    return sink_.ground_rider_detach(at, detach_of(wagon, at, yaw_deg), was == VehicleMode::Water);
}

void CaravanService::end_ride(Wagon& wagon, ClientState* cs, const std::string& why, const BunchWriter* wagon_blocks) {
    if (!wagon.ride) return;
    const Ride ride = *wagon.ride;
    const FIntrepidNetworkGUID& id = wagon.params.actor;
    const auto at = ride.drive.location();
    const double yaw = ride.drive.yaw_deg();
    // Where the vehicle puts its driver down: the raft's point on the water, the wagon's on land (`detach_of`).
    const auto detach = grounded_detach_of(wagon, at, yaw);
    // A preview the driver was shown and did not place goes with the ride, and the client is told to put it away (the start of a
    // conversion has cleaned it up itself and cleared it first). So does the Unstuck's: its cast is cancelled -- no cooldown has started -- or its
    // preview put away, and the use's item ends on the client with the wagon's own blocks below (M7.7b). The placement of the Unstuck is itself an
    // end of the ride, and finds its use here, in the state it was placed in.
    const bool unstuck_preview_left = wagon.unstuck.previewing();
    const BunchWriter unstuck_over = unstuck_.end(wagon.params.actor, wagon.unstuck, why);
    const bool preview_left = wagon.preview.has_value() || unstuck_preview_left;
    wagon.preview.reset();
    if (cs) {
        const auto& rider = ride.rider;
        if (preview_left &&
            !sink_.controller_rpc(*cs, ride.driver_key, DeployableCodec::kClientCleanUpClientDeployPreview,
                                  CaravanConversionCodec::clean_up_preview()))
            spdlog::warn("[Caravan] {}'s placement preview could not be put away", rider.name);
        // Control back to the character: ClientRestart naming its own pawn, the camera, and the controller attached to that
        // pawn again. Retail names the pawn's own CharacterMesh0 as the component (4.1); that one is the client's to mint and
        // was never exported, so the controller goes back onto the pawn's root, as dismount_mount puts it.
        if (!sink_.possess(*cs, ride.driver_key, rider.pawn))
            spdlog::warn("[Caravan] {} could not be given its own character back", rider.name);
        sink_.camera_mode(*cs, ride.driver_key);
        if (!sink_.controller_blocks(*cs, ride.driver_key,
                                     MountLinkCodec::controller_drives(CaravanOpenCodec::reference_of(rider.pawn), MountLinkCodec::Reference{},
                                                                       CaravanOpenCodec::reference_of(rider.pawn))))
            spdlog::warn("[Caravan] {} could not be attached to its own character again", rider.name);
        // Off the seat, down at the point the wagon puts its driver, and the MountPtr cleared.
        if (!sink_.pawn_blocks(*cs, ride.driver_key,
                               CaravanRideCodec::unseat(detach, yaw, CaravanOpenCodec::reference_of(rider.controller),
                                                        CaravanOpenCodec::reference_of(rider.player_state))))
            spdlog::warn("[Caravan] {} could not be taken off the seat", rider.name);
        if (!sink_.pawn_blocks(*cs, ride.driver_key, MountLinkCodec::mounted(rider.interact_info, 0, 0, 0)))
            spdlog::warn("[Caravan] {}'s wagon link could not be cleared", rider.name);
        // The wagon is nobody's to drive again, standing where it was left, with nobody on it and its ride input its
        // owner's again -- or, when a conversion starts, the blocks that hand it back and put it under construction.
        BunchWriter blocks;
        if (unstuck_over.bit_pos()) append(blocks, unstuck_over);
        if (wagon_blocks) {
            append(blocks, *wagon_blocks);
        } else {
            append(blocks, CaravanRideCodec::handed_back(at[0], at[1], at[2], yaw));
            append(blocks, CaravanRideCodec::rider_ptr(id, MountLinkCodec::Reference{}));
            append(blocks, CaravanRideCodec::ride_input_reopened(id, wagon.params.owner_guid));
        }
        if (!sink_.wagon_blocks(*cs, ride.driver_key, ride.channel, blocks))
            spdlog::warn("[Caravan] The wagon could not be handed back by {}", rider.name);
        // Where the player is now: the point it was put down at, until its first move from there.
        cs->position_current = detach;
        cs->facing_deg = yaw;
    }
    // And the position to save, whichever way the ride ends: with no client to tell (a logout in the saddle, `forget_connection`; a lost
    // ride, `end_lost_rides`) nothing else says where the character is, and its last step on foot is the town. Not for a connection that
    // plays another character by now (`end_lost_rides`' "plays another character now"): that one is not the driver and is not moved.
    if (const auto player = sink_.player(ride.driver_key); player && player->guid == wagon.params.owner_guid)
        sink_.rider_stands(ride.driver_key, detach);
    // The wagon stays where its last move put it, facing where its input turned it (`drove` keeps its place and yaw in the
    // params, move by move), and a client that is shown it again is opened it so. Its transform was last changed now.
    wagon.params.server_time = static_cast<float>(sink_.world_seconds());
    spdlog::info("[Caravan] {} gets off the wagon actor={:#x}: {} ({} moves, {} answered, top speed {:.1f} cm/s forward and "
                 "{:.1f} back, facing {:.1f} deg, standing at ({:.0f}, {:.0f}, {:.0f}){})",
                 ride.rider.name, id.ObjectId, why, ride.drive.moves(), ride.answered, ride.drive.top_forward_cm_per_second(),
                 ride.drive.top_backward_cm_per_second(), yaw, at[0], at[1], at[2],
                 cs ? "" : "; nothing was sent: its client is gone");
    // A boost goes with the ride, whichever way it ended: the speeds are put back for everyone who holds the boosted ones -- the driver's own
    // array only while its client is there to be told (the ride is still `wagon.ride` until the line below, which is what that needs).
    end_boost(wagon, cs, "the ride is over: " + why);
    wagon.utility_aura.reset();
    // Observers were last told it was moving, or a move has come since the last relay (one inside the relay step, before the at-rest update was
    // due): they are told where it is, at rest, with the input at 0, before the ride is gone and nothing relays it
    // again (what retail sends at a dismount is INFERRED: docs/caravans-driving.md 6.5). Their relay input follows, so a later ride starting with
    // the same input says it again.
    if (ride.relay_moving || ride.drive.moves() != ride.relayed_moves) relay_to_views(sink_.connections(), id.ObjectId, *wagon.ride, 0, 0, 0, 0);
    wagon.ride.reset();
    sink_.driver_ride_ended(ride.driver_key);
    reconcile_riders(sink_.connections(), wagon);
    // The ride is a settled change: where the wagon was left is saved, whichever way the ride ended (a lost connection too).
    persist(wagon);
}

// ---- converting (docs/caravans.md M7.7 "as built"; docs/caravans-rpcs.md 3.7) -------------------------------------------------

namespace {

// How far from the vehicle, along the preview's yaw, the preview is first shown (docs/caravans.md M7.7, decision 2). Retail's own stood 713 cm
// from the wagon on the way to a raft (the deployable's placement cylinder is 1000 cm) and 1921 cm on the way back (4000 cm), in directions
// that are not the heading's: this one is a first place, which the 683 hands back as its DeployedTransform; where the player put the preview is
// TargetTransform, so what this decides is where the preview is first shown, along the yaw, and nothing about where the vehicle ends.
constexpr double kPreviewAheadCm = 1000.0;

// How long a boost runs: BasicCaravan::kBoostSeconds, in the clock `ability` and `tick` are given.
std::chrono::steady_clock::duration boost_time() {
    return std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<double>(BasicCaravan::kBoostSeconds));
}

std::chrono::steady_clock::duration construction_time() {
    return std::chrono::duration_cast<std::chrono::steady_clock::duration>(
        std::chrono::duration<double>(CaravanConversionCodec::kConstructionSeconds));
}

std::chrono::steady_clock::duration countdown_step() { return std::chrono::milliseconds(CaravanConversionCodec::kCountdownStepMs); }

// The record's own YawOffset: what the client adds to the yaw of the preview it is shown, and what turns TargetTransform's yaw -- the dock's
// -- into the direction the vehicle is launched in (CaravanConversionCodec::kToRaftYawOffsetDeg, docs/caravans-rpcs.md 3.7).
double record_yaw_offset(bool to_raft) {
    return to_raft ? CaravanConversionCodec::kToRaftYawOffsetDeg : CaravanConversionCodec::kToGroundYawOffsetDeg;
}

// The radius of the record's placement cylinder, which a preview is moved within around the vehicle, and how far from the vehicle a dock may stand:
// that and a little more (CaravanConversionCodec::kPlacementSlackCm). The server's own copy of the number: the 683's PlacementCylinderRadius is
// the client's.
double placement_radius_cm(bool to_raft) {
    using Codec = CaravanConversionCodec;
    return to_raft ? Codec::kToRaftPlacementRadiusCm : Codec::kToGroundPlacementRadiusCm;
}

// Where a converted vehicle ends and which way it faces (docs/caravans-rpcs.md 3.7): `distance_cm` out from the DOCK -- TargetTransform's
// translation, where the player put the preview -- along the launch direction -- TargetTransform's yaw, and 180 more to a wagon -- facing the
// way it was launched. Retail's two captures end that way to 0.01 cm (the raft) and 2.5 cm (the wagon), their docks being the vehicle's own place;
// the second live round of 2026-10-02, whose dock stood 946 cm from the wagon, is the one sample that tells the dock from the vehicle (one live
// sample: the anchor is the dock-design reading, not a capture). The heights are the VEHICLE's -- the dock's z is the floor under the preview, not
// a height to float at -- and the 683's DeployedTransform, LastLocation and YawOffset are not in it (DeployedTransform is the 286's own transform
// handed back: the first live round put a raft on a hillside by taking it for the spot).
enum class LaunchHeight { Kept, Raised, SeaLevel, WaterSurface, Grounded };
struct Launch {
    std::array<double, 3> spot{};
    double facing_deg = 0;   // in [0, 360)
    double distance_cm = 0;
    LaunchHeight height = LaunchHeight::Kept;
};

Launch launch_of(bool to_raft, const std::array<double, 3>& vehicle, const std::array<double, 3>& dock, double dock_yaw_deg) {
    using Codec = CaravanConversionCodec;
    const double direction = dock_yaw_deg + record_yaw_offset(to_raft);
    const double bearing = direction * std::numbers::pi / 180.0;
    Launch out;
    out.distance_cm = to_raft ? Codec::kToRaftLaunchCm : Codec::kToGroundLaunchCm;
    out.facing_deg = wrapped_degrees(direction);
    out.spot = {dock[0] + out.distance_cm * std::cos(bearing), dock[1] + out.distance_cm * std::sin(bearing), vehicle[2]};
    if (to_raft) {
        // A raft is put on the water where the server can tell the vehicle stands near it, and a little above the vehicle where it cannot: a
        // heuristic standing in for the water trace retail's server does (Codec::kSeaLevelRaftCm).
        const bool near_the_water = std::fabs(vehicle[2] - Codec::kSeaLevelRaftCm) <= Codec::kSeaLevelWindowCm;
        out.spot[2] = near_the_water ? Codec::kSeaLevelRaftCm : vehicle[2] + Codec::kLaunchRiseCm;
        out.height = near_the_water ? LaunchHeight::SeaLevel : LaunchHeight::Raised;
    }
    return out;
}

// What put the vehicle at its height, for the log.
std::string describe(LaunchHeight height) {
    using Codec = CaravanConversionCodec;
    switch (height) {
        case LaunchHeight::SeaLevel:
            return fmt::format("at the sea level ({:.0f}: the vehicle stands within {:.0f} cm of it)", Codec::kSeaLevelRaftCm, Codec::kSeaLevelWindowCm);
        case LaunchHeight::Raised:
            return fmt::format("{:.0f} cm above the vehicle (it stands more than {:.0f} cm from the sea level, {:.0f})", Codec::kLaunchRiseCm,
                               Codec::kSeaLevelWindowCm, Codec::kSeaLevelRaftCm);
        case LaunchHeight::WaterSurface:
            return "on the water surface";
        case LaunchHeight::Grounded:
            return "grounded on the shore";
        case LaunchHeight::Kept:
            break;
    }
    return "at the vehicle's height";
}

// The character a connection plays, as Collect Cargo and Turn In decide on it: whose it is, its name and whether it is dead.
std::optional<WagonDriver> wagon_driver(const std::optional<CaravanPlayer>& player) {
    if (!player) return std::nullopt;
    WagonDriver out;
    out.guid = player->guid;
    out.name = player->name;
    out.dead = player->dead;
    return out;
}

}  // namespace

std::optional<VehicleMode> CaravanService::mode(uint64_t actor) const {
    const auto found = wagons_.find(actor);
    if (found == wagons_.end()) return std::nullopt;
    return found->second.mode;
}

bool CaravanService::ability(ClientState& cs, const std::string& client_key, uint32_t channel, uint64_t component, uint64_t record,
                             TimePoint now, int32_t client_instance_id) {
    Wagon* wagon = driven_by(client_key);
    if (!wagon || wagon->ride->channel != channel) return false;
    const FIntrepidNetworkGUID id = wagon->params.actor;
    // Only the wagon's own AbilityComponent (its actor + 12) is this component's to answer.
    if (component != id.ObjectId + CaravanOpenCodec::kAbilityOffset) return false;
    const auto player = sink_.player(client_key);
    const std::string who = player ? player->name : client_key;

    // Turn In (docs/caravans.md M7.6): the rules, the countdown and the owner's messages are CaravanTurnIn's.
    if (record == CaravanTurnInCodec::kAbility) {
        start_turn_in(cs, client_key, *wagon, now);
        return true;
    }
    // While a turn-in is pending, or the wagon fades after it, no other ability of the wagon is answered: a conversion, an Unstuck or a boost would end the ride the turn-in's countdown is for, and a crate collected would not be in the
    // store the owner is told of.
    if (wagon->turn_in.active()) {
        spdlog::info("[Caravan] {}'s {} on the wagon actor={:#x} is refused: the wagon is {}; nothing is sent", who, ability_name(record), id.ObjectId,
                     wagon->turn_in.retiring ? "closing, its vehicle is in the stable" : "being turned in");
        return true;
    }

    // The speed boost (docs/caravans.md M7.7d).
    if (record == CaravanOpenCodec::kAbilities[CaravanOpenCodec::kSpeedBoostSlot]) {
        start_boost(cs, client_key, channel, *wagon, who, now);
        return true;
    }

    // The Unstuck (docs/caravans.md M7.7b).
    if (record == CaravanUnstuckCodec::kAbility) {
        start_unstuck(cs, client_key, channel, *wagon, who, player && player->in_combat, client_instance_id, now);
        return true;
    }

    // Collect Cargo (docs/caravans.md M7.3): the list of the crates near the wagon, which the driver's own place says.
    if (record == CaravanCollectCodec::kAbility) {
        collect_.trigger(client_key, wagon_driver(player), collect_wagon(*wagon, wagon->ride->drive.location(), channel), now);
        return true;
    }

    // Installed Caravan_Utility_* active abilities (slots 7+ on the vehicle bar).
    if (aoc::balance::caravan_utility_abilities_enabled()) {
        for (auto& slot : wagon->utilities) {
            if (record == slot.spec.ability_id) {
                start_utility(cs, client_key, channel, *wagon, slot, who, now);
                return true;
            }
        }
    }

    const bool to_raft = record == CaravanOpenCodec::kAbilities[0];
    const bool to_ground = record == CaravanOpenCodec::kAbilities[1];
    if (!to_raft && !to_ground) {
        spdlog::info("[Caravan] {} triggered {} on the wagon actor={:#x}: it has no rule yet (it is not one of the wagon's six); nothing is sent", who, ability_name(record), id.ObjectId);
        return true;
    }

    const char* const what = to_raft ? "Caravan_ConvertToRaft" : "Caravan_ConvertToGround";
    std::string refusal;
    if (wagon->conversion)
        refusal = "the wagon is under construction";
    else if (to_raft && wagon->mode != VehicleMode::Ground)
        refusal = "the wagon is a raft already";
    else if (to_ground && wagon->mode != VehicleMode::Water)
        refusal = "the wagon is a wagon already";
    if (!refusal.empty()) {
        spdlog::info("[Caravan] {}'s {} on the wagon actor={:#x} is refused: {}; nothing is sent", who, what, id.ObjectId, refusal);
        return true;
    }

    // The preview: its yaw is the vehicle's heading plus the record's own YawOffset -- the client adds the record's offset to the yaw it is
    // shown, so a dock the player does not turn is shown along the heading, and the vehicle is launched along it to a raft and the other way
    // to a wagon (docs/caravans-rpcs.md 3.7) -- and it stands kPreviewAheadCm along that yaw at the vehicle's height. The vehicle is where the
    // driver's newest move put it and faces where its input turned it (`drove`); the heading is in [0, 360) and the sum is taken back into it.
    const auto& drive = wagon->ride->drive;
    const double heading = drive.yaw_deg();
    const double yaw = std::fmod(heading + record_yaw_offset(to_raft), 360.0);
    const double bearing = yaw * std::numbers::pi / 180.0;
    CaravanConversionCodec::Preview preview;
    preview.record = to_raft ? CaravanConversionCodec::kToRaftDeployable : CaravanConversionCodec::kToGroundDeployable;
    preview.rotation = CaravanConversionCodec::rotation_of_yaw(yaw);
    preview.translation = {drive.location()[0] + kPreviewAheadCm * std::cos(bearing),
                           drive.location()[1] + kPreviewAheadCm * std::sin(bearing), drive.location()[2]};
    AbilityCooldown cooldown;
    cooldown.ability_id = record;
    cooldown.seconds = CaravanConversionCodec::kCooldownSeconds;
    cooldown.started = sink_.effect_seconds();
    cooldown.ends = cooldown.started + CaravanConversionCodec::kCooldownSeconds;
    cooldown.charges = 0;
    const uint32_t item = to_raft ? CaravanConversionCodec::kToRaftCooldownItem : CaravanConversionCodec::kToGroundCooldownItem;
    try {
        // In retail's order (pkt127): the preview on the controller, the cooldown on the wagon's own AbilityComponent.
        if (!sink_.controller_rpc(cs, client_key, DeployableCodec::kClientSpawnDeployableActor,
                                  CaravanConversionCodec::spawn_preview(preview)))
            spdlog::warn("[Caravan] {}'s placement preview could not be sent", who);
        if (!sink_.wagon_unreliable(cs, client_key, channel,
                                    CooldownCodec::cooldown_at(CaravanOpenCodec::component_at(id, CaravanOpenCodec::kAbilityOffset),
                                                               ++wagon->cooldown_key, item, cooldown)))
            spdlog::warn("[Caravan] {}'s cooldown could not be sent", who);
    } catch (const std::exception& error) {
        spdlog::warn("[Caravan] {}'s {} could not be answered: {}", who, what, error.what());
        return true;
    }
    wagon->preview = Preview{to_raft ? Direction::ToRaft : Direction::ToGround};
    spdlog::info("[Caravan] {} triggered {} on the wagon actor={:#x}: the placement preview (deployable {:#x}) is shown at ({:.0f}, {:.0f}, "
                 "{:.0f}) facing {:.1f} deg -- the vehicle's {:.1f} plus the record's {:.0f} -- {:.0f} cm along that from the vehicle, and the "
                 "ability waits {:.0f} s",
                 who, what, id.ObjectId, preview.record, preview.translation[0], preview.translation[1], preview.translation[2], yaw, heading,
                 record_yaw_offset(to_raft), kPreviewAheadCm, static_cast<double>(CaravanConversionCodec::kCooldownSeconds));
    return true;
}

void CaravanService::deployed(ClientState& cs, const std::string& client_key, const std::optional<DeployStateChange>& change,
                              TimePoint now) {
    const auto player = sink_.player(client_key);
    const std::string who = player ? player->name : client_key;
    Wagon* wagon = driven_by(client_key);
    if (!wagon) {
        spdlog::info("[Caravan] {} placed a deployable, and drives no wagon: ignored", who);
        return;
    }
    const FIntrepidNetworkGUID id = wagon->params.actor;
    const auto refuse = [&](const std::string& why) {
        spdlog::info("[Caravan] {}'s placement for the wagon actor={:#x} is refused: {}; nothing is sent", who, id.ObjectId, why);
    };
    if (!change) return refuse("it does not read to its last bit (a ServerHandleStateChangeFromDeployable of 4269 bits is what retail sends)");
    // A preview shown before the press of Turn In is still up on the client: placing it now would put a wagon under construction whose vehicle is going into the stable.
    if (wagon->turn_in.active()) return refuse("the wagon is being turned in");
    if (!wagon->preview) return refuse("no preview was asked for: the wagon was not told to convert");
    const bool to_raft = wagon->preview->direction == Direction::ToRaft;
    const uint64_t asked = to_raft ? CaravanConversionCodec::kToRaftDeployable : CaravanConversionCodec::kToGroundDeployable;
    if (change->record != asked)
        return refuse(fmt::format("it names the deployable {:#x}, and the preview was of {:#x}", change->record, asked));
    // Where the vehicle ends is worked out from the DOCK the player placed -- TargetTransform's translation (x, y) and yaw (docs/caravans-rpcs.md
    // 3.7) -- and the vehicle's OWN height, the server's pose of it: TargetTransform's z is the floor under the preview. It becomes the wagon's
    // place and heading, and every later open of it is built from them (CaravanOpenCodec refuses a position outside the world). The dock is
    // the client's number, and it is the vehicle's anchor: one that is no number, lies outside the world or lies farther from the vehicle than
    // the record's placement cylinder lets a preview go (and a little more) is not followed -- by the SERVER's copy of the cylinder's radius, not
    // the 683's own PlacementCylinderRadius, which the client could make as large as it liked -- nor is an angle that is no number or a launch that
    // would end outside the world. The rest of the 683 -- DeployedTransform, which is the 286's own transform handed back, LastLocation and
    // YawOffset -- is logged below and decides nothing.
    const auto at = wagon->ride->drive.location();
    const double yaw = wagon->ride->drive.yaw_deg();
    const auto placed = check_placement(change->target, at, placement_radius_cm(to_raft), "vehicle");
    if (!placed.refusal.empty()) return refuse(placed.refusal);
    const double target_yaw = change->target.yaw_deg();
    const auto& dock = change->target.translation;
    const double dock_apart = placed.apart_cm;
    Launch launch = launch_of(to_raft, at, dock, target_yaw);
    if (to_raft) {
        const auto water_z = sink_.water_conversion_z(launch.spot[0], launch.spot[1], dock[2], at[2]);
        if (water_z && std::isnan(*water_z))
            return refuse(fmt::format("its landing spot ({:.0f}, {:.0f}) is not on water", launch.spot[0], launch.spot[1]));
        if (water_z && std::isfinite(*water_z)) {
            launch.spot[2] = *water_z;
            launch.height = LaunchHeight::WaterSurface;
        }
    } else {
        const auto grounded_z = sink_.ground_conversion_z(launch.spot[0], launch.spot[1], dock[2], at[2], launch.facing_deg);
        const double candidate_floor_z =
            (grounded_z && std::isfinite(*grounded_z))
                ? (*grounded_z - kRestHeightCm)
                : ((std::isfinite(dock[2]) ? std::min(dock[2], launch.spot[2]) : launch.spot[2]) - kRestHeightCm);
        if (sink_.ground_conversion_submerged(launch.spot[0], launch.spot[1], candidate_floor_z))
            return refuse("its landing spot is underwater");
        if (grounded_z && std::isfinite(*grounded_z)) {
            launch.spot[2] = *grounded_z;
            launch.height = LaunchHeight::Grounded;
        }
    }
    if (!valid_character_position(launch.spot)) return refuse("it launches the wagon outside the world");

    // Placed: the construction starts. The preview is cleaned up on the client first, as retail's 136 is (pkt358), then the driver is put
    // on foot with the wagon's construction blocks in place of its hand-back, then everyone else who has the wagon open is told.
    Conversion conversion;
    conversion.direction = wagon->preview->direction;
    conversion.from = wagon->mode;
    conversion.started = now;
    conversion.next_countdown = now + countdown_step();
    conversion.spot = launch.spot;
    conversion.yaw_deg = launch.facing_deg;
    wagon->preview.reset();
    wagon->mode = VehicleMode::Construction;
    wagon->conversion = conversion;
    refresh_road(*wagon);
    if (!sink_.controller_rpc(cs, client_key, DeployableCodec::kClientCleanUpClientDeployPreview,
                              CaravanConversionCodec::clean_up_preview()))
        spdlog::warn("[Caravan] {}'s placement preview could not be put away", who);
    const BunchWriter started = construction_started(*wagon, at, yaw);
    end_ride(*wagon, &cs, to_raft ? "its raft is being built" : "its wagon is being built", &started);
    tell_views(sink_.connections(), id.ObjectId, started, client_key);
    // What the next live round is read from: where the vehicle ends and how that was worked out, and what the 683 said that was not used.
    const auto& handed_back = change->deployed.translation;
    spdlog::info("[Caravan] {} placed {}: the wagon actor={:#x} is under construction for {:.0f} s, and ends at ({:.0f}, {:.0f}, {:.0f}) "
                 "facing {:.1f} deg: {:.2f} cm out from the dock, TargetTransform's ({:.0f}, {:.0f}), along its yaw {:.1f}{}, {} (the vehicle "
                 "stands at ({:.0f}, {:.0f}, {:.0f}); the dock is {:.0f} cm from it across the ground and {:.0f} in space, where the record's "
                 "placement cylinder is {:.0f} cm and {:.0f} more are allowed; the placement says: deployable type {}, ConstructTimeSeconds {}, "
                 "LifespanSeconds {}, YawOffset {:.1f}, PlacementCylinderRadius {} x {}; TargetTransform at ({:.0f}, {:.0f}, {:.0f}); "
                 "DeployedTransform at ({:.0f}, {:.0f}, {:.0f}); LastLocation ({:.0f}, {:.0f}, {:.0f}); TargetTransform's x, y and yaw are "
                 "used, the vehicle's z)",
                 who, to_raft ? "its raft" : "its wagon", id.ObjectId, static_cast<double>(CaravanConversionCodec::kConstructionSeconds),
                 conversion.spot[0], conversion.spot[1], conversion.spot[2], conversion.yaw_deg, launch.distance_cm, dock[0], dock[1],
                 target_yaw, to_raft ? "" : " + 180", describe(launch.height), at[0], at[1], at[2], dock_apart,
                 std::sqrt(dock_apart * dock_apart + (dock[2] - at[2]) * (dock[2] - at[2])), placement_radius_cm(to_raft),
                 CaravanConversionCodec::kPlacementSlackCm, static_cast<int>(change->type), change->construct_seconds, change->lifespan_seconds,
                 static_cast<double>(change->yaw_offset), change->placement_radius_cm, change->placement_height_cm, dock[0], dock[1], dock[2],
                 handed_back[0], handed_back[1], handed_back[2], change->last_location[0], change->last_location[1], change->last_location[2]);
}

float CaravanService::countdown_at(const Conversion& conversion, TimePoint now) {
    const double elapsed = std::chrono::duration<double>(now - conversion.started).count();
    const double value = (std::max)(0.0, elapsed) + static_cast<double>(CaravanConversionCodec::kFirstCountdown);
    return static_cast<float>((std::min)(value, static_cast<double>(CaravanConversionCodec::kConstructionSeconds)));
}

BunchWriter CaravanService::construction_started(const Wagon& wagon, const std::array<double, 3>& at, double yaw) const {
    const FIntrepidNetworkGUID& id = wagon.params.actor;
    const Conversion& conversion = *wagon.conversion;
    const bool to_raft = conversion.direction == Direction::ToRaft;
    // L__Convert_to_Raft pkt358 (969 bits) and L__Convert_to_Wagon pkt186 (770): the wagon is handed back where it stands and goes under
    // construction, in the one block. Two handles of retail's differ between the two directions only because the client already held what the
    // second leaves out (the timer, the swimming flag the first did not need): every connection here is sent them all, which is harmless
    // where the client has them and what a connection that was shown the wagon late needs. Retail's based movement (BaseID 21, no base) is
    // sent on the way to a raft, where the second construction has none.
    VehicleState state;
    state.handed_back = true;
    state.place = VehiclePlace{at[0], at[1], at[2], yaw};
    if (to_raft) state.base_id = 21;
    state.server_time = static_cast<float>(sink_.world_seconds());
    state.movement_mode = 0;
    state.input_cleared = true;
    state.swimming_at_top = false;
    state.mode = VehicleMode::Construction;
    state.previous_mode = conversion.from;
    state.construction_timer = CaravanConversionCodec::kConstructionSeconds;
    state.countdown = countdown_at(conversion, conversion.started);
    state.has_construct_timer = true;
    BunchWriter blocks;
    append(blocks, CaravanConversionCodec::vehicle_state(state));
    append(blocks, CaravanRideCodec::rider_ptr(id, MountLinkCodec::Reference{}));
    append(blocks, CaravanConversionCodec::cancel_offered(id, wagon.params.owner_guid));
    if (to_raft) append(blocks, CaravanConversionCodec::trailer_on_capsule(id));
    return blocks;
}

BunchWriter CaravanService::conversion_ended(const Wagon& wagon) const {
    const FIntrepidNetworkGUID& id = wagon.params.actor;
    const bool raft = wagon.mode == VehicleMode::Water;
    // L__Convert_to_Raft pkt1339 (259 bits) and L__Convert_to_Wagon pkt1174 (450): the vehicle at its place in its new mode, the crate store
    // given back, and on the way to a wagon the trailer back on its mesh. The raft's block names no transform clock and the wagon's does;
    // the wagon's names a landscape component as the based movement, which no connection here has been sent the NetGUID of, so it is left out.
    VehicleState state;
    state.place = VehiclePlace{wagon.params.x_cm, wagon.params.y_cm, wagon.params.z_cm, wagon.params.yaw_deg};
    if (!raft) state.server_time = wagon.params.server_time;
    state.movement_mode = raft ? 4 : 1;
    if (raft) state.swimming_at_top = true;
    state.mode = wagon.mode;
    state.previous_mode = VehicleMode::Construction;
    state.countdown = 0.0f;
    state.has_construct_timer = false;
    BunchWriter blocks;
    append(blocks, CaravanConversionCodec::vehicle_state(state));
    append(blocks, CaravanConversionCodec::conversion_done(id));
    if (!raft) append(blocks, CaravanConversionCodec::trailer_on_mesh(id));
    return blocks;
}

BunchWriter CaravanService::state_block(const Wagon& wagon, TimePoint now) const {
    VehicleState state;
    state.place = VehiclePlace{wagon.params.x_cm, wagon.params.y_cm, wagon.params.z_cm, wagon.params.yaw_deg};
    switch (wagon.mode) {
        case VehicleMode::Construction:
            state.movement_mode = 0;
            state.swimming_at_top = false;
            state.mode = VehicleMode::Construction;
            state.previous_mode = wagon.conversion ? wagon.conversion->from : VehicleMode::Ground;
            state.construction_timer = CaravanConversionCodec::kConstructionSeconds;
            state.countdown = wagon.conversion ? countdown_at(*wagon.conversion, now) : 0.0f;
            state.has_construct_timer = true;
            break;
        case VehicleMode::Water:
            state.movement_mode = 4;
            state.swimming_at_top = true;
            state.mode = VehicleMode::Water;
            state.previous_mode = VehicleMode::Construction;
            break;
        default:   // a wagon again, which a connection whose open was going out through the whole of a conversion has to be told
            state.movement_mode = 1;
            state.mode = VehicleMode::Ground;
            state.previous_mode = VehicleMode::Construction;
            break;
    }
    // A wagon that is being turned in -- pending, or fading -- tells a view whose open was going out what the others were told at the press: bIsTurningIn, and the inputs Busy.
    if (wagon.turn_in.active()) state.turning_in = true;
    // A dead wagon on the ground says nothing of its place or its mode: the open has them, and the death never moved the wagon. What it owes a view is the inputs Busy and, once failed, FadeStart.
    const bool plain_dead = wagon.dead && wagon.mode == VehicleMode::Ground && !wagon.turn_in.active();
    BunchWriter blocks;
    if (!plain_dead) blocks = CaravanConversionCodec::vehicle_state(state);
    if (wagon.turn_in.active()) append(blocks, CaravanTurnInCodec::all_busy(wagon.params.actor));
    // ... and, once the set-down has been made, FadeStart: a view whose open was going out then was not sent it with the others.
    if (wagon.turn_in.retiring) append(blocks, CaravanTurnInCodec::fade_start(wagon.params.actor, wagon.turn_in.retiring->fade_start));
    // A killed wagon's inputs are Busy (the death tick's interactable, INFERRED for a late viewer: the open writes them as an idle owner's wagon has them), and after the failure tick FadeStart follows
    // (docs/caravans-kill.md section 6): the same clock + 597.0 s the other views were sent.
    if (wagon.dead) append(blocks, CaravanDeathCodec::interactable(wagon.params.actor, wagon.params.owner_guid));
    if (wagon.failed) append(blocks, CaravanDeathCodec::fade_start(wagon.params.actor, wagon.failed_clock));
    return blocks;
}

void CaravanService::tell_views(::ClientTable& clients, uint64_t actor, const BunchWriter& blocks, const std::string& except, bool ends_conversion) {
    for (auto& [key, cs] : clients) {
        if (key == except) continue;
        const auto found = cs.caravan_views.views.find(actor);
        if (found == cs.caravan_views.views.end()) continue;
        auto& view = found->second;
        // An open still going out is not told: it describes the wagon as it was, so it is owed the state it is in once it is whole.
        if (!view.delivery.opened) {
            view.owes_state = true;
            continue;
        }
        if (sink_.wagon_blocks(cs, key, view.channel, blocks)) continue;
        view.owes_state = true;
        // A view that was whole holds the start of the conversion that ended -- the interaction component given to the construction's cancel, the timer flag, a raft's trailer on
        // the capsule -- so what it is owed is the end that undoes them, not the wagon's state (`settle_owed`; the reviewer review CR1 of the caravans, finding 5).
        if (ends_conversion) view.owes_completion = true;
    }
}

void CaravanService::settle_owed(ClientState& cs, const std::string& client_key, uint64_t actor, const Wagon& wagon,
                                 CaravanViews::View& view, TimePoint now) {
    // The end of the conversion, for a view that was told its start: the blocks everyone else got, built from the wagon as it stands (its place, the clock and the mode are
    // the ones the end set, or a later move changed). Not once the wagon is under construction again: that end is behind it, the new start is told in its own turn, and what
    // the view is owed is the state the wagon is in.
    const bool end = view.owes_completion && !wagon.conversion;
    if (!sink_.wagon_blocks(cs, client_key, view.channel, end ? conversion_ended(wagon) : state_block(wagon, now))) {
        spdlog::warn("[Caravan] wagon actor={:#x}'s {} could not be sent to {}: asked again next tick", actor, end ? "conversion's end" : "state", client_key);
        return;
    }
    view.owes_state = false;
    view.owes_completion = false;
    spdlog::info("[Caravan] wagon actor={:#x} is {} for {}: {}", actor,
                 wagon.dead ? "destroyed" : wagon.mode == VehicleMode::Water ? "a raft" : wagon.mode == VehicleMode::Construction ? "under construction" : "a wagon again", client_key,
                 end ? "the end of its conversion sent again, as it could not be sent when it ended" : "its state sent after its open");
}

void CaravanService::step_conversions(::ClientTable& clients, TimePoint now) {
    for (auto& [actor, wagon] : wagons_) {
        // A killed wagon is not built: its construction stays where the kill found it (docs/caravans-kill.md section 8).
        if (!wagon.conversion || wagon.dead || wagon.logout_unresolved) continue;
        Conversion& conversion = *wagon.conversion;
        if (now >= conversion.started + construction_time()) {
            finish(clients, wagon);
            continue;
        }
        if (now < conversion.next_countdown) continue;
        // The next one is a step after this, and a step after now when this one is late: the countdown does not catch up.
        conversion.next_countdown = (std::max)(conversion.next_countdown + countdown_step(), now + countdown_step() / 2);
        VehicleState state;
        state.countdown = countdown_at(conversion, now);
        const BunchWriter block = CaravanConversionCodec::vehicle_state(state);
        for (auto& [key, cs] : clients) {
            const auto found = cs.caravan_views.views.find(actor);
            // Unreliably, as retail sends it (pkt362 .. pkt1335); one the traffic window has no room for is not owed: the next is larger.
            if (found == cs.caravan_views.views.end() || !found->second.delivery.opened || !cs.world_traffic_ready(key)) continue;
            sink_.wagon_unreliable(cs, key, found->second.channel, block);
        }
    }
}

void CaravanService::step_relays(::ClientTable& clients, TimePoint now) {
    const auto step = std::chrono::milliseconds(kRelayStepMs);
    for (auto& [actor, wagon] : wagons_) {
        if (!wagon.ride) continue;
        Ride& ride = *wagon.ride;
        if (now < ride.next_relay) continue;
        const auto& drive = ride.drive;
        const bool fresh = drive.moves() != ride.relayed_moves;
        // Nothing new and the last update had it standing: the observers hold it where it is.
        if (!fresh && !ride.relay_moving) continue;
        const auto stamp = drive.stamp();
        if (!stamp) continue;   // not a move yet: the open put it where it stands
        // The next one is a step after this one was due; a relay a step or more late (the first, or the first after a rest) starts
        // again from now and does not catch up.
        ride.next_relay = ride.next_relay + step > now ? ride.next_relay + step : now + step;
        const auto& at = drive.location();
        double vx = 0, vy = 0, vz = 0;
        uint8_t input = 0;
        if (fresh) {
            // The velocity of the moves since the last update, in cm/s; none for the first one, which has no step behind it.
            if (ride.relayed_at && now > *ride.relayed_at) {
                const double seconds = std::chrono::duration<double>(now - *ride.relayed_at).count();
                vx = (at[0] - ride.relayed_location[0]) / seconds;
                vy = (at[1] - ride.relayed_location[1]) / seconds;
                vz = (at[2] - ride.relayed_location[2]) / seconds;
            }
            input = drive.input();
        }
        const bool moving = vx != 0.0 || vy != 0.0 || vz != 0.0 || input != 0;
        // Fresh moves that leave it where it was, facing the same way, with no key held, and an update at rest already sent: nothing to say.
        if (fresh && !moving && !ride.relay_moving && ride.relayed_at && at == ride.relayed_location &&
            drive.yaw_deg() == ride.relayed_yaw) {
            ride.relayed_moves = drive.moves();
            ride.relayed_at = now;
            continue;
        }
        ride.relayed_moves = drive.moves();
        ride.relayed_at = now;
        ride.relayed_location = at;
        ride.relayed_yaw = drive.yaw_deg();
        ride.relay_moving = moving;
        relay_to_views(clients, actor, ride, vx, vy, vz, input);
    }
}

// One 7 + 31 (and a 67 on a change of the input) to every connection that has the wagon open, other than its driver's.
void CaravanService::relay_to_views(::ClientTable& clients, uint64_t actor, const Ride& ride, double vx, double vy, double vz, uint8_t input) {
    const auto& drive = ride.drive;
    const auto stamp = drive.stamp();
    if (!stamp) return;
    const auto& at = drive.location();
    const auto time = static_cast<float>(*stamp);
    // Built when a viewer first needs it: with handle 67, and without.
    std::optional<BunchWriter> with_input, without_input;
    for (auto& [key, cs] : clients) {
        if (key == ride.driver_key) continue;   // the driver's own client moves it; it is answered by `drove`
        const auto found = cs.caravan_views.views.find(actor);
        if (found == cs.caravan_views.views.end() || !found->second.delivery.opened || !cs.world_traffic_ready(key)) continue;
        auto& view = found->second;
        if (view.relay_input != input) {
            view.relay_input = input;
            view.relay_input_owed = kRelayInputRepeats;
        }
        const bool tell_input = view.relay_input_owed > 0;
        auto& block = tell_input ? with_input : without_input;
        if (!block) {
            block.emplace(NpcEmitter::movement_update(at[0], at[1], at[2], drive.yaw_deg(), vx, vy, vz, false, time,
                                                      tell_input ? std::optional<uint8_t>(input) : std::nullopt));
        }
        if (sink_.wagon_unreliable(cs, key, view.channel, *block) && tell_input) --view.relay_input_owed;
    }
}

void CaravanService::finish(::ClientTable& clients, Wagon& wagon) {
    const Conversion done = *wagon.conversion;
    wagon.conversion.reset();
    wagon.mode = done.direction == Direction::ToRaft ? VehicleMode::Water : VehicleMode::Ground;
    // The wagon is where it was placed and faces as it was turned, for everyone it is shown to from now on: its open is built from these.
    wagon.params.x_cm = done.spot[0];
    wagon.params.y_cm = done.spot[1];
    wagon.params.z_cm = done.spot[2];
    wagon.params.yaw_deg = done.yaw_deg;
    wagon.params.server_time = static_cast<float>(sink_.world_seconds());
    body_follows(wagon);
    // A wagon that is a raft and a wagon again keeps its event: it was never ended, and a second start answers with the same guids. One that has none (its owner was not in when it stood) gets it now.
    start_event(wagon, wagon.owner_key);
    tell_views(clients, wagon.params.actor.ObjectId, conversion_ended(wagon), std::string(), true);
    refresh_road(wagon);
    spdlog::info("[Caravan] wagon actor={:#x} is {} now, at ({:.0f}, {:.0f}, {:.0f}) facing {:.1f} deg", wagon.params.actor.ObjectId,
                 wagon.mode == VehicleMode::Water ? "a raft" : "a wagon", done.spot[0], done.spot[1], done.spot[2], done.yaw_deg);
    // The end of a conversion is a settled change: the wagon's new place and mode are saved.
    persist(wagon);
}

// ---- teleporting (docs/caravans.md M7.7d "as built") ----------------------------------------------------------------------------------

namespace {

// How long the teleport of a driver is ASKED for. It is asked of the sink until the sink takes it up: it answers the player's own moves, which a
// rider on the wagon sent none of while it sat, so it is refused until the first one after the dismount -- which the client sends at once, the
// pawn possessed again -- and a refusal that lasts longer than the longest stage of the teleport itself is given up (PlayerTeleport::kGiveUp).
constexpr auto kCarryAsksFor = PlayerTeleport::kGiveUp;
// How long a teleport that was taken up is WAITED for: as long as it lives, up to this. The teleport's own timeouts (PlayerTeleport::kGiveUp,
// kMaximumHold) run on the character's moves, and a client that is loading a heavy destination sends none: the live round of 2026-10-02 sent its first
// move 51 s after the correction and landed at 57 s, where a cap of 40 s, derived from those timeouts, had given up and left the player on foot. Five
// minutes is a safety cap, not a measurement: a client still frozen then is not coming back soon.
constexpr auto kCarryGivesUpAfter = std::chrono::minutes(5);
// ... and when the log says the teleport is taking long: the wait the old cap would have given up on, so that a live round reads a slow load as one.
constexpr auto kCarryLongWait = std::chrono::seconds(30);
// EMovementMode MOVE_None, ReplicatedMovementMode (h33) of the wagon's move block: the value of a wagon the client does not simulate -- the construction's
// own, 0 under construction in both captured conversions (docs/caravans-actor.md section 8, item 4; CaravanConversionCodec::VehicleState::movement_mode).
constexpr uint8_t kMovementModeNone = 0;

double distance_squared(const CharacterPosition& a, const CharacterPosition& b) {
    return (a[0] - b[0]) * (a[0] - b[0]) + (a[1] - b[1]) * (a[1] - b[1]) + (a[2] - b[2]) * (a[2] - b[2]);
}

long long whole_seconds(std::chrono::steady_clock::duration span) { return std::chrono::duration_cast<std::chrono::seconds>(span).count(); }

}  // namespace

CaravanService::Teleported CaravanService::teleport(const std::string& owner_key, const CharacterPosition& to, TimePoint now) {
    Teleported out;
    // The owner's wagons, by the rule `clear` has: by the character the connection plays, so that a character that logged in again on another
    // port still finds its own; by the connection that spawned them when it plays none any more.
    const auto who = sink_.player(owner_key);
    const std::string name = who ? who->name : owner_key;
    std::vector<Wagon*> mine;
    for (auto& [actor, wagon] : wagons_)
        if (owned_by(wagon, owner_key, who)) mine.push_back(&wagon);
    out.wagons = mine.size();
    if (mine.empty()) return out;

    // The place first: one the wire cannot say moves nothing, as it stops a wagon being spawned there or launched there (an open built later
    // from it would throw).
    if (!valid_character_position(to)) {
        out.error = fmt::format("({:.0f}, {:.0f}, {:.0f}) is outside the world: a place is a number within {:.0f} cm of the origin on every axis", to[0],
                                to[1], to[2], CaravanOpenCodec::kWorldBoundCm);
        spdlog::info("[Caravan] {}'s teleport of its wagon is refused: {}", name, out.error);
        return out;
    }
    for (Wagon* wagon : mine) {
        if (wagon->dead) {
            // A wreck stays where it fell: its crates are laid round that place (`crates_down`, which reads it) and its row is Destroyed, so it is nothing a teleport saves or a driver is put back on.
            out.refused.push_back(fmt::format("the wagon actor={:#x} is destroyed: a wreck stays where it fell", wagon->params.actor.ObjectId));
            spdlog::info("[Caravan] {}'s teleport of the wagon actor={:#x} is refused: it is destroyed; nothing changes", name, wagon->params.actor.ObjectId);
            continue;
        }
        if (wagon->turn_in.active()) {
            // The turn-in owns the wagon's place as well: it is checked against the node's radius at the due time, and a wagon that fades is leaving.
            out.refused.push_back(fmt::format("the wagon actor={:#x} is being turned in: its vehicle is going into the stable", wagon->params.actor.ObjectId));
            spdlog::info("[Caravan] {}'s teleport of the wagon actor={:#x} is refused: it is being turned in; nothing changes", name, wagon->params.actor.ObjectId);
            continue;
        }
        if (wagon->conversion) {
            // The 15 s of a construction own the wagon's place: it ends out from the dock the player placed, and a wagon moved meanwhile would end
            // somewhere else without the client's view of the conversion knowing why.
            out.refused.push_back(fmt::format("the wagon actor={:#x} is under construction: the conversion owns its place until it is done",
                                              wagon->params.actor.ObjectId));
            spdlog::info("[Caravan] {}'s teleport of the wagon actor={:#x} is refused: it is under construction; nothing changes", name,
                         wagon->params.actor.ObjectId);
            continue;
        }
        move_wagon(*wagon, to, name, now, out);
    }
    return out;
}

void CaravanService::move_wagon(Wagon& wagon, const CharacterPosition& to, const std::string& who, TimePoint now, Teleported& result) {
    const FIntrepidNetworkGUID id = wagon.params.actor;
    const CharacterPosition from{wagon.params.x_cm, wagon.params.y_cm, wagon.params.z_cm};
    const bool raft = wagon.mode == VehicleMode::Water;

    // Whoever drives it gets off first, with the ride's own teardown (a placement preview it was shown is put away, a boost is over), while its
    // view of the wagon is still where the wagon was: the rider is put down at the old place, as a dismount puts it, and the teleport below
    // takes it along. Retail's own relocation of a wagon, Caravan_Unstuck, gets its driver off the same way (caravans-driving.md section 8).
    std::optional<Carry> carry;
    std::string driver_note = "nobody was on it";
    bool on_its_way = false;
    if (wagon.ride) {
        const std::string driver_key = wagon.ride->driver_key;
        const std::string driver_name = wagon.ride->rider.name;
        ClientState* driver = sink_.connection(driver_key);
        end_ride(wagon, driver, "the wagon is moved by a teleport");
        if (driver) {
            Carry made;
            made.driver_key = driver_key;
            made.name = driver_name;
            made.who = who;
            made.from = driver->position_current.value_or(from);   // where the teardown put it down
            made.since = now;
            carry = std::move(made);
        } else {
            driver_note = driver_name + " was on it, and its connection is gone: nothing was sent and nobody is carried";
        }
    } else if (wagon.carry) {
        // A driver an earlier teleport of this wagon is still carrying -- a second `!caravan tp` while the first is under way -- is sent on to the
        // new place: asked for again, from where it is now, or it would be put back on a wagon far from the ground it has loaded.
        if (ClientState* driver = sink_.connection(wagon.carry->driver_key)) {
            carry = *wagon.carry;
            carry->who = who;
            // Where the driver really is, which the landing test compares its place with. A teleport the client has not TAKEN yet -- still being placed -- was sent from where the
            // character stood, and `position_current` is the first destination by now, written the moment that was asked: reading it would make the replacement's origin a
            // place the player never was, and a placing that times out with the player still beside the wagon would read as a landing (the first review of the caravans, CR1).
            // The origin of the placing is the one EmberspringService::teleport_player keeps for a placing it replaces.
            carry->from = driver->teleport && driver->teleport->stage() == PlayerTeleport::Stage::Place ? driver->teleport->from() : driver->position_current.value_or(carry->from);
            on_its_way = true;
        } else {
            // Its connection is gone: nobody is carried any more, and this teleport moves the wagon at once (below). The carry is dropped here, or the
            // next tick would let go of a driver that is gone and say the wagon stays where it was, which it does not.
            driver_note = wagon.carry->name + " was being carried by an earlier teleport of it, and its connection is gone: nobody is carried";
            wagon.carry.reset();
        }
    }

    if (raft) ++result.rafts;
    if (!carry) {
        // Nobody to wait for: the wagon goes at once. The owner's client may be far from the place and have no ground loaded there (`place_wagon`).
        place_wagon(wagon, to);
        ++result.moved;
        spdlog::info("[Caravan] {} moved the wagon actor={:#x} from ({:.0f}, {:.0f}, {:.0f}) to ({:.0f}, {:.0f}, {:.0f}), facing {:.1f} deg: {}{}", who,
                     id.ObjectId, from[0], from[1], from[2], to[0], to[1], to[2], wagon.params.yaw_deg, raft ? "a raft, which stays a raft; " : "",
                     driver_note);
        return;
    }

    // A driver: the wagon STAYS WHERE IT IS. The player goes where the wagon will put its driver down at the new place, and faces as the wagon does; the
    // wagon is moved there when that teleport has landed it (`step_carry`) -- the live round of 2026-10-02 moved it first, and the player's client, frozen
    // for 51 s loading the destination, had a wagon that was not where it stood -- and the player is put back on it.
    carry->to = sink_.ground_rider_detach(
        to,
        CaravanRideCodec::detach_point(to, wagon.params.yaw_deg,
                                       raft ? CaravanRideCodec::kRaftDetachOffset : CaravanRideCodec::kDetachOffset),
        raft);
    carry->wagon_to = to;
    carry->yaw_deg = wagon.params.yaw_deg;
    carry->asked = now;
    carry->taken = false;
    carry->taken_at = {};
    carry->long_wait_logged = false;
    carry->refusal.clear();
    ++result.carried;
    spdlog::info("[Caravan] {} is moving the wagon actor={:#x} from ({:.0f}, {:.0f}, {:.0f}) to ({:.0f}, {:.0f}, {:.0f}), facing {:.1f} deg: {}{} {} and is "
                 "teleported to ({:.0f}, {:.0f}, {:.0f}); the wagon stays where it is until that has landed it, then moves there and {} is put back on it",
                 who, id.ObjectId, from[0], from[1], from[2], to[0], to[1], to[2], wagon.params.yaw_deg, raft ? "a raft, which stays a raft; " : "",
                 carry->name, on_its_way ? "was still on its way from an earlier teleport of it" : "was got off it first", carry->to[0], carry->to[1],
                 carry->to[2], carry->name);
    wagon.carry = std::move(carry);
    step_carry(wagon, now);   // the first ask, now: the teardown went first
}

void CaravanService::place_wagon(Wagon& wagon, const CharacterPosition& to) {
    // A landing the Unstuck still owed (64 ms after its relocation) is not sent: the wagon is not where it fell any more.
    wagon.unstuck.landing.reset();
    // The wagon is at its new place, for every open from now on, with the transform clock of the moment. Its mode and heading are what they were.
    wagon.params.x_cm = to[0];
    wagon.params.y_cm = to[1];
    wagon.params.z_cm = to[2];
    wagon.params.server_time = static_cast<float>(sink_.world_seconds());
    body_follows(wagon);
    // ONE block, to every connection that has it open and whole: where it stands and the transform clock -- handles 7 and 31, which retail's relocation of a
    // stationary wagon writes (L__Wagon_Unstuck pkt1172, among others) and conversion_ended / state_block write for a vehicle that moves -- and movement mode
    // None (33). The mode is this server's: a wagon the owner's client has no ground under is a simulated proxy in Walking, and falls (retail's unstuck
    // sets mode 3 and lets it fall onto ground the player stands on, which this server cannot know is loaded where it moves a wagon). A view whose open is
    // still going out is owed the state instead (`owes_state`: state_block reads the wagon as it is now, place included).
    VehicleState moved;
    moved.place = VehiclePlace{to[0], to[1], to[2], wagon.params.yaw_deg};
    moved.server_time = wagon.params.server_time;
    moved.movement_mode = kMovementModeNone;
    tell_views(sink_.connections(), wagon.params.actor.ObjectId, CaravanConversionCodec::vehicle_state(moved), std::string());
    refresh_road(wagon);
    // A teleport is a settled change: the wagon's new place is saved.
    persist(wagon);
}

void CaravanService::step_carries(TimePoint now) {
    for (auto& [actor, wagon] : wagons_)
        if (wagon.carry) step_carry(wagon, now);
}

bool CaravanService::step_carry(Wagon& wagon, TimePoint now) {
    Carry& carry = *wagon.carry;
    const FIntrepidNetworkGUID id = wagon.params.actor;
    // The player is not put back on: it stays on foot wherever the teleport has left it, and the WAGON STAYS WHERE IT WAS -- nothing says the
    // owner's client has loaded the ground where it was to go -- and the line says why. (What `carry` names is read before the reset.) A player that
    // got on the wagon by itself is the one case where it is not on foot.
    const auto let_go = [&](const std::string& why, bool on_foot = true) {
        spdlog::info("[Caravan] {} is not put back on the wagon actor={:#x}: {}; {}the wagon stays where it was, at ({:.0f}, {:.0f}, {:.0f})", carry.name,
                     id.ObjectId, why, on_foot ? "the player stays on foot and " : "", wagon.params.x_cm, wagon.params.y_cm, wagon.params.z_cm);
        wagon.carry.reset();
        return true;
    };
    ClientState* cs = sink_.connection(carry.driver_key);
    if (!cs) return let_go("its connection is gone");
    if (wagon.conversion || wagon.mode == VehicleMode::Construction) return let_go("the wagon is under construction");
    if (wagon.ride) {
        // The player got on the wagon itself while the carry waited. The carry is over, and so is the PAWN's teleport it asked for: left pending it would answer the player's next move --
        // one already in flight, or the first after it gets off -- with a correction to the destination, though the wagon stayed behind (the first review of the caravans, CR1). Only the
        // carry's own teleport (its destination is the carry's), and the sink calls off only a placing the client has not taken: the pawn of a taken one is held at the destination.
        if (cs->teleport && cs->teleport->to() == carry.to) sink_.cancel_teleport(carry.driver_key);
        return let_go(wagon.ride->rider.name + " is on it already", false);
    }
    const auto player = sink_.player(carry.driver_key);
    if (!player || player->guid != wagon.params.owner_guid) return let_go("its connection plays another character now");
    if (player->dead) return let_go("the character is dead");

    // Asking: the teleport is the one every `!tp` is. It answers the character's own moves, so it is refused until the first of them after the
    // dismount has come, and asked again on every tick until the sink says yes.
    if (!carry.taken) {
        const auto refused = sink_.teleport_player(carry.driver_key, carry.to[0], carry.to[1], carry.to[2], carry.yaw_deg);
        if (refused) {
            if (*refused != carry.refusal) {
                carry.refusal = *refused;
                spdlog::info("[Caravan] {}'s teleport to ({:.0f}, {:.0f}, {:.0f}) is not taken up yet: {}; it is asked again on every tick for up to {} s",
                             carry.name, carry.to[0], carry.to[1], carry.to[2], *refused, whole_seconds(kCarryAsksFor));
            }
            if (now - carry.asked >= kCarryAsksFor)
                return let_go(fmt::format("its teleport was not taken up in {} s: {}", whole_seconds(kCarryAsksFor), *refused));
            return false;
        }
        carry.taken = true;
        carry.taken_at = now;
        spdlog::info("[Caravan] {}'s teleport to ({:.0f}, {:.0f}, {:.0f}) facing {:.1f} deg is taken up {:.1f} s after it was asked for: the wagon actor={:#x} "
                     "moves to ({:.0f}, {:.0f}, {:.0f}) and {} is put back on it once the teleport has landed it", carry.name, carry.to[0], carry.to[1],
                     carry.to[2], carry.yaw_deg, seconds_between(carry.asked, now), id.ObjectId, carry.wagon_to[0], carry.wagon_to[1], carry.wagon_to[2],
                     carry.name);
        return false;
    }

    // Waiting: the teleport the sink took up holds `ClientState::teleport` until the client has taken it and been let fall, or given it up -- as long
    // as it is there it is alive, and it is waited for. A client that loads a heavy destination sends no moves, and the teleport's own timeouts run on
    // moves; only the safety cap ends the wait.
    if (cs->teleport) {
        if (cs->teleport->to() != carry.to) return let_go("another teleport has taken it elsewhere");
        const auto waited = now - carry.taken_at;
        if (waited >= kCarryGivesUpAfter)
            return let_go(fmt::format("its teleport has not landed in {} s (its client has sent no move that finished it)", whole_seconds(kCarryGivesUpAfter)));
        if (!carry.long_wait_logged && waited >= kCarryLongWait) {
            carry.long_wait_logged = true;
            spdlog::info("[Caravan] {}'s teleport has not landed it after {} s: its client is probably still loading the destination, and sends no moves "
                         "meanwhile; the teleport is waited for up to {} s, and the wagon actor={:#x} stays where it is until then", carry.name,
                         whole_seconds(waited), whole_seconds(kCarryGivesUpAfter), id.ObjectId);
        }
        return false;
    }

    // Over. PlayerTeleport reset `ClientState::teleport` on Done and on Abandoned alike, so where the player is tells which: the midpoint rule
    // the teleport itself judges a report of the new place by (PlayerTeleport::reports_new_place) -- nearer to where it was sent than to where it
    // came from. A player the client never moved is not put on a wagon far from the ground the client has loaded.
    if (!cs->position_current) return let_go("the server does not know where it stands");
    const auto& at = *cs->position_current;
    if (distance_squared(at, carry.to) > distance_squared(at, carry.from))
        return let_go(fmt::format("the teleport did not land it: it stands at ({:.0f}, {:.0f}, {:.0f}), nearer to where it was put down, ({:.0f}, "
                                  "{:.0f}, {:.0f}), than to where it was sent, ({:.0f}, {:.0f}, {:.0f})",
                                  at[0], at[1], at[2], carry.from[0], carry.from[1], carry.from[2], carry.to[0], carry.to[1], carry.to[2]));

    // The teleport has landed the player: the ground around the destination is loaded on its client, which is what a wagon parked there needs. NOW the
    // wagon is moved -- to every view, the owner's first among them -- and then the player is put back on it, with the ride's own sequence. The real
    // durations are in the log: a live round reads a slow client from them.
    const std::string driver_key = carry.driver_key;
    const std::string name = carry.name;
    const std::string who = carry.who;
    const CharacterPosition wagon_to = carry.wagon_to;
    const CharacterPosition old_place{wagon.params.x_cm, wagon.params.y_cm, wagon.params.z_cm};
    const double after_asked = seconds_between(carry.asked, now);
    const double after_taken = seconds_between(carry.taken_at, now);
    const double whole = seconds_between(carry.since, now);
    wagon.carry.reset();
    spdlog::info("[Caravan] {}'s teleport has landed it at ({:.0f}, {:.0f}, {:.0f}): {:.1f} s after the sink took it up, {:.1f} s after it was asked for, "
                 "{:.1f} s after it was got off", name, at[0], at[1], at[2], after_taken, after_asked, whole);
    place_wagon(wagon, wagon_to);
    spdlog::info("[Caravan] {} moved the wagon actor={:#x} from ({:.0f}, {:.0f}, {:.0f}) to ({:.0f}, {:.0f}, {:.0f}), facing {:.1f} deg, {:.1f} s after the "
                 "teleport was asked for: it waited for {} to land", who, id.ObjectId, old_place[0], old_place[1], old_place[2], wagon_to[0], wagon_to[1],
                 wagon_to[2], wagon.params.yaw_deg, after_asked, name);

    // The ride's own refusals still hold -- it is on a mount, the server has no pawn for it -- and the player stays on foot, beside a wagon that was moved
    // all the same: it stands on the destination's ground.
    const auto left_beside = [&](const std::string& why) {
        spdlog::info("[Caravan] {} is not put back on the wagon actor={:#x}: {}; the wagon was moved there all the same and the player stays on foot beside it",
                     name, id.ObjectId, why);
        return true;
    };
    if (const auto refusal = why_not_ride(*cs, driver_key, wagon, player); !refusal.empty()) return left_beside(refusal);
    const auto rider = sink_.rider(driver_key);
    if (!rider) return left_beside("the server has no pawn for it");
    const uint32_t channel = cs->caravan_views.views.at(id.ObjectId).channel;   // why_not_ride has seen the view
    ride(*cs, driver_key, wagon, *rider, channel);
    spdlog::info("[Caravan] {} is put back on the wagon actor={:#x}, {:.1f} s after it was got off", name, id.ObjectId, whole);
    return true;
}

// ---- the speed boost (docs/caravans.md M7.7d "as built") --------------------------------------------------------------------------------

void CaravanService::start_boost(ClientState& cs, const std::string& client_key, uint32_t channel, Wagon& wagon, const std::string& who,
                                 TimePoint now) {
    const FIntrepidNetworkGUID id = wagon.params.actor;
    const char* const what = CaravanOpenCodec::kAbilityNames[CaravanOpenCodec::kSpeedBoostSlot];
    if (wagon.conversion) {
        spdlog::info("[Caravan] {}'s {} on the wagon actor={:#x} is refused: the wagon is under construction; nothing is sent", who, what, id.ObjectId);
        return;
    }
    // The ability's cost (design/ability-definitions.json:5799-5806): the wagon's public Mana pays it, or the boost is refused -- nothing is sent, no cooldown, no speeds.
    auto& stats = wagon.params.stats;
    if (static_cast<double>(stats.mana) < BasicCaravan::kBoostManaCost) {
        spdlog::info("[Caravan] {}'s {} on the wagon actor={:#x} is refused: it costs {:.0f} Mana and the wagon holds {:.0f} of {:.0f}; nothing is sent", who, what, id.ObjectId,
                     BasicCaravan::kBoostManaCost, stats.mana, stats.max_mana);
        return;
    }
    // The road under the wagon first: a change of it goes out on its own (refresh_road), before the charge and the boost, which go out together below.
    refresh_road(wagon);
    const float mana_before = stats.mana;
    stats.mana = static_cast<float>(static_cast<double>(stats.mana) - BasicCaravan::kBoostManaCost);
    wagon.mana_synced = stats.mana;
    wagon.last_mana_regen = now;
    const bool refreshed = wagon.boost.has_value();
    wagon.boost = Boost{now + boost_time()};

    // The ability's own answer, in the form retail answers the conversions (pkt127): a `Cooldowns` entry on the wagon's AbilityComponent, 1 s, on the
    // wagon's one key (`cooldown_key`). A NEW entry for every boost, taken out when its second is up (`take_out_boost_cooldown`), and RELIABLY: retail's
    // unreliable property bunch is resent by the engine when it is lost, this server's unreliable send is not -- the second boost of #1698 was
    // answered into a datagram the client reported lost, and the slot stayed grey from then on (docs/caravans.md M7.7d, "the cooldown entry").
    // An entry still standing (a press inside its second) is taken out first, as the mount's Dash's is (MountSprint).
    take_out_boost_cooldown(wagon);
    AbilityCooldown cooldown;
    cooldown.ability_id = CaravanOpenCodec::kAbilities[CaravanOpenCodec::kSpeedBoostSlot];
    cooldown.seconds = CaravanBoostCodec::kCooldownSeconds;
    cooldown.started = sink_.effect_seconds();
    cooldown.ends = cooldown.started + static_cast<double>(CaravanBoostCodec::kCooldownSeconds);
    cooldown.charges = 0;
    const uint32_t item = CaravanBoostCodec::kFirstCooldownItem + wagon.boost_cooldowns++;
    try {
        if (sink_.wagon_blocks(cs, client_key, channel,
                               CooldownCodec::cooldown_at(CaravanOpenCodec::component_at(id, CaravanOpenCodec::kAbilityOffset), wagon.cooldown_key + 1, item,
                                                          cooldown))) {
            ++wagon.cooldown_key;
            wagon.boost_cooldown = BoostCooldown{client_key, item, now + seconds_of(static_cast<double>(CaravanBoostCodec::kCooldownSeconds))};
        } else {
            spdlog::warn("[Caravan] {}'s cooldown could not be sent", who);
        }
    } catch (const std::exception& error) {
        spdlog::warn("[Caravan] {}'s {} could not be answered: {}", who, what, error.what());
    }
    // The speeds and the Mana: the driver's own array first, then every connection that has the wagon open.
    sync_boost(wagon);

    const auto rest = speeds_of(wagon, false);
    const auto up = speeds_of(wagon, true);
    spdlog::info("[Caravan] {} triggered {} on the wagon actor={:#x}: {} for {:.0f} s -- Caravan_MoveSpeed {:.1f} -> {:.1f} and Caravan_MoveSpeedWater {:.1f} "
                 "-> {:.1f} to every connection that has it open; to the driver, Caravan_MoveSpeedBaseMod {:.1f} -> {:.1f}, Caravan_AccelerationBase "
                 "{:.0f} -> {:.0f} and Caravan_Acceleration {:.0f} -> {:.0f}; the ability's {:.0f} Mana are charged: Mana {:.0f} -> {:.0f}, and the wagon's public sheet "
                 "holds {}; its cooldown, {:.0f} s, is entry {} of the wagon's Cooldowns, key {}",
                 who, what, id.ObjectId, refreshed ? "the boost is refreshed" : "the wagon is boosted", BasicCaravan::kBoostSeconds,
                 static_cast<double>(rest.move_speed), static_cast<double>(up.move_speed), static_cast<double>(rest.move_speed_water),
                 static_cast<double>(up.move_speed_water), static_cast<double>(rest.move_speed_base_mod), static_cast<double>(up.move_speed_base_mod),
                 static_cast<double>(rest.acceleration_base), static_cast<double>(up.acceleration_base), static_cast<double>(rest.acceleration),
                 static_cast<double>(up.acceleration), BasicCaravan::kBoostManaCost, mana_before, stats.mana, mana_note(stats),
                 static_cast<double>(CaravanBoostCodec::kCooldownSeconds), item, wagon.cooldown_key);
}

void CaravanService::take_out_boost_cooldown(Wagon& wagon) {
    if (!wagon.boost_cooldown) return;
    const uint64_t actor = wagon.params.actor.ObjectId;
    const BoostCooldown entry = *wagon.boost_cooldown;
    ClientState* cs = sink_.connection(entry.client_key);
    const CaravanViews::View* view = nullptr;
    if (cs)
        if (const auto found = cs->caravan_views.views.find(actor); found != cs->caravan_views.views.end()) view = &found->second;
    if (!view || !view->delivery.opened) {
        // Nobody holds it: the client is gone, or its view of the wagon was closed and a reopen starts with an empty array.
        wagon.boost_cooldown.reset();
        return;
    }
    if (!sink_.wagon_blocks(*cs, entry.client_key, view->channel,
                            CooldownCodec::cooldown_ended_at(CaravanOpenCodec::component_at(wagon.params.actor, CaravanOpenCodec::kAbilityOffset),
                                                             wagon.cooldown_key + 1, wagon.cooldown_key, entry.item))) {
        spdlog::warn("[Caravan] the end of the speed boost's cooldown on the wagon actor={:#x} could not be sent to {}: asked again", actor, entry.client_key);
        return;
    }
    ++wagon.cooldown_key;
    wagon.boost_cooldown.reset();
    spdlog::info("[Caravan] the speed boost's cooldown on the wagon actor={:#x} is over: entry {} taken out of its Cooldowns (key {}) on {}", actor, entry.item,
                 wagon.cooldown_key, entry.client_key);
}

void CaravanService::end_boost(Wagon& wagon, ClientState* driver, const std::string& why) {
    if (!wagon.boost) return;
    wagon.boost.reset();
    wagon.last_mana_regen = TimePoint{};
    // The driver's connection is left alone when it is not there to be told: what it would be sent is to a client that is gone (or another
    // session's).
    const std::string skip = !driver && wagon.ride ? wagon.ride->driver_key : std::string();
    sync_boost(wagon, skip);
    spdlog::info("[Caravan] the speed boost of the wagon actor={:#x} is over: {}; the speeds are back to Caravan_MoveSpeed {:.1f}, Caravan_MoveSpeedWater {:.1f}{}",
                 wagon.params.actor.ObjectId, why, static_cast<double>(speeds_of(wagon, false).move_speed),
                 static_cast<double>(speeds_of(wagon, false).move_speed_water),
                 wagon.ride ? fmt::format(" (the driver's top speed this ride so far: {:.1f} cm/s forward)", wagon.ride->drive.top_forward_cm_per_second())
                            : std::string());
}

void CaravanService::step_boosts(TimePoint now) {
    for (auto& [actor, wagon] : wagons_) {
        if (wagon.boost_cooldown && now >= wagon.boost_cooldown->ends) take_out_boost_cooldown(wagon);
        if (!wagon.boost || now < wagon.boost->until) continue;
        ClientState* driver = wagon.ride ? sink_.connection(wagon.ride->driver_key) : nullptr;
        end_boost(wagon, driver, "its 15 s are up");
    }
}

void CaravanService::step_mana_regen(TimePoint now) {
    const double rate = aoc::balance::caravan_mana_regen_per_second();
    if (!(rate > 0.0)) return;
    for (auto& [actor, wagon] : wagons_) {
        (void)actor;
        if (wagon.dead || wagon.boost || wagon.turn_in.active() || wagon.mode == VehicleMode::Construction) continue;
        auto& stats = wagon.params.stats;
        if (stats.mana >= stats.max_mana) {
            wagon.last_mana_regen = now;
            continue;
        }
        if (wagon.last_mana_regen == TimePoint{}) {
            wagon.last_mana_regen = now;
            continue;
        }
        const double elapsed = seconds_between(wagon.last_mana_regen, now);
        if (elapsed < 1.0) continue;
        const float prev = stats.mana;
        stats.mana = (std::min)(stats.max_mana, static_cast<float>(static_cast<double>(stats.mana) + rate * elapsed));
        wagon.last_mana_regen = now;
        const bool crossed_boost = static_cast<double>(prev) < BasicCaravan::kBoostManaCost &&
                                   static_cast<double>(stats.mana) >= BasicCaravan::kBoostManaCost;
        if (stats.mana >= stats.max_mana || crossed_boost || (stats.mana - wagon.mana_synced) >= 5.0f) {
            wagon.mana_synced = stats.mana;
            sync_boost(wagon);
        }
    }
}

void CaravanService::start_utility(ClientState& cs, const std::string& client_key, uint32_t channel, Wagon& wagon,
                                   Wagon::UtilitySlot& slot, const std::string& who, TimePoint now) {
    if (!slot.spec.ability_id) return;
    const auto& spec = slot.spec;
    const FIntrepidNetworkGUID id = wagon.params.actor;
    if (wagon.dead || wagon.turn_in.active() || wagon.conversion) {
        spdlog::info("[Caravan] {}'s {} on actor={:#x} refused: wagon unavailable", who, spec.ability_name, id.ObjectId);
        return;
    }
    if (now < slot.cd_until) {
        spdlog::debug("[Caravan] {}'s {} on actor={:#x} refused: on cooldown", who, spec.ability_name, id.ObjectId);
        return;
    }
    auto& stats = wagon.params.stats;
    if (static_cast<double>(stats.mana) < static_cast<double>(spec.mana_cost)) {
        spdlog::info("[Caravan] {}'s {} on actor={:#x} refused: needs {:.0f} Mana, holds {:.0f}", who, spec.ability_name,
                     id.ObjectId, spec.mana_cost, stats.mana);
        return;
    }
    stats.mana = static_cast<float>((std::max)(0.0, static_cast<double>(stats.mana) - static_cast<double>(spec.mana_cost)));
    wagon.last_mana_regen = now;
    wagon.mana_synced = stats.mana;
    const float cd_s = (std::max)(1.0f, spec.cooldown_seconds);
    slot.cd_until = now + seconds_of(static_cast<double>(cd_s));

    AbilityCooldown cooldown;
    cooldown.ability_id = spec.ability_id;
    cooldown.seconds = cd_s;
    cooldown.started = sink_.effect_seconds();
    cooldown.ends = cooldown.started + static_cast<double>(cd_s);
    cooldown.charges = 0;
    slot.cooldown_started = cooldown.started;
    slot.cooldown_ends = cooldown.ends;
    const size_t slot_idx = static_cast<size_t>(&slot - wagon.utilities.data());
    const auto view = cs.caravan_views.views.find(id.ObjectId);
    if (view != cs.caravan_views.views.end() && slot_idx < 32)
        view->second.utility_cooldowns_shown &= ~(1u << slot_idx);
    try {
        if (!sink_.wagon_unreliable(
                cs, client_key, channel,
                CooldownCodec::cooldown_at(CaravanOpenCodec::component_at(id, CaravanOpenCodec::kAbilityOffset),
                                           ++wagon.cooldown_key, slot.cooldown_item, cooldown))) {
            spdlog::warn("[Caravan] {}'s {} cooldown could not be sent", who, spec.ability_name);
        } else if (view != cs.caravan_views.views.end() && slot_idx < 32) {
            view->second.utility_cooldowns_shown |= (1u << slot_idx);
        }
    } catch (const std::exception& error) {
        spdlog::warn("[Caravan] {}'s {} cooldown error: {}", who, spec.ability_name, error.what());
    }
    sync_boost(wagon);

    const std::array<double, 3> at = wagon.ride ? wagon.ride->drive.location()
                                                : std::array<double, 3>{wagon.params.x_cm, wagon.params.y_cm, wagon.params.z_cm};
    const double yaw = wagon.ride ? wagon.ride->drive.yaw_deg() : wagon.params.yaw_deg;
    if (spec.ability_name == "Caravan_ActiveMitigation") {
        wagon.mitigation_buff_until = now + seconds_of(10.0);
        wagon.mitigation_buff_active = true;
        sink_.body_damage_mult(id.ObjectId, 0.5);
        spdlog::info("[Caravan] {} activated Caravan_ActiveMitigation on actor={:#x} (50% mitigation for 10s)", who, id.ObjectId);
    } else if (spec.ability_name == "Caravan_HealingAura") {
        wagon.utility_aura = Wagon::UtilityAura{Wagon::UtilityKind::HealingAura, client_key, now + seconds_of(10.0),
                                                now + seconds_of(1.0), at};
        sink_.caravan_utility_heal_pulse(client_key, at, 1000.0);
        spdlog::info("[Caravan] {} activated Caravan_HealingAura on actor={:#x} (10s aura, 1000 cm)", who, id.ObjectId);
    } else if (spec.ability_name == "Caravan_RepulsorBlast") {
        sink_.caravan_utility_repulsor_blast(client_key, at, 1500.0);
        spdlog::info("[Caravan] {} triggered Caravan_RepulsorBlast on actor={:#x} (1500 cm AoE)", who, id.ObjectId);
    } else if (spec.ability_name == "Caravan_Trample") {
        wagon.utility_aura = Wagon::UtilityAura{Wagon::UtilityKind::Trample, client_key, now + seconds_of(10.0),
                                                now + seconds_of(0.5), at};
        sink_.caravan_utility_trample_pulse(client_key, at, yaw, 600.0, 300.0);
        spdlog::info("[Caravan] {} activated Caravan_Trample on actor={:#x} (10s aura, 600x300 cm)", who, id.ObjectId);
    }
}

void CaravanService::step_utility_auras(TimePoint now) {
    for (auto& [actor, wagon] : wagons_) {
        if (wagon.mitigation_buff_active && (wagon.dead || now >= wagon.mitigation_buff_until)) {
            wagon.mitigation_buff_active = false;
            sink_.body_damage_mult(actor, 1.0);
        }
        if (!wagon.utility_aura) continue;
        if (!wagon.ride || wagon.dead || wagon.turn_in.active() || wagon.mode == VehicleMode::Construction ||
            now >= wagon.utility_aura->until) {
            wagon.utility_aura.reset();
            continue;
        }
        if (now < wagon.utility_aura->next_tick) continue;
        const std::array<double, 3> at = wagon.ride->drive.location();
        const double yaw = wagon.ride->drive.yaw_deg();
        if (wagon.utility_aura->kind == Wagon::UtilityKind::HealingAura) {
            wagon.utility_aura->next_tick = now + seconds_of(1.0);
            wagon.utility_aura->last_at = at;
            sink_.caravan_utility_heal_pulse(wagon.utility_aura->driver_key, at, 1000.0);
        } else if (wagon.utility_aura->kind == Wagon::UtilityKind::Trample) {
            wagon.utility_aura->next_tick = now + seconds_of(0.5);
            const double moved = std::hypot(at[0] - wagon.utility_aura->last_at[0],
                                            at[1] - wagon.utility_aura->last_at[1]);
            wagon.utility_aura->last_at = at;
            if (wagon.ride->relay_moving || moved >= 25.0)
                sink_.caravan_utility_trample_pulse(wagon.utility_aura->driver_key, at, yaw, 600.0, 300.0);
        }
    }
}

void CaravanService::sync_boost(Wagon& wagon, const std::string& skip) {
    const uint64_t actor = wagon.params.actor.ObjectId;
    // The driver's own array, which only the driver holds ...
    if (wagon.ride && wagon.ride->driver_key != skip)
        if (ClientState* driver = sink_.connection(wagon.ride->driver_key)) reconcile_owner_boost(*driver, wagon.ride->driver_key, wagon);
    // ... and the public array of every connection that has the wagon open: the driver's own connection too, which holds it like any viewer.
    for (auto& [key, cs] : sink_.connections()) {
        if (key == skip) continue;
        const auto found = cs.caravan_views.views.find(actor);
        if (found == cs.caravan_views.views.end()) continue;
        reconcile_boost(cs, key, wagon, found->second);
    }
}

void CaravanService::reconcile_boost(ClientState& cs, const std::string& client_key, const Wagon& wagon, CaravanViews::View& view) {
    if (!view.delivery.opened) return;
    const bool boosted = wagon.boost.has_value();
    // What this connection's public array is owed, compared with what it holds: the Health, the boost's speeds, the road's and the combat's. ONE delta on ONE key chain (`View::stats_key`): a view whose send failed, or whose open
    // was going out while the wagon was hit, boosted or put in combat, is brought to the wagon as it is NOW, not replayed hit by hit.
    // A wagon killed that this view was not told of yet keeps its Health out of this delta: the death tick carries Health 0 on the key after (`reconcile_death`, L pkt321 / A pkt433).
    const float target_health = wagon.dead ? 0.0f : wagon.params.stats.health;
    const bool with_health = !(wagon.dead && !view.dead_shown) && view.health_shown != target_health;
    // The Mana the boost's charge took (start_boost): the wagon's public Mana, item 22, which is what the client checks the boost's cost against.
    const bool mana_changed = view.mana_shown != wagon.params.stats.mana;
    const bool boost_changed = view.boost_shown != boosted;
    const bool road_changed = view.road_mod_shown != wagon.road_mod;
    const bool node_changed = view.node_mod_shown != wagon.node_boons.base_mod;
    const bool combat_changed = view.combat_info_shown != wagon.in_combat;
    if (with_health || mana_changed || boost_changed || road_changed || node_changed || combat_changed) {
        const auto speeds = speeds_of(wagon, boosted);
        // The items in the order of L pkt176: Health, then Caravan_MoveSpeed (halved while the wagon is in combat, or softened while SpeedBoost runs), then -- for the boost and the zone's Caravan boons, which
        // change Caravan_MoveSpeedBaseMod: road contact never changes water speed -- Caravan_MoveSpeedWater. Mana goes after Health, where the open writes it (kStatSlots).
        // The water speed is not halved: no source says the combat does it (docs/caravans-kill.md section 8).
        std::vector<aoc::wire::StatArrayItem> items;
        if (with_health) items.push_back(CaravanDeathCodec::health_item(target_health));
        if (mana_changed) items.push_back(BasicCaravan::mana_item(wagon.params.stats.mana));
        if (boost_changed || road_changed || node_changed || combat_changed) {
            const float shown_speed = (wagon.in_combat && boosted)
                ? speeds.move_speed * static_cast<float>(aoc::balance::caravan_combat_boost_speed_mult())
                : CaravanDeathCodec::move_speed_in_combat(speeds.move_speed, wagon.in_combat);
            items.push_back(CaravanDeathCodec::move_speed_item(shown_speed));
        }
        if (boost_changed || node_changed) items.push_back(BasicCaravan::public_speed_items(speeds)[1]);
        // The key moves by the number of items when the delta carries Health (L pkt176: 1260 to 1262, a hit's Health alone 1 more), and by one for the speeds alone (the boost's two items: 24 to 25, test_caravan_boost).
        const uint32_t key = view.stats_key + (with_health ? static_cast<uint32_t>(items.size()) : 1u);
        BunchWriter blocks;
        // The first hit of a fight: the combat state before the stats, in one send (L pkt176). The restore: combat_state(false) and the speed (A pkt870).
        if (combat_changed) append(blocks, CaravanDeathCodec::combat_state(wagon.params.actor, wagon.in_combat));
        append(blocks, CaravanBoostCodec::public_change(wagon.params.actor, items, key, view.stats_key));
        if (!sink_.wagon_blocks(cs, client_key, view.channel, blocks)) {
            // "boosted speeds", "restored speeds", "road speeds", "in-combat speeds", and "Health and ..." when the Health goes with them (the line the boost test reads: "speeds could not be sent to").
            std::string what = with_health ? "Health" : "";
            if (mana_changed) what += what.empty() ? "Mana" : " and Mana";
            if (boost_changed || road_changed || node_changed || combat_changed) {
                const char* kind = boost_changed ? (boosted ? "boosted" : "restored") : road_changed ? "road" : node_changed ? "zone boon" : wagon.in_combat ? "in-combat" : "out-of-combat";
                what += fmt::format("{}{} speeds", what.empty() ? "" : " and ", kind);
            }
            spdlog::warn("[Caravan] wagon actor={:#x}'s {} could not be sent to {}: asked again", wagon.params.actor.ObjectId, what, client_key);
            return;
        }
        // The client holds the new key now, and the change after this one builds on it.
        view.stats_key = key;
        if (with_health) view.health_shown = target_health;
        view.mana_shown = wagon.params.stats.mana;
        view.boost_shown = boosted;
        view.road_mod_shown = wagon.road_mod;
        view.node_mod_shown = wagon.node_boons.base_mod;
        view.combat_info_shown = wagon.in_combat;
    }
    reconcile_death(cs, client_key, wagon, view);
    reconcile_road_effect(cs, client_key, wagon, view);
    reconcile_node_effects(cs, client_key, wagon, view);
}

void CaravanService::reconcile_owner_boost(ClientState& cs, const std::string& client_key, Wagon& wagon) {
    if (!wagon.ride || wagon.ride->driver_key != client_key) return;
    Ride& ride = *wagon.ride;
    const bool boosted = wagon.boost.has_value();
    const auto speeds = speeds_of(wagon, boosted);
    if (!ride.owner_stats_opened) {
        if (!sink_.wagon_blocks(cs, client_key, ride.channel,
                                CaravanRideCodec::owner_stats(wagon.params.actor, owner_stats_of(wagon, speeds), BasicCaravan::kOwnerStatsArrayKey))) return;
        ride.owner_stats_opened = true;
        ride.owner_stats_key = BasicCaravan::kOwnerStatsArrayKey;
        ride.boost_shown = boosted;
        ride.road_mod_shown = wagon.road_mod;
        ride.node_mod_shown = wagon.node_boons.base_mod;
        return;
    }
    if (ride.boost_shown == boosted && ride.road_mod_shown == wagon.road_mod && ride.node_mod_shown == wagon.node_boons.base_mod) return;
    const uint32_t key = ride.owner_stats_key + 1;
    std::vector<aoc::wire::StatArrayItem> items;
    if (ride.boost_shown != boosted) {
        items = BasicCaravan::owner_speed_items(speeds);
    } else if (ride.node_mod_shown != wagon.node_boons.base_mod) {
        // The zone's Caravan boons change Caravan_MoveSpeedBaseMod alone, not the boost's acceleration.
        for (const auto& item : BasicCaravan::owner_speed_items(speeds))
            if (item.replication_id == BasicCaravan::kMoveSpeedBaseModItem) items.push_back(item);
    }
    if (ride.road_mod_shown != wagon.road_mod) items.push_back(BasicCaravan::road_speed_item(speeds.move_speed_road_mod));
    if (!sink_.wagon_blocks(cs, client_key, ride.channel,
                            CaravanBoostCodec::owner_change(wagon.params.actor, items, key, ride.owner_stats_key))) {
        spdlog::warn("[Caravan] the driver's {} speeds of the wagon actor={:#x} could not be sent to {}: asked again", boosted ? "boosted" : "restored",
                     wagon.params.actor.ObjectId, client_key);
        return;
    }
    ride.owner_stats_key = key;
    ride.boost_shown = boosted;
    ride.road_mod_shown = wagon.road_mod;
    ride.node_mod_shown = wagon.node_boons.base_mod;
}

BasicCaravan::Speeds CaravanService::speeds_of(const Wagon& wagon, bool boosted) {
    // Both add to Caravan_MoveSpeedBaseMod, whose mods add (multiply_stat_mods false, design/stat-definitions.json).
    const double base_mod = BasicCaravan::kMoveSpeedBaseMod + wagon.node_boons.base_mod +
                            (boosted ? BasicCaravan::kBoostMoveSpeedBaseMod : 0.0);
    const double acceleration_base = wagon.sheet.acceleration_base +
                                     (boosted ? BasicCaravan::kBoostAccelerationBase : 0.0);
    BasicCaravan::Speeds out;
    out.move_speed = static_cast<float>(240.0 * wagon.sheet.move_speed_base * base_mod +
                                        160.0 * wagon.sheet.move_speed_road * wagon.road_mod *
                                            aoc::balance::caravan_road_speed_mult());
    out.move_speed_water = static_cast<float>(120.0 * wagon.sheet.move_speed_base * base_mod +
                                              80.0 * wagon.sheet.move_speed_water_base * BasicCaravan::kMoveSpeedWaterMod);
    out.move_speed_base_mod = static_cast<float>(base_mod);
    out.acceleration_base = static_cast<float>(acceleration_base);
    out.acceleration = static_cast<float>(100.0 * acceleration_base);
    out.move_speed_road_mod = static_cast<float>(wagon.road_mod);
    return out;
}

CaravanService::WagonSheet CaravanService::build_sheet(const StabledVehicle& record,
                                                       aoc::protocol::emit::CaravanStats& stats) const {
    WagonSheet out;
    const bool has_installed = std::any_of(record.parts.begin(), record.parts.end(),
                                           [](const StabledPart& p) { return !p.base; });
    if (!has_installed) return out;
    const auto effective = effective_caravan_parts(record.parts);
    const auto sum_stat = [&](uint64_t stat_id, bool floor_each = false) -> std::optional<double> {
        double sum = 0.0;
        bool any = false;
        for (const auto* part : effective) {
            const uint32_t quality = part->item.creation && part->item.creation->quality > 0 ? part->item.creation->quality : 1u;
            const auto v = sink_.part_stat(part->item.variant.item_id, quality, stat_id);
            if (!v) continue;
            any = true;
            sum += floor_each ? std::floor(*v) : *v;
        }
        if (!any) return std::nullopt;
        return sum;
    };
    constexpr uint64_t kMaxHealthStat = 0x631f5d125679ULL;
    constexpr uint64_t kMaxManaStat = 0x634d486d5679ULL;
    constexpr uint64_t kUtilitySlotsStat = 0x5429e4d4da3f0004ULL;
    constexpr uint64_t kMoveSpeedBaseRatingStat = 0x5429e6f2d8ff1201ULL;
    constexpr uint64_t kMoveSpeedRoadRatingStat = 0x5429e6f303335172ULL;
    constexpr uint64_t kAccelerationBaseRatingStat = 0x5429e6f2d9181246ULL;
    constexpr uint64_t kTurnRateBaseRatingStat = 0x5429e6f2d926126bULL;
    constexpr uint64_t kMoveSpeedWaterBaseRatingStat = 0x5429e6f430ce6ca7ULL;

    if (const auto v = sum_stat(kMaxHealthStat, true); v && *v > 0.0) {
        stats.max_health = static_cast<float>(1.0 + *v);
        stats.health = stats.max_health;
    }
    if (const auto v = sum_stat(kMaxManaStat)) {
        stats.max_mana = static_cast<float>((std::max)(BasicCaravan::kBoostManaCost, 1.0 + *v));
        stats.mana = stats.max_mana;
    }
    if (const auto v = sum_stat(kCaravanCapacityWidthStat)) out.capacity_width = static_cast<float>(1.0 + *v);
    if (const auto v = sum_stat(kCaravanCapacityHeightStat)) out.capacity_height = static_cast<float>(1.0 + *v);
    if (const auto v = sum_stat(kUtilitySlotsStat)) out.utility_slots = static_cast<float>(1.0 + *v);
    // Retail hyperbolic rating curves (design/stat-equations.json, all five Coeff_Caravan_* = 100):
    // scale * rating / (rating + 100.0). At rating 100 (Caravan_Basic) this equals scale * 0.5.
    const auto rating_curve = [](double scale, double rating) {
        return rating <= 0.0 ? 0.0 : scale * rating / (rating + 100.0);
    };
    if (const auto v = sum_stat(kMoveSpeedBaseRatingStat)) {
        out.move_speed_base_rating = static_cast<float>(*v);
        out.move_speed_base = rating_curve(1.67, *v);
    }
    if (const auto v = sum_stat(kMoveSpeedRoadRatingStat)) {
        out.move_speed_road_rating = static_cast<float>(*v);
        out.move_speed_road = rating_curve(1.67, *v);
    }
    if (const auto v = sum_stat(kAccelerationBaseRatingStat)) {
        out.acceleration_base_rating = static_cast<float>(*v);
        out.acceleration_base = rating_curve(2.0, *v);
    }
    if (const auto v = sum_stat(kTurnRateBaseRatingStat)) {
        out.turn_rate_base_rating = static_cast<float>(*v);
        out.turn_rate_base = rating_curve(2.0, *v);
        out.turn_rate = static_cast<float>(25.0 * out.turn_rate_base);
    }
    if (const auto v = sum_stat(kMoveSpeedWaterBaseRatingStat)) {
        out.move_speed_water_base_rating = static_cast<float>(*v);
        out.move_speed_water_base = rating_curve(2.5, *v);
    }
    if (const uint64_t phys_id = sink_.stat_id_named("PhysicalMitigationRating")) {
        if (const auto v = sum_stat(phys_id); v && *v > 0.0) out.physical_mitigation_rating = *v;
    }
    if (const uint64_t mag_id = sink_.stat_id_named("MagicalMitigationRating")) {
        if (const auto v = sum_stat(mag_id); v && *v > 0.0) out.magical_mitigation_rating = *v;
    }
    stats.caravan_move_speed = static_cast<float>(240.0 * out.move_speed_base * BasicCaravan::kMoveSpeedBaseMod);
    stats.caravan_move_speed_water = static_cast<float>(
        120.0 * out.move_speed_base * BasicCaravan::kMoveSpeedBaseMod +
        80.0 * out.move_speed_water_base * BasicCaravan::kMoveSpeedWaterMod);
    return out;
}

std::vector<aoc::wire::StatArrayItem> CaravanService::owner_stats_of(const Wagon& wagon,
                                                                     const BasicCaravan::Speeds& values) {
    auto out = BasicCaravan::owner_stats(values);
    for (auto& row : out) {
        switch (row.replication_id) {
            case 140: row.value = static_cast<float>(wagon.sheet.move_speed_base); break;
            case 142: row.value = static_cast<float>(wagon.sheet.move_speed_road); break;
            case 147: row.value = static_cast<float>(wagon.sheet.turn_rate_base); break;
            case 123: row.value = wagon.sheet.capacity_width; break;
            case 125: row.value = wagon.sheet.capacity_height; break;
            case 127: row.value = wagon.sheet.utility_slots; break;
            case 141: row.value = wagon.sheet.move_speed_base_rating; break;
            case 143: row.value = wagon.sheet.move_speed_road_rating; break;
            case 151: row.value = wagon.sheet.acceleration_base_rating; break;
            case 148: row.value = wagon.sheet.turn_rate_base_rating; break;
            case 144: row.value = static_cast<float>(wagon.sheet.move_speed_water_base); break;
            case 145: row.value = wagon.sheet.move_speed_water_base_rating; break;
            case 146: row.value = wagon.sheet.turn_rate; break;
            default: break;
        }
    }
    return out;
}

void CaravanService::reconcile_rider(ClientState& cs, const std::string& client_key, const Wagon& wagon,
                                     CaravanViews::View& view) {
    if (!view.delivery.opened) return;
    if (wagon.ride && wagon.ride->driver_key == client_key) return;
    std::optional<ICaravanSink::RemoteRider> desired;
    if (wagon.ride) desired = sink_.remote_body(cs, wagon.ride->driver_key);
    const FIntrepidNetworkGUID& id = wagon.params.actor;

    if (view.rider_sent && (!desired || desired->actor.ObjectId != view.rider_sent->ObjectId)) {
        const std::array<double, 3> at{wagon.params.x_cm, wagon.params.y_cm, wagon.params.z_cm};
        const double yaw = wagon.params.yaw_deg;
        const auto detach = grounded_detach_of(wagon, at, yaw);
        if (!wagon.dead && !wagon.conversion) {
            BunchWriter wblocks;
            append(wblocks, CaravanRideCodec::rider_ptr(id, {}));
            if (!wagon.turn_in.active())
                append(wblocks, CaravanRideCodec::ride_input_reopened(id, wagon.params.owner_guid));
            if (!sink_.wagon_blocks(cs, client_key, view.channel, wblocks)) return;
        }
        if (const auto body_ch = sink_.remote_body_channel(cs, view.rider_sent->ObjectId)) {
            const auto interact = PlayerBody::at(*view.rider_sent, PlayerBody::kInteractInfo);
            if (!sink_.wagon_blocks(cs, client_key, *body_ch,
                                    MountLinkCodec::unseated(detach[0], detach[1], detach[2], yaw, {}, {},
                                                             CaravanRideCodec::kSimulatedProxy)))
                return;
            if (!sink_.wagon_blocks(cs, client_key, *body_ch,
                                    MountLinkCodec::mounted_at(CaravanOpenCodec::reference_of(interact), {})))
                return;
        }
        view.rider_sent.reset();
    }

    if (!view.rider_sent && desired) {
        if (view.owes_state) return;
        const bool raft = wagon.mode == VehicleMode::Water;
        if (raft && !view.character_mesh_exported) {
            export_character_mesh(cs, client_key, wagon, view);
            if (!view.character_mesh_exported) return;
        }
        BunchWriter wblocks;
        append(wblocks, CaravanRideCodec::rider_ptr(id, CaravanOpenCodec::reference_of(desired->actor)));
        append(wblocks, CaravanRideCodec::ride_interaction(id, CaravanOpenCodec::reference_of(desired->actor)));
        if (!sink_.wagon_blocks(cs, client_key, view.channel, wblocks)) return;
        const auto interact = PlayerBody::at(desired->actor, PlayerBody::kInteractInfo);
        if (!sink_.wagon_blocks(cs, client_key, desired->channel,
                                raft ? CaravanRideCodec::raft_seat(id) : CaravanRideCodec::seat(id)))
            return;
        if (!sink_.wagon_blocks(cs, client_key, desired->channel,
                                MountLinkCodec::mounted_at(CaravanOpenCodec::reference_of(interact),
                                                           CaravanOpenCodec::reference_of(id))))
            return;
        view.rider_sent = desired->actor;
    }
}

void CaravanService::reconcile_riders(::ClientTable& clients, const Wagon& wagon) {
    const uint64_t actor = wagon.params.actor.ObjectId;
    for (auto& [key, cs] : clients) {
        const auto found = cs.caravan_views.views.find(actor);
        if (found == cs.caravan_views.views.end()) continue;
        reconcile_rider(cs, key, wagon, found->second);
    }
}

void CaravanService::unseat_closing_view(ClientState& cs, const std::string& client_key, uint64_t actor,
                                         CaravanViews::View& view) {
    if (!view.rider_sent) return;
    std::array<double, 3> detach{};
    double yaw = 0;
    bool have_place = false;
    if (const auto live = wagons_.find(actor); live != wagons_.end()) {
        const auto& wagon = live->second;
        const std::array<double, 3> at{wagon.params.x_cm, wagon.params.y_cm, wagon.params.z_cm};
        yaw = wagon.params.yaw_deg;
        detach = grounded_detach_of(wagon, at, yaw);
        have_place = true;
    } else if (const auto ret = retired_.find(actor); ret != retired_.end()) {
        detach = ret->second.detach;
        yaw = ret->second.yaw_deg;
        have_place = true;
    }
    if (have_place) {
        if (const auto body_ch = sink_.remote_body_channel(cs, view.rider_sent->ObjectId)) {
            const auto interact = PlayerBody::at(*view.rider_sent, PlayerBody::kInteractInfo);
            sink_.wagon_blocks(cs, client_key, *body_ch,
                               MountLinkCodec::unseated(detach[0], detach[1], detach[2], yaw, {}, {},
                                                        CaravanRideCodec::kSimulatedProxy));
            sink_.wagon_blocks(cs, client_key, *body_ch,
                               MountLinkCodec::mounted_at(CaravanOpenCodec::reference_of(interact), {}));
        }
    }
    view.rider_sent.reset();
}

void CaravanService::refresh_node_boons(Wagon& wagon) {
    // A dead wagon keeps what it held: the boons' records persist through death (design/effect-records.json persists_through_death).
    if (wagon.dead) return;
    auto boons = wagon.mode == VehicleMode::Construction ? aoc::world::CaravanNodeBoons{}
                                                         : sink_.node_boons_at(wagon.params.x_cm, wagon.params.y_cm, wagon.params.z_cm);
    if (boons == wagon.node_boons) return;
    if (boons.effects != wagon.node_boons.effects) wagon.node_boons_start = sink_.effect_seconds();
    const auto previous_node = wagon.node_boons.node;
    const bool had_effects = !wagon.node_boons.effects.empty();
    wagon.node_boons = std::move(boons);
    if (wagon.node_boons.effects.empty() && had_effects)
        spdlog::info("[Caravan] the wagon actor={:#x} leaves the Caravan boons of node {}", wagon.params.actor.ObjectId, previous_node);
    else if (!wagon.node_boons.effects.empty())
        spdlog::info("[Caravan] the wagon actor={:#x} holds {} Caravan boon(s) of node {}: Caravan_MoveSpeedBaseMod +{:.2f}, Caravan_MoveSpeed {:.1f}",
                     wagon.params.actor.ObjectId, wagon.node_boons.effects.size(), wagon.node_boons.node, wagon.node_boons.base_mod,
                     static_cast<double>(speeds_of(wagon, false).move_speed));
}

void CaravanService::refresh_road(Wagon& wagon) {
    // A killed wagon is on no road any more: the death tick removes its road effect (A pkt433) and its speeds stay what they were.
    const auto contact = wagon.mode == VehicleMode::Ground && !wagon.dead
        ? sink_.road_at(wagon.params.x_cm, wagon.params.y_cm, wagon.params.z_cm) : std::nullopt;
    const uint64_t effect = contact ? contact->effect : 0;
    const double mod = wagon.dead ? wagon.road_mod : contact ? contact->road_mod : 0;
    if (effect != wagon.params.road_effect_record) wagon.params.road_effect_start = sink_.effect_seconds();
    wagon.params.road_effect_record = effect;
    wagon.road_mod = mod;
    refresh_node_boons(wagon);
    // The runtime open is a full, unboosted sheet at the actual contact and zone; an active boost catches up on its normal delta.
    const auto speeds = speeds_of(wagon, false);
    wagon.params.stats.caravan_move_speed = speeds.move_speed;
    wagon.params.stats.caravan_move_speed_water = speeds.move_speed_water;
    // Also retries owner/public/effect sends at unchanged contact; each array retains its own last successful key.
    sync_boost(wagon);
}

void CaravanService::reconcile_node_effects(ClientState& cs, const std::string& client_key, const Wagon& wagon, CaravanViews::View& view) {
    using aoc::protocol::emit::EffectInstance;
    using aoc::protocol::emit::EffectInstanceCodec;
    if (!view.delivery.opened) return;
    // On the effects chain the death tick moves too: nothing goes out ahead of a death this view was not told of yet.
    if (wagon.dead && !view.dead_shown) return;
    const auto stats = CaravanOpenCodec::component_at(wagon.params.actor, CaravanOpenCodec::kStatsOffset);
    const auto& wanted = wagon.node_boons.effects;
    const size_t slots = std::max(wanted.size(), view.node_effects_shown.size());
    for (size_t slot = 0; slot < slots; ++slot) {
        const uint64_t want = slot < wanted.size() ? wanted[slot] : 0;
        const uint64_t shown = slot < view.node_effects_shown.size() ? view.node_effects_shown[slot] : 0;
        if (want == shown) continue;
        const uint32_t key = view.effects_key + 1;
        const uint32_t item = CaravanOpenCodec::kNodeBoonFirstReplicationId + static_cast<uint32_t>(slot);
        EffectInstance effect;
        effect.record_id = want;
        effect.start_time = wagon.node_boons_start;
        effect.duration = EffectInstanceCodec::kEndless;
        effect.instigator = wagon.params.caravan_guid;
        effect.source = wagon.params.caravan_guid;
        const auto blocks = want ? EffectInstanceCodec::current_effect_at(stats.ObjectId, stats.ServerId, stats.Randomizer, key, item, effect)
                                 : EffectInstanceCodec::effect_ended_at(stats.ObjectId, stats.ServerId, stats.Randomizer, key, item);
        // A send that did not go is asked for again by the next call, on the same key.
        if (!sink_.wagon_blocks(cs, client_key, view.channel, blocks)) return;
        view.effects_key = key;
        if (view.node_effects_shown.size() <= slot) view.node_effects_shown.resize(slot + 1, 0);
        view.node_effects_shown[slot] = want;
    }
    while (!view.node_effects_shown.empty() && view.node_effects_shown.back() == 0) view.node_effects_shown.pop_back();
}

void CaravanService::reconcile_road_effect(ClientState& cs, const std::string& client_key, const Wagon& wagon, CaravanViews::View& view) {
    using aoc::protocol::emit::EffectInstance;
    using aoc::protocol::emit::EffectInstanceCodec;
    if (!view.delivery.opened || view.road_effect_shown == wagon.params.road_effect_record) return;
    // A killed wagon's road effect is removed by the death tick, which names it (`reconcile_death`), and not before it: a view not told of the death yet is not told the effect is gone either.
    if (wagon.dead && !view.dead_shown) return;
    const auto stats = CaravanOpenCodec::component_at(wagon.params.actor, CaravanOpenCodec::kStatsOffset);
    const uint32_t key = view.effects_key + 1;
    // Item 1 is the road slot, as in the capture default. Changing tier updates that item; leaving deletes only that item.
    EffectInstance effect;
    effect.record_id = wagon.params.road_effect_record;
    effect.start_time = wagon.params.road_effect_start;
    effect.duration = EffectInstanceCodec::kEndless;
    effect.instigator = wagon.params.caravan_guid;
    effect.source = wagon.params.caravan_guid;
    const auto blocks = effect.record_id
        ? EffectInstanceCodec::current_effect_at(stats.ObjectId, stats.ServerId, stats.Randomizer, key, CaravanOpenCodec::kRoadEffectReplicationId, effect)
        : EffectInstanceCodec::effect_ended_at(stats.ObjectId, stats.ServerId, stats.Randomizer, key, CaravanOpenCodec::kRoadEffectReplicationId);
    if (!sink_.wagon_blocks(cs, client_key, view.channel, blocks)) return;
    view.effects_key = key;
    view.road_effect_shown = effect.record_id;
}

// ---- the death (THE DEATH in caravan_service.h; docs/caravans-kill.md sections 3, 4 and 7) ----------------------------------------------------------------

namespace {

// The actor a wagon's event key names (`CaravanService::event_key`: its ObjectId in decimal); nothing for a key that is not one.
std::optional<uint64_t> actor_of_key(const std::string& key) {
    uint64_t actor = 0;
    const char* const first = key.data();
    const char* const last = key.data() + key.size();
    const auto parsed = std::from_chars(first, last, actor);
    if (parsed.ec != std::errc() || parsed.ptr != last) return std::nullopt;
    return actor;
}

}  // namespace

CaravanService::Wagon* CaravanService::wagon_by_key(const std::string& key) {
    const auto actor = actor_of_key(key);
    if (!actor) return nullptr;
    const auto found = wagons_.find(*actor);
    return found == wagons_.end() ? nullptr : &found->second;
}

CaravanDamage::HitOutcome CaravanService::hit(uint64_t actor, float health, TimePoint now) {
    const auto found = wagons_.find(actor);
    if (found == wagons_.end()) return CaravanDamage::HitOutcome::Unknown;
    if (found->second.logout_unresolved) {
        spdlog::info("[Caravan] the wagon actor={:#x} takes no hit: its logout storage outcome is not known yet", actor);
        return CaravanDamage::HitOutcome::Unknown;
    }
    // A turn-in whose outcome could not be read may be Stabled in the database already: the vehicle is not the world's to kill (`settle_turn_in` decides what it is). A wagon that fades after its turn-in has been forgotten by
    // CaravanDamage (`finish_turn_in`), which answers Unknown for it.
    if (const auto& pending = found->second.turn_in.pending; pending && pending->unresolved) {
        spdlog::info("[Caravan] the wagon actor={:#x} takes no hit: its turn-in's outcome is not known yet, and its vehicle may be in the stable already", actor);
        return CaravanDamage::HitOutcome::Unknown;
    }
    return damage_.hit(event_key(actor), health, now);
}

std::optional<aoc::world::RelationshipSide> CaravanService::wagon_side(uint64_t actor) const {
    const auto found = wagons_.find(actor);
    if (found == wagons_.end()) return std::nullopt;
    try {
        return CaravanDamage::side(found->second.params);
    } catch (const std::invalid_argument& error) {
        // Fails closed: a side with no alignment permits nothing, and the question is asked on every blow.
        spdlog::warn("[Caravan] the wagon actor={:#x} has no alignments the question \"who may hit it\" can read ({}): nobody may", actor, error.what());
        aoc::world::RelationshipSide none;
        none.instances.emplace();
        return none;
    }
}

void CaravanService::body_follows(const Wagon& wagon) {
    sink_.body_moved(wagon.params.actor.ObjectId, wagon.params.x_cm, wagon.params.y_cm, wagon.params.z_cm);
}

void CaravanService::stand_body(const Wagon& wagon) {
    try {
        sink_.body_stood(CaravanDamage::body(wagon.params, wagon.sheet.physical_mitigation_rating,
                                             wagon.sheet.magical_mitigation_rating));
    } catch (const std::invalid_argument& error) {
        spdlog::warn("[Caravan] the wagon actor={:#x} has no body to hit: {}", wagon.params.actor.ObjectId, error.what());
    }
}

bool CaravanService::alive(uint64_t actor) const {
    const auto found = wagons_.find(actor);
    return found != wagons_.end() && !found->second.dead;
}

std::optional<aoc::protocol::emit::FIntrepidNetworkGUID> CaravanService::wagon_for_target(
    const aoc::protocol::emit::FIntrepidNetworkGUID& target) const {
    if (!target.is_valid()) return std::nullopt;
    if (const auto direct = wagons_.find(target.ObjectId); direct != wagons_.end() && !direct->second.dead)
        return direct->second.params.actor;
    for (const auto& [actor, wagon] : wagons_) {
        (void)actor;
        if (wagon.dead) continue;
        if (aoc::protocol::emit::CaravanOpenCodec::trailer_target_collision(wagon.params.actor).ObjectId == target.ObjectId)
            return wagon.params.actor;
    }
    return std::nullopt;
}

std::optional<double> CaravanService::wagon_yaw_deg(uint64_t actor) const {
    const auto found = wagons_.find(actor);
    if (found == wagons_.end()) return std::nullopt;
    return found->second.params.yaw_deg;
}

void CaravanService::health_changed(const std::string& key, float health, bool enters_combat) {
    Wagon* wagon = wagon_by_key(key);
    if (!wagon) return;
    wagon->params.stats.health = health;
    if (enters_combat) wagon->in_combat = true;
    spdlog::debug("[Caravan] the wagon actor={:#x} has {:.0f} Health{}", wagon->params.actor.ObjectId, static_cast<double>(health), enters_combat ? " and is in combat" : "");
    // Every whole view is brought to it on its own key (`reconcile_boost`); one whose open is still going out holds the open's Health and is brought to it when the open is whole.
    sync_boost(*wagon);
}

void CaravanService::killed(const std::string& key) {
    Wagon* const found = wagon_by_key(key);
    if (!found) return;
    Wagon& wagon = *found;
    const uint64_t actor = wagon.params.actor.ObjectId;
    // 1. A turn-in that is pending is cancelled, as a refused one is: every view is told bIsTurningIn is over and the owner by a callout. (An unresolved one is never hit: `hit`.) The death tick's Busy inputs follow it.
    if (wagon.turn_in.pending) {
        const std::array<double, 3> at{wagon.params.x_cm, wagon.params.y_cm, wagon.params.z_cm};
        const std::string owner_key = owner_connection(wagon, wagon.turn_in.pending->owner_key);
        wagon.turn_in.pending.reset();
        const BunchWriter back = turn_in_.abandon(turn_in_wagon(wagon, at), owner_key, "the caravan was destroyed");
        tell_views(sink_.connections(), actor, back, std::string());
    }
    // 2. Whoever drives it is set down by the ride's own teardown, which also ends a boost (the speeds back, for every view) and cancels an Unstuck's cast or preview; the death tick's `rider_cleared` repeats the empty RiderPtr
    // for every view, the driver's too. A driver a teleport got off is not put back on a wreck.
    if (wagon.ride) end_ride(wagon, sink_.connection(wagon.ride->driver_key), "the wagon is destroyed");
    if (wagon.carry) {
        spdlog::info("[Caravan] {} is not put back on the wagon actor={:#x}: it is destroyed; the player stays on foot", wagon.carry->name, actor);
        wagon.carry.reset();
    }
    // 3. A crate window open on it is closed on its client, as the wagon's removal closes it: there is nothing to open any more.
    for (auto& [client_key, cs] : sink_.connections()) {
        auto& window = cs.caravan_views.cargo.window;
        if (!window || *window != actor) continue;
        window.reset();
        if (!cargo_.tell_closed(cs, client_key)) spdlog::warn("[Caravan] the close of the crate window of the wagon actor={:#x} could not be sent to {}", actor, client_key);
    }
    // 4. What it is from now on: dead, Health 0, Attack Count 1 in every open that is made of it (`open`), and the quest as it was, which the death tick names for a view that is told late.
    wagon.dead = true;
    wagon.params.dead = true;
    wagon.params.stats.health = 0;
    wagon.params.attack_count = CaravanDeathCodec::kAttackCountAtDeath;
    wagon.dying_quest = wagon.params.quest;
    const auto state = damage_.of_wagon(key);
    wagon.second_block_at = (state ? state->died_at : TimePoint{}) + std::chrono::milliseconds(kSecondBlockMs);
    spdlog::info("[Caravan] the wagon actor={:#x} ({}'s) is destroyed: the death tick (Health 0, bIsDead, the inputs Busy, Attack Count 1) goes to every view that has it open, its second actor block {} ms after; its crates are laid on the ground "
                 "{:.2f} s from now", actor, wagon.params.owner_name, kSecondBlockMs, CaravanDamage::kCrateDelaySeconds);
    // 5. Every whole view is sent the death tick on its own key (`reconcile_boost`, through `refresh_road`, which also takes the road away from the wagon and so its effect from the open): a view whose open is going out is sent it when it is whole.
    refresh_road(wagon);
}

bool CaravanService::crates_down(const std::string& key, double clock_seconds) {
    Wagon* const found = wagon_by_key(key);
    if (!found) return true;   // the wagon is gone: nothing is waited for
    Wagon& wagon = *found;
    const uint64_t actor = wagon.params.actor.ObjectId;
    // The crates are laid from the wagon's copy of its store, so the copy must be the database's: a relic crate the delivery took with its COMMIT's reply lost (`relic_cargo_unresolved`), or a crate move whose outcome could not
    // be read (the character's vehicles held as not read, which the persistence keeps by the character and which a logout does not clear: `why_crates_unknown` asks by the owner's guid), leaves a copy that may hold a crate the
    // database no longer has, and laying it would put it on the ground and in the Reliquary, a backpack or a row at once. Not asked of the sink, and asked again, until a read of the database has made the copy known. Only for
    // the FIRST try: once the sink was asked, an unknown copy is the destruction's own doing (an unresolved destroy holds the vehicles as not read) and the retry is what settles it.
    if (!wagon.crates_asked) {
        if (const auto unknown = why_crates_unknown(wagon); !unknown.empty()) {
            // Nothing but a read opens a closed gate, and nothing else asks for one: a delivery's recovery runs only for a wagon marked `relic_cargo_unresolved`. A wreck whose gate is shut by a crate move is marked here, so
            // that `step_relic_deliveries` -- which runs after the damage in the same tick, for the owner online or not -- makes the recover-only read at once and refreshes the copy BEFORE any crate is laid; while the database
            // cannot be read, the read is made again every `kSaveRetrySeconds`, which is the wait.
            if (!wagon.relic_cargo_unresolved) {
                wagon.relic_cargo_unresolved = true;
                wagon.relic_delivery_retry = {};
            }
            spdlog::warn("[Caravan] the crates of the wagon actor={:#x} (vehicle {}) are not down yet: its crate store is not known ({}); none is laid, the database is read again for it, asked again in {:.0f} s", actor, wagon.vehicle.guid,
                         unknown, CaravanDamage::kRetrySeconds);
            return false;
        }
        wagon.crates_asked = true;
    }
    // The crates first, in ONE transaction with the row's destruction (ICaravanSink::drop_wagon_cargo; the owner may be offline: the owner is named by its guid): the failure tick is sent only for a death that is decided.
    const auto result = sink_.drop_wagon_cargo(wagon.params.owner_guid, wagon.params.owner_name, wagon.vehicle.guid, wagon.vehicle.crates, {wagon.params.x_cm, wagon.params.y_cm, wagon.params.z_cm}, wagon.params.yaw_deg);
    using End = WagonCargoDrop::End;
    if (result.end == End::Done) {
        // The commit happened: the row is Destroyed and the crates are the ground's. `row_gone` only now: a `clear` before this found the row Active and deleted it.
        wagon.vehicle.state = StabledVehicle::kDestroyed;
        wagon.vehicle.crates = empty_crate_store(wagon.vehicle.template_id);
        wagon.row_gone = true;
        spdlog::info("[Caravan] the wagon actor={:#x} (vehicle {}) is destroyed in the database: {} crate(s) laid on the ground{}", actor, wagon.vehicle.guid, result.laid + result.kept,
                     result.kept ? fmt::format(" ({} of them by an earlier try)", result.kept) : std::string());
    } else if (result.end == End::Refused && result.transaction_ran) {
        // The database's definite no (the row is not Active, not the character's): the crates stay in their row, which stays Active -- the wagon is a wreck for this session and a restart stands it again. No try will change it.
        spdlog::warn("[Caravan] the wagon actor={:#x} (vehicle {}) could not be destroyed in the database: {}; its crates stay in its row, and the failure goes on", actor, wagon.vehicle.guid, result.why);
    } else {
        // An unknown commit, a rollback by the server (a deadlock, a full disk), or a crate that could not be laid: nothing is decided. CaravanDamage asks again `kRetrySeconds` later, the wagon still dead. Only the
        // store's own no, above, ends a death with the row left Active.
        spdlog::warn("[Caravan] the crates of the wagon actor={:#x} (vehicle {}) are not down yet: {}; asked again in {:.0f} s", actor, wagon.vehicle.guid, result.why, CaravanDamage::kRetrySeconds);
        return false;
    }
    // The failure tick. The event ends Failed HERE and not at the kill (docs/caravans-kill.md section 7): the members' toast, the quest row's delete, and the alignments off (CaravanEvent::finish). Then every view is sent the
    // wagon's quest row deleted and FadeStart (`reconcile_death`).
    wagon.failed = true;
    wagon.failed_clock = clock_seconds;
    end_event(wagon, EventOutcome::Failed);
    sync_boost(wagon);
    return true;
}

void CaravanService::combat_ended(const std::string& key) {
    Wagon* const wagon = wagon_by_key(key);
    if (!wagon) return;
    wagon->in_combat = false;
    sync_boost(*wagon);
}

void CaravanService::closed(const std::string& key) {
    const auto actor = actor_of_key(key);
    if (!actor) return;
    const auto found = wagons_.find(*actor);
    if (found == wagons_.end()) return;
    retire(found, Retirement::Destroyed);
}

void CaravanService::step_damage(::ClientTable& clients, TimePoint now) {
    // CaravanDamage works its own clock: the failure tick, the restore and the close, calling back into the handlers above. A wagon it closes is gone from `wagons_` when this returns.
    damage_.step(now, sink_.world_seconds());
    // The second actor block of the death tick, ~30 ms after it, to every view that was sent the tick and holds the wagon whole (L pkt321, A pkt432): a view told late is owed it too, and gets it with the next call.
    for (auto& [actor, wagon] : wagons_) {
        if (!wagon.dead || now < wagon.second_block_at) continue;
        for (auto& [key, cs] : clients) {
            const auto found = cs.caravan_views.views.find(actor);
            if (found == cs.caravan_views.views.end() || !found->second.delivery.opened || !found->second.second_owed) continue;
            if (sink_.wagon_blocks(cs, key, found->second.channel, CaravanDeathCodec::second_actor_block()))
                found->second.second_owed = false;
            else
                spdlog::warn("[Caravan] the second actor block of the dead wagon actor={:#x} could not be sent to {}: asked again", actor, key);
        }
    }
}

void CaravanService::reconcile_death(ClientState& cs, const std::string& client_key, const Wagon& wagon, CaravanViews::View& view) {
    if (!view.delivery.opened || !wagon.dead) return;
    const FIntrepidNetworkGUID& id = wagon.params.actor;
    if (!view.dead_shown) {
        // The death tick, ONE bunch (CaravanDeathCodec::death_tick): Health 0 on the key after the one this view holds, the road effect's removal on the effects chain's next key when this view holds one, the inputs Busy and the
        // wagon's quest row with Attack Count 1 when this view holds the row. The IC FastMaps and the attacker's own QuestConsumer change are not sent (docs/caravans-kill.md section 8).
        CaravanDeath death;
        death.actor = id;
        death.owner_guid = wagon.params.owner_guid;
        death.stats_array_key = view.stats_key + 1;
        death.stats_base_key = view.stats_key;
        if (view.road_effect_shown != 0) death.road_effect = CaravanEffectRemoval{view.effects_key + 1, view.effects_key};
        if (wagon.dying_quest) death.quest = *wagon.dying_quest;
        death.quest_keys = EventRowKeys{3, 2, 1};   // docs/caravans-kill.md 4.2: the wagon's QC field 4, key 3 against base 2, ReplicationID 1
        death.quest_held = view.quest_held && wagon.dying_quest.has_value();
        if (!sink_.wagon_blocks(cs, client_key, view.channel, CaravanDeathCodec::death_tick(death))) {
            spdlog::warn("[Caravan] the death tick of the wagon actor={:#x} could not be sent to {}: asked again", id.ObjectId, client_key);
            return;
        }
        view.stats_key = death.stats_array_key;
        view.health_shown = 0;
        if (death.road_effect) {
            view.effects_key = death.road_effect->array_key;
            view.road_effect_shown = 0;
        }
        view.dead_shown = true;
        view.second_owed = true;
    }
    if (wagon.failed && !view.failed_shown) {
        // The failure tick: the wagon's quest row deleted -- when this view holds it -- and FadeStart, the world clock of the tick + 597.0 s. Keys: docs/caravans-kill.md 4.3 (cache 3 against 1, variables 6 against 3, both row 1).
        BunchWriter blocks;
        if (view.quest_held) append(blocks, CaravanDeathCodec::quest_deleted(id, EventRowKeys{3, 1, 1}, EventRowKeys{6, 3, 1}));
        append(blocks, CaravanDeathCodec::fade_start(id, wagon.failed_clock));
        if (!sink_.wagon_blocks(cs, client_key, view.channel, blocks)) {
            spdlog::warn("[Caravan] the failure tick of the wagon actor={:#x} could not be sent to {}: asked again", id.ObjectId, client_key);
            return;
        }
        view.quest_held = false;
        view.event_offer_refresh_owed = false;
        view.event_offer_checkpoint = 0;
        view.failed_shown = true;
    }
}

// ---- the Unstuck (docs/caravans.md M7.7b "as built"; the ability's rules and what its driver is sent are CaravanUnstuck's, the wire CaravanUnstuckCodec's) ----

void CaravanService::start_unstuck(ClientState& cs, const std::string& client_key, uint32_t channel, Wagon& wagon, const std::string& who, bool in_combat,
                                   int32_t client_instance_id, TimePoint now) {
    const FIntrepidNetworkGUID id = wagon.params.actor;
    const VehicleMode mode = wagon.conversion ? VehicleMode::Construction : wagon.mode;
    if (const auto refusal = CaravanUnstuck::why_not(wagon.unstuck, mode, in_combat, now); !refusal.empty()) {
        spdlog::info("[Caravan] {}'s Caravan_Unstuck on the wagon actor={:#x} is refused: {}; nothing is sent", who, id.ObjectId, refusal);
        return;
    }
    unstuck_.begin(cs, client_key, channel, id, wagon.unstuck, client_instance_id, now, who);
}

bool CaravanService::branch_verified(const std::string& client_key, uint32_t channel, uint64_t component, TimePoint now) {
    Wagon* wagon = driven_by(client_key);
    if (!wagon || wagon->ride->channel != channel) return false;
    const FIntrepidNetworkGUID id = wagon->params.actor;
    if (component != id.ObjectId + CaravanOpenCodec::kAbilityOffset) return false;
    const auto player = sink_.player(client_key);
    CaravanUnstuck::note_branch(wagon->unstuck, player ? player->name : client_key, id.ObjectId, now);
    return true;
}

bool CaravanService::cancel_preview(ClientState& cs, const std::string& client_key) {
    Wagon* wagon = driven_by(client_key);
    if (!wagon) return false;
    const FIntrepidNetworkGUID id = wagon->params.actor;
    const auto player = sink_.player(client_key);
    const std::string who = player ? player->name : client_key;
    if (wagon->unstuck.use) {
        const bool was_previewing = wagon->unstuck.previewing();
        const BunchWriter over = unstuck_.end(id, wagon->unstuck, "the player cancelled it");
        if (was_previewing && !sink_.controller_rpc(cs, client_key, DeployableCodec::kClientCleanUpClientDeployPreview,
                                                    CaravanConversionCodec::clean_up_preview()))
            spdlog::warn("[Caravan] {}'s Unstuck preview could not be put away", who);
        if (over.bit_pos() && !sink_.wagon_blocks(cs, client_key, wagon->ride->channel, over))
            spdlog::warn("[Caravan] The end of {}'s cancelled Caravan_Unstuck could not be sent", who);
        return true;
    }
    if (wagon->preview) {
        wagon->preview.reset();
        if (!sink_.controller_rpc(cs, client_key, DeployableCodec::kClientCleanUpClientDeployPreview,
                                  CaravanConversionCodec::clean_up_preview()))
            spdlog::warn("[Caravan] {}'s conversion preview could not be put away", who);
        spdlog::info("[Caravan] {} cancels the conversion preview for the wagon actor={:#x}", who, id.ObjectId);
        return true;
    }
    return false;
}

bool CaravanService::ability_ended(ClientState& cs, const std::string& client_key, uint32_t channel, uint64_t component) {
    Wagon* wagon = driven_by(client_key);
    if (!wagon || wagon->ride->channel != channel) return false;
    const FIntrepidNetworkGUID id = wagon->params.actor;
    if (component != id.ObjectId + CaravanOpenCodec::kAbilityOffset) return false;
    if (wagon->unstuck.use) (void)cancel_preview(cs, client_key);
    return true;
}

bool CaravanService::unstuck_placed(ClientState& cs, const std::string& client_key, const std::optional<DeployStateChange>& placement, TimePoint now) {
    Wagon* wagon = driven_by(client_key);
    if (!wagon) return false;   // not a wagon's placement: the deployables of items are logged as not built, as they always were
    const auto player = sink_.player(client_key);
    const std::string who = player ? player->name : client_key;
    const FIntrepidNetworkGUID id = wagon->params.actor;
    const auto from = wagon->ride->drive.location();
    const auto verdict = CaravanUnstuck::judge(placement, wagon->unstuck, from);
    if (!verdict.refusal.empty()) {
        spdlog::info("[Caravan] {}'s placement of the Unstuck for the wagon actor={:#x} is refused: {}; nothing moves", who, id.ObjectId, verdict.refusal);
        return true;
    }

    // Placed. The driver is got off beside the OLD place -- the ride's own teardown, which puts the preview away first and ends the use -- with the wagon's blocks of the
    // relocation in place of its hand-back: at the placed X and Y, a little above the floor named, falling. Every other connection that has the wagon open is told it
    // falls; the landing follows 64 ms later (`step_unstucks`), as retail's does.
    const auto& floor = verdict.floor;
    const double yaw = verdict.yaw_deg;
    const double old_yaw = wagon->ride->drive.yaw_deg();
    const float clock = static_cast<float>(sink_.world_seconds());
    BunchWriter blocks;
    append(blocks, CaravanUnstuckCodec::relocated(floor, yaw, clock, true));
    append(blocks, CaravanRideCodec::rider_ptr(id, MountLinkCodec::Reference{}));
    append(blocks, CaravanRideCodec::ride_input_reopened(id, wagon->params.owner_guid));
    end_ride(*wagon, &cs, "its wagon is moved by the Unstuck", &blocks);
    tell_views(sink_.connections(), id.ObjectId, CaravanUnstuckCodec::relocated(floor, yaw, clock, false), client_key);

    // The wagon is where it lands, for everyone it is shown to from now on: its open is built from these.
    const auto rest = CaravanUnstuckCodec::resting_at(floor);
    wagon->params.x_cm = rest[0];
    wagon->params.y_cm = rest[1];
    wagon->params.z_cm = rest[2];
    wagon->params.yaw_deg = yaw;
    wagon->params.server_time = clock;
    body_follows(*wagon);
    wagon->unstuck.landing = UnstuckState::Landing{now + std::chrono::milliseconds(CaravanUnstuckCodec::kLandingDelayMs), floor, yaw};
    refresh_road(*wagon);
    // The Unstuck's placement is a settled change: where the wagon lands is saved (the ride's own teardown above saved the place it left).
    persist(*wagon);
    spdlog::info("[Caravan] {} placed the Unstuck: the wagon actor={:#x} moves from ({:.0f}, {:.0f}, {:.0f}) facing {:.1f} deg to the floor at ({:.0f}, {:.0f}, {:.0f}), "
                 "{:.0f} cm across the ground from where it stood, facing {:.1f} deg -- it is put down {:.2f} cm above that floor falling at {:.0f} cm/s and rests {:.2f} cm "
                 "above it {} ms later, at ({:.0f}, {:.0f}, {:.0f}); the driver is put on foot beside the old place (the placement says: deployable type {}, "
                 "PlacementCylinderRadius {} x {}, ConstructTimeSeconds {}, LifespanSeconds {}, DeployedTransform at ({:.0f}, {:.0f}, {:.0f}))",
                 who, id.ObjectId, from[0], from[1], from[2], old_yaw, floor[0], floor[1], floor[2], verdict.apart_cm, yaw, CaravanUnstuckCodec::kRelocationRiseCm,
                 -CaravanUnstuckCodec::kFallVelocityCmS[2], CaravanUnstuckCodec::kRestHeightCm, CaravanUnstuckCodec::kLandingDelayMs, rest[0], rest[1], rest[2],
                 static_cast<int>(placement->type), placement->placement_radius_cm, placement->placement_height_cm, placement->construct_seconds,
                 placement->lifespan_seconds, placement->deployed.translation[0], placement->deployed.translation[1], placement->deployed.translation[2]);
    return true;
}

void CaravanService::step_unstucks(::ClientTable& clients, TimePoint now) {
    for (auto& [actor, wagon] : wagons_) {
        UnstuckState& unstuck = wagon.unstuck;
        if (unstuck.casting() && now >= unstuck.use->cast_ends) {
            ClientState* driver = wagon.ride ? sink_.connection(wagon.ride->driver_key) : nullptr;
            if (!driver) {
                // Nobody to show the preview to: the ride's own cleanup is about to end the use, or already has.
                (void)unstuck_.end(wagon.params.actor, unstuck, "its driver is gone when the cast ends");
            } else {
                const auto& drive = wagon.ride->drive;
                unstuck_.finish(*driver, wagon.ride->driver_key, wagon.ride->channel, wagon.params.actor, unstuck, wagon.cooldown_key, drive.location(),
                                drive.yaw_deg(), now, wagon.ride->rider.name);
                if (const auto view = driver->caravan_views.views.find(actor); view != driver->caravan_views.views.end())
                    view->second.unstuck_cooldown_shown = true;
            }
        } else if (unstuck.previewing() && now >= unstuck.use->preview_lapses) {
            ClientState* driver = wagon.ride ? sink_.connection(wagon.ride->driver_key) : nullptr;
            unstuck_.lapse(driver, wagon.ride ? wagon.ride->driver_key : std::string(), wagon.ride ? wagon.ride->channel : 0, wagon.params.actor, unstuck,
                           wagon.ride ? wagon.ride->rider.name : std::string("its driver"));
        }
        if (unstuck.landing && now >= unstuck.landing->due) land_unstuck(clients, wagon);
    }
}

void CaravanService::reconcile_unstuck_cooldown(ClientState& cs, const std::string& client_key, Wagon& wagon,
                                                CaravanViews::View& view, bool viewer_is_owner, TimePoint now) {
    if (!viewer_is_owner) return;
    const auto ability = CaravanOpenCodec::component_at(wagon.params.actor, CaravanOpenCodec::kAbilityOffset);
    if (!view.unstuck_cooldown_shown && wagon.unstuck.cooling(now) &&
        wagon.unstuck.cooldown_ends > wagon.unstuck.cooldown_started) {
        AbilityCooldown cooldown;
        cooldown.ability_id = CaravanUnstuckCodec::kAbility;
        cooldown.seconds = CaravanUnstuckCodec::kCooldownSeconds;
        cooldown.started = wagon.unstuck.cooldown_started;
        cooldown.ends = wagon.unstuck.cooldown_ends;
        cooldown.charges = 0;
        if (!sink_.wagon_blocks(cs, client_key, view.channel,
                                CooldownCodec::cooldown_at(ability, wagon.cooldown_key + 1, CaravanUnstuckCodec::kCooldownItem, cooldown)))
            return;
        ++wagon.cooldown_key;
        view.unstuck_cooldown_shown = true;
    }
    for (size_t i = 0; i < wagon.utilities.size() && i < 32; ++i) {
        const auto& slot = wagon.utilities[i];
        if ((view.utility_cooldowns_shown & (1u << i)) != 0 || now >= slot.cd_until ||
            slot.cooldown_ends <= slot.cooldown_started || !slot.spec.ability_id)
            continue;
        AbilityCooldown cooldown;
        cooldown.ability_id = slot.spec.ability_id;
        cooldown.seconds = (std::max)(1.0f, slot.spec.cooldown_seconds);
        cooldown.started = slot.cooldown_started;
        cooldown.ends = slot.cooldown_ends;
        cooldown.charges = 0;
        if (!sink_.wagon_blocks(cs, client_key, view.channel,
                                CooldownCodec::cooldown_at(ability, wagon.cooldown_key + 1, slot.cooldown_item, cooldown)))
            return;
        ++wagon.cooldown_key;
        view.utility_cooldowns_shown |= (1u << i);
    }
}

void CaravanService::land_unstuck(::ClientTable& clients, Wagon& wagon) {
    const UnstuckState::Landing landing = *wagon.unstuck.landing;
    wagon.unstuck.landing.reset();
    const FIntrepidNetworkGUID id = wagon.params.actor;
    const auto rest = CaravanUnstuckCodec::resting_at(landing.floor);
    // Only a wagon that is where the relocation left it lands there: a teleport, a drive or a conversion since has put it elsewhere, and a block of the old place would
    // take it back.
    const bool unmoved = !wagon.ride && wagon.mode == VehicleMode::Ground && wagon.params.x_cm == rest[0] && wagon.params.y_cm == rest[1] &&
                         wagon.params.z_cm == rest[2];
    if (!unmoved) {
        spdlog::info("[Caravan] the landing of the wagon actor={:#x} is not sent: it has been moved, driven or converted since the Unstuck put it down", id.ObjectId);
        return;
    }
    const float clock = static_cast<float>(sink_.world_seconds());
    wagon.params.server_time = clock;
    // Close every whole view so Pass 2 reopens the wagon at the landed pose once ChClose is ACKed.
    // On CL439850, TrailerMesh (+0x1D88) is unattached in world space and OnRep_ReplicatedMovement never calls
    // ABaseTrailerVehicle::ResetTrailerAndAttachments (protocol-ref) / SnapTrailerBehindVehicle (protocol-ref), while
    // UAoCCaravanMovement::SmoothClientPosition stops once velocity reaches 0. That strands TrailerMesh (and its
    // MountingSocket, TrailerTargetCollision, and FloatingText nameplate) at the old spot, causing G (TryMounting
    // protocol-ref -> TryInteract protocol-ref -> IsInInteractionRange protocol-ref against CollisionCylinder) to leave
    // AutoWalk spinning forever without sending ServerInteract(zone 2). A fresh actor open runs PostInitializeComponents
    // (protocol-ref) + DisplayTrailerMeshesOnceInitialized (protocol-ref) -> ResetTrailerAndAttachments on every viewer.
    // An open still in flight (!delivery.opened) cannot be closed mid-delivery, so mark it reopen_owed for Pass 0 once whole.
    size_t closed_views = 0;
    for (auto& [client_key, cs] : clients) {
        const auto view = cs.caravan_views.views.find(id.ObjectId);
        if (view == cs.caravan_views.views.end()) continue;
        if (!view->second.delivery.opened) {
            view->second.reopen_owed = true;
            continue;
        }
        if (cs.caravan_views.cargo.window && *cs.caravan_views.cargo.window == id.ObjectId) {
            cs.caravan_views.cargo.window.reset();
            if (!cargo_.tell_closed(cs, client_key))
                spdlog::warn("[Caravan] the close of the crate window of the wagon actor={:#x} could not be sent to {}", id.ObjectId, client_key);
        }
        unseat_closing_view(cs, client_key, id.ObjectId, view->second);
        const bool closed = sink_.close_and_release(cs, client_key, view->second.channel, id.ObjectId);
        spdlog::info("[Caravan] close actor={:#x} ch={} to {} (reopened after Unstuck landing{})", id.ObjectId, view->second.channel, client_key,
                     closed ? "" : "; abandoned: the close could not be sent");
        cs.caravan_views.views.erase(view);
        ++closed_views;
    }
    // Reopened actors start with empty UAbilityComponent fast arrays (ArrayReplicationKey = -1), so reset the wagon's
    // fast-array counters here; `reconcile_unstuck_cooldown` re-sends the active cooldown onto the reopened owner view at key 1.
    wagon.unstuck.active_key = 0;
    wagon.unstuck.uses = 0;
    wagon.cooldown_key = 0;
    wagon.boost_cooldown.reset();
    spdlog::info("[Caravan] the wagon actor={:#x} has landed at ({:.0f}, {:.0f}, {:.0f}) facing {:.1f} deg: at rest, movement mode {}; reopened {} view(s)",
                 id.ObjectId, rest[0], rest[1], rest[2], landing.yaw_deg, static_cast<int>(CaravanUnstuckCodec::kMovementModeWalking), closed_views);
}

CaravanService::UnstuckReset CaravanService::reset_unstuck(const std::string& owner_key, TimePoint now) {
    UnstuckReset out;
    const auto who = sink_.player(owner_key);
    for (auto& [actor, wagon] : wagons_) {
        if (!owned_by(wagon, owner_key, who)) continue;
        ++out.wagons;
        if (!wagon.unstuck.cooling(now)) continue;
        ++out.cooling;
        wagon.unstuck.ready_at = TimePoint{};
        wagon.unstuck.cooldown_started = 0;
        wagon.unstuck.cooldown_ends = 0;
        // The client's own entry goes too, from every connection that has the wagon open, plays its owner, and holds the item.
        std::vector<std::pair<std::string, ClientState*>> targets;
        for (auto& [key, cs] : sink_.connections()) {
            const auto view = cs.caravan_views.views.find(actor);
            if (view == cs.caravan_views.views.end() || !view->second.delivery.opened || !view->second.unstuck_cooldown_shown) continue;
            const auto player = sink_.player(key);
            if (!player || player->guid != wagon.params.owner_guid) continue;
            targets.emplace_back(key, &cs);
        }
        size_t told = 0;
        if (!targets.empty()) {
            const BunchWriter removal =
                CaravanUnstuckCodec::cooldown_removed(wagon.params.actor, ++wagon.cooldown_key, CaravanUnstuckCodec::kCooldownItem);
            for (const auto& [key, cs] : targets) {
                auto& view = cs->caravan_views.views.at(actor);
                if (sink_.wagon_blocks(*cs, key, view.channel, removal)) {
                    view.unstuck_cooldown_shown = false;
                    ++told;
                }
            }
        }
        spdlog::info("[Caravan] the Unstuck's cooldown of the wagon actor={:#x} is cleared by a GM reset; its entry (item {}, key {}) is removed from {} connection(s)",
                     actor, CaravanUnstuckCodec::kCooldownItem, wagon.cooldown_key, told);
    }
    return out;
}

// ---- the crate store (docs/caravans.md M7.3 "as built"; docs/caravans-rpcs.md 3.4) ----------------------------------------------------------

bool CaravanService::owned_by(const Wagon& wagon, const std::string& owner_key, const std::optional<CaravanPlayer>& who) const {
    // The owner by the character it plays, so a character that logged in again on another port still finds its own wagons; by the connection that
    // spawned them when it plays none any more. A connection that plays a character is told by the CHARACTER alone: the key is a UDP address, and another
    // character may play on the one that spawned a wagon after its first character left, while the wagon still stands (the first review of the caravans, CR1:
    // `!caravan tp`, `clear`, `crates` and `unstuck-reset` found, moved and took down another character's wagons through the reused key).
    if (who) return who->guid == wagon.params.owner_guid;
    return wagon.owner_key == owner_key;
}

std::string CaravanService::why_not_cargo(const ClientState& cs, const Wagon& wagon, const std::optional<CaravanPlayer>& player) const {
    if (!player) return "its connection plays no character in the world";
    if (player->guid != wagon.params.owner_guid) return "the wagon is " + wagon.params.owner_name + "'s";
    if (player->dead) return "it is dead";
    if (wagon.dead) return "the wagon is destroyed";
    if (wagon.logout_unresolved) return "the caravan's logout outcome is not known yet";
    if (wagon.relic_cargo_unresolved) return "the caravan's relic cargo outcome is not known yet";
    if (wagon.ride) return "the wagon is ridden, by " + wagon.ride->rider.name;
    const auto view = cs.caravan_views.views.find(wagon.params.actor.ObjectId);
    if (view == cs.caravan_views.views.end() || !view->second.delivery.opened) return "the wagon is not open on its connection";
    return why_out_of_reach(cs, wagon);
}

std::string CaravanService::why_out_of_reach(const ClientState& cs, const Wagon& wagon) {
    if (!cs.position_current) return std::string();
    // On the ground plane, as the views' range (step_views) and `!caravan status` measure a wagon: the wagon's z is its pivot, not where a player
    // stands beside it.
    const auto& at = *cs.position_current;
    const double distance = std::hypot(wagon.params.x_cm - at[0], wagon.params.y_cm - at[1]);
    if (distance <= kCargoReachCm) return std::string();
    return fmt::format("it stands {:.0f} cm from the wagon, past its {:.0f} ({:.0f} radius + {:.0f} tolerance, ICD_CaravanVehicle)", distance, kCargoReachCm,
                       kCargoInteractRadiusCm, kCargoInteractToleranceCm);
}

namespace {
// The two reasons a wagon's copy of its crate store is not known, said once for every road that asks (`why_store_unknown`, `why_crates_unknown`) so that the log words and the tests that pin them stay one.
constexpr const char* kRelicOutcomeUnknown = "the caravan's relic cargo outcome is not known yet";
constexpr const char* kVehiclesNotRead = "the character's stored vehicles are not read (a crate move ended in an outcome the database could not be read to settle), so the wagon's crate store is not known until its next login";
}  // namespace

std::string CaravanService::why_store_unknown(const std::string& client_key) const {
    const auto player = sink_.player(client_key);
    for (const auto& [actor, wagon] : wagons_)
        if (wagon.logout_unresolved && owned_by(wagon, client_key, player))
            return "the caravan's logout outcome is not known yet";
    for (const auto& [actor, wagon] : wagons_)
        if (wagon.relic_cargo_unresolved && owned_by(wagon, client_key, player))
            return kRelicOutcomeUnknown;
    if (sink_.vehicles_known(client_key)) return std::string();
    return kVehiclesNotRead;
}

std::string CaravanService::why_crates_unknown(const Wagon& wagon) const {
    if (wagon.logout_unresolved) return "the caravan's logout outcome is not known yet";
    if (wagon.relic_cargo_unresolved) return kRelicOutcomeUnknown;
    // By the CHARACTER's guid and not through a connection: the gate of the character's vehicles is the persistence's, kept by the character, and it stays shut when the owner logs out. An owner who is offline is asked
    // the same as one who plays (a sink with a database answers for a character it has not read at all in this process that its vehicles are not held as not read: the wagon's copy was read with the rows).
    return sink_.vehicles_known_of(wagon.params.owner_guid) ? std::string() : std::string(kVehiclesNotRead);
}

CaravanService::Wagon* CaravanService::wagon_of_container(const FIntrepidNetworkGUID& storage) {
    if (storage.ObjectId < CaravanCargoCodec::kContainerOffset) return nullptr;
    const auto found = wagons_.find(storage.ObjectId - CaravanCargoCodec::kContainerOffset);
    if (found == wagons_.end()) return nullptr;
    const auto container = CaravanCargoCodec::container_guid(found->second.params.actor);
    if (container.ObjectId != storage.ObjectId || container.ServerId != storage.ServerId || container.Randomizer != storage.Randomizer) return nullptr;
    return &found->second;
}

bool CaravanService::storage_event(ClientState& cs, const std::string& client_key, const ItemStorageEventWire& event) {
    using Status = ItemStorageEventCodec::Status;
    // The wagon whose container the event names, by any of its ends: a source that is one, or one of its targets. Only the wagon's own container makes the
    // event this component's; every other event is the player's own storage's, which this leaves as it finds it.
    std::vector<Wagon*> named;
    const auto consider = [&](const FIntrepidNetworkGUID& storage) {
        Wagon* wagon = wagon_of_container(storage);
        if (wagon && std::find(named.begin(), named.end(), wagon) == named.end()) named.push_back(wagon);
    };
    consider(event.source.storage);
    for (const auto& target : event.targets) consider(target.storage);
    if (named.empty()) return false;

    if (named.size() > 1) {
        cargo_.refuse(cs, client_key, event, Status::InvalidContainer, "it names the stores of two wagons");
        return true;
    }
    Wagon& wagon = *named.front();
    const uint64_t actor = wagon.params.actor.ObjectId;
    const auto player = sink_.player(client_key);
    // Each refusal is answered with the request echoed under its status and a line in the log (CaravanCargo::refuse), as the player's own storage
    // answers a request it refuses.
    if (!player) {
        cargo_.refuse(cs, client_key, event, Status::InvalidContainer, "its connection plays no character in the world");
        return true;
    }
    if (player->guid != wagon.params.owner_guid) {
        cargo_.refuse(cs, client_key, event, Status::AccessDenied, fmt::format("the wagon actor={:#x} is {}'s", actor, wagon.params.owner_name));
        return true;
    }
    if (player->dead) {
        cargo_.refuse(cs, client_key, event, Status::Failed, "the character is dead");
        return true;
    }
    // A destroyed wagon's crates are the ground's (or, when the database refused, its row's): nothing moves in or out of its store.
    if (wagon.dead) {
        cargo_.refuse(cs, client_key, event, Status::Failed, "the wagon is destroyed");
        return true;
    }
    // A move is computed from the wagon's copy of its store: refused while that copy is not known to be the database's (the reviewer review CR4b, finding A). The persistence refuses the write as well; this refuses it before a
    // transaction is asked for, with the reason.
    if (const auto unknown = why_store_unknown(client_key); !unknown.empty()) {
        cargo_.refuse(cs, client_key, event, Status::Failed, unknown);
        return true;
    }
    // A container is the window's: a client that was never opened this wagon's window, or closed it, or got on the wagon since, has no business there.
    const auto& window = cs.caravan_views.cargo.window;
    if (!window || *window != actor) {
        cargo_.refuse(cs, client_key, event, Status::InvalidContainer,
                      fmt::format("no crate window of the wagon actor={:#x} is open on this connection", actor));
        return true;
    }
    // Each move is in reach as the F was: a player that walked off with the window open moves nothing from there. EItemStorageErrors has no distance
    // status and no capture shows retail refusing a far move, so it is answered AccessDenied, the status the player's own storage refuses another's
    // container with.
    if (const auto too_far = why_out_of_reach(cs, wagon); !too_far.empty()) {
        cargo_.refuse(cs, client_key, event, Status::AccessDenied, too_far);
        return true;
    }
    cargo_.move(cs, client_key, wagon.params, wagon.vehicle, event);
    return true;
}

bool CaravanService::storage_requested(ClientState& cs, const std::string& client_key, const FIntrepidNetworkGUID& storage) {
    Wagon* wagon = wagon_of_container(storage);
    if (!wagon) return false;
    const uint64_t actor = wagon->params.actor.ObjectId;
    const auto player = sink_.player(client_key);
    if (!player || player->guid != wagon->params.owner_guid) {
        spdlog::info("[Caravan] {} asks for the crate store of the wagon actor={:#x}, which is not its character's: nothing is sent", client_key, actor);
        return true;
    }
    if (wagon->dead) {
        spdlog::info("[Caravan] {} asks for the crate store of the wagon actor={:#x}, which is destroyed: nothing is sent", client_key, actor);
        return true;
    }
    if (const auto unknown = why_store_unknown(client_key); !unknown.empty()) {
        spdlog::info("[Caravan] {} asks for the crate store of the wagon actor={:#x}: {}; nothing is sent", client_key, actor, unknown);
        return true;
    }
    // Only a container this connection was told of: the client asks right after the OwnerInfo names it, and a request for one it was never sent is
    // not the client's.
    if (cs.caravan_views.cargo.containers.count(actor) == 0) {
        spdlog::info("[Caravan] {} asks for the crate store of the wagon actor={:#x}, whose container was never created on its pawn: nothing is sent",
                     client_key, actor);
        return true;
    }
    cargo_.send_storage(cs, client_key, wagon->params, wagon->vehicle.crates);
    return true;
}

bool CaravanService::close_cargo(ClientState& cs, const std::string& client_key) {
    auto& window = cs.caravan_views.cargo.window;
    if (!window) {
        // No crate window is open: the 438 may be the client closing the list of crates Collect Cargo sent for the wagon its connection drives.
        Wagon* wagon = driven_by(client_key);
        if (!wagon) return false;
        const auto player = sink_.player(client_key);
        return CaravanCollect::close_list(wagon->collect, player ? player->name : client_key, wagon->params.actor.ObjectId);
    }
    spdlog::info("[Caravan] {} closes the crate window of the wagon actor={:#x}", client_key, *window);
    window.reset();
    return true;
}

void CaravanService::take_down_cargo(uint64_t actor, const Wagon& wagon, Retirement how) {
    // A window open on the wagon is closed on the client, as retail closes it for a caravan that is deleted (RequestVehicleInventoryClose, L__Delete_Caravans
    // pkt260), and no connection holds the wagon's container as the active one any more. A wagon `clear` takes down leaves its container on the pawn it was created on (a GM's tool, which has
    // never built what follows); a wagon whose vehicle the Caravan Master's reset DELETED is told to every connection that holds its container as retail's delete tells the owner -- the 370
    // whether or not the window was open, OwnerInfo's active storage zeroed and the container destroyed (CaravanCargo::tell_deleted).
    for (auto& [client_key, cs] : sink_.connections()) {
        auto& cargo = cs.caravan_views.cargo;
        bool told_closed = false;
        if (cargo.window && *cargo.window == actor) {
            cargo.window.reset();
            told_closed = true;
            if (!cargo_.tell_closed(cs, client_key))
                spdlog::warn("[Caravan] the close of the crate window of the wagon actor={:#x} could not be sent to {}", actor, client_key);
        }
        // A destroyed wagon's wreck being over is told as the reset's delete tells it (INFERRED: no capture shows a destroyed wagon's owner): its container is gone from the pawn, and OwnerInfo no longer names it.
        if ((how == Retirement::Deleted || how == Retirement::Destroyed) && cargo.containers.count(actor))
            cargo_.tell_deleted(cs, client_key, wagon.params, told_closed, cargo.active && *cargo.active == actor);
        cargo.containers.erase(actor);
        if (cargo.active && *cargo.active == actor) cargo.active.reset();
    }
    // The crates go with the wagon, which says so: they are the one thing a GM's `!caravan clear` takes that is a player's own. Not a turn-in's: its crates are rows of a vehicle that is in the stable (and so are those of a wagon `clear`
    // finds fading after its turn-in: its row is not deleted).
    // Nor a destroyed wagon's: its crates were laid on the ground by the commit that destroyed its row, or stayed in a row that is still Active.
    if (how == Retirement::TurnedIn || how == Retirement::LoggedOut || how == Retirement::Destroyed || (how == Retirement::Cleared && wagon.row_gone) || wagon.vehicle.crates.held() == 0) return;
    std::string lost;
    for (size_t slot = 0; slot < wagon.vehicle.crates.slots.size(); ++slot)
        if (wagon.vehicle.crates.slots[slot]) lost += fmt::format("{}slot {}: {}", lost.empty() ? "" : "; ", slot, CaravanCargo::label(*wagon.vehicle.crates.slots[slot]));
    spdlog::warn("[Caravan] the wagon actor={:#x} is taken down with {} crate(s) in its store, which go with it ({})", actor, wagon.vehicle.crates.held(), lost);
}

bool CaravanService::fetch_deployed_vehicles(ClientState& cs, const std::string& client_key) {
    const auto player = sink_.player(client_key);
    const std::string who = player ? player->name : client_key;
    // The active wagons of the character this connection plays, by the character -- the rule of `owned_by` -- and in the order they stand (the map's, their actors' ids): the
    // character is what owns a wagon, and a connection that plays none has none. A raft and a wagon under construction are the same vehicle and are listed alike.
    std::vector<StabledVehicle> active;
    if (player)
        for (const auto& [actor, wagon] : wagons_)
            if (player->guid == wagon.params.owner_guid && !wagon.turn_in.retiring && !wagon.dead) active.push_back(wagon.vehicle);   // a wagon that is fading after its turn-in is no active vehicle: it is in the stable; nor is a destroyed one
    // The one writer of every 235, with bHasActive set while there is a vehicle to say it of; no wagon is the Caravan Master's empty list, its two bits (CaravanMaster::no_vehicles).
    BunchWriter list;
    try {
        list = CaravanMaster::vehicle_list(active, !active.empty());
    } catch (const std::exception& error) {
        spdlog::warn("[Caravan] the active wagons of {} cannot be written as a list: {}; the empty list is sent", who, error.what());
        active.clear();
        list = CaravanMaster::no_vehicles();
    }
    if (!sink_.controller_rpc(cs, client_key, StabledVehicleCodec::kClientReceiveStabledVehiclesFromFetch, list)) {
        spdlog::warn("[Caravan] the list of the active wagons (235) could not be sent to {}", who);
        return true;
    }
    if (active.empty())
        spdlog::info("[Caravan] {} asks for its deployed vehicles (507): it has no active wagon; the empty list (235, {} bits) is sent", who, list.bit_pos());
    else
        spdlog::info("[Caravan] {} asks for its deployed vehicles (507): {} active wagon{}; the list (235, {} bits) is sent", who, active.size(), active.size() == 1 ? "" : "s",
                     list.bit_pos());
    return true;
}

std::vector<CaravanService::Crates> CaravanService::crates_of(const std::string& owner_key) const {
    const auto who = sink_.player(owner_key);
    std::vector<Crates> out;
    for (const auto& [actor, wagon] : wagons_)
        if (owned_by(wagon, owner_key, who)) out.push_back({actor, wagon.mode, wagon.vehicle.crates});
    return out;
}

std::vector<std::string> CaravanService::status_lines(const ClientState& cs, const std::string& client_key) const {
    const auto who = sink_.player(client_key);
    // Where the client's pawn is and which way it faces, as the server last had it from the client's moves: the line the game aims F and G along starts there (docs/caravans-master.md A.11).
    std::optional<CharacterPosition> from = cs.position_current;
    if (!from) from = cs.position_last_saved;
    constexpr double kDegrees = 180.0 / std::numbers::pi;
    // How far under the player's own height a wagon is said to be perhaps under the floor (A.12: answered at 44 cm lower, dead at 127 cm lower; the limit between them is not known).
    constexpr double kLowWagonCm = 100.0;
    const double facing = cs.facing_deg / kDegrees;
    std::vector<std::string> lines;
    for (const auto& [actor, wagon] : wagons_) {
        if (!owned_by(wagon, client_key, who)) continue;
        const auto& at = wagon.params;
        std::string line = fmt::format("Wagon actor={:#x} (vehicle {}) stands at ({:.0f}, {:.0f}, {:.0f}) facing {:.0f} deg", actor, wagon.vehicle.guid.substr(0, 8), at.x_cm, at.y_cm, at.z_cm, at.yaw_deg);
        if (from) {
            const double dx = at.x_cm - (*from)[0], dy = at.y_cm - (*from)[1], dz = at.z_cm - (*from)[2];
            // Along the player's facing and across it, in the game's axes: a yaw grows to the right, so the right-hand side of (cos, sin) is (-sin, cos).
            const double ahead = dx * std::cos(facing) + dy * std::sin(facing);
            const double aside = -dx * std::sin(facing) + dy * std::cos(facing);
            line += fmt::format("; {:.0f} cm from you ({:.0f} cm {}), {:.0f} cm {} your facing and {:.0f} cm to the {} of its line ({:.0f} deg {} of it)", std::hypot(dx, dy), std::fabs(dz), dz >= 0 ? "higher" : "lower",
                                std::fabs(ahead), ahead >= 0 ? "ahead of" : "behind", std::fabs(aside), aside >= 0 ? "right" : "left", std::fabs(std::atan2(aside, ahead) * kDegrees),
                                aside >= 0 ? "right" : "left");
            // The sweep that aims F and G passes over a wagon that stands low enough under the floor around it (docs/caravans-master.md A.12): one 44 cm lower than its player answered, one 127 cm lower
            // did not. The limit lies between the two, so this says "may" and a GM puts the wagon at its own height again.
            if (-dz >= kLowWagonCm)
                line += fmt::format("; MAY BE UNDER THE FLOOR: {:.0f} cm lower than you, and F and G pass over a wagon that low (one 44 cm lower answered, one 127 cm lower did not): `!caravan tp` puts it at your height", -dz);
        }
        const auto view = cs.caravan_views.views.find(actor);
        if (view == cs.caravan_views.views.end())
            line += "; NOT open on your client";
        else if (!view->second.delivery.opened)
            line += fmt::format("; its open is still going out to your client (channel {})", view->second.channel);
        else
            line += fmt::format("; open on your client (channel {})", view->second.channel);
        // What it is doing: every state that holds, a driver still seated on a wagon that is being turned in included.
        std::string doing;
        const auto add = [&doing](const std::string& what) { doing += (doing.empty() ? "" : ", ") + what; };
        if (wagon.ride) add("driven by " + wagon.ride->rider.name);
        if (wagon.dead) add(wagon.failed ? "a wreck" : "destroyed");
        if (wagon.conversion) add("under construction");
        if (wagon.turn_in.active()) add("being turned in");
        line += "; " + (doing.empty() ? std::string("idle") : doing);
        lines.push_back(std::move(line));
    }
    if (!lines.empty())
        lines.insert(lines.begin(), from ? fmt::format("You stand at ({:.0f}, {:.0f}, {:.0f}) facing {:.0f} deg (the yaw your client sent last: the game aims F and G along the way your CHARACTER faces, which follows "
                                                       "it while you walk straight at a wagon)", (*from)[0], (*from)[1], (*from)[2], cs.facing_deg)
                                         : std::string("The server does not know where you stand yet"));
    return lines;
}

std::vector<CaravanService::MissingVehicle> CaravanService::follow_vehicles(const std::array<uint32_t, 4>& owner, const std::vector<StabledVehicle>& vehicles) {
    std::vector<MissingVehicle> missing;
    for (auto& entry : wagons_) {
        const uint64_t actor = entry.first;
        Wagon& wagon = entry.second;
        // A destroyed wagon's row is the destruction's (Destroyed, its crates the ground's) or still Active with its crates (the database refused): a wreck whose death is decided (`failed`) follows neither. One whose crates are
        // not down yet follows the list for its COPY of the store alone -- the crates are laid from it (`crates_down`), and a copy that is unknown (`relic_cargo_unresolved`, the gate of the vehicles) is made known by the
        // read -- but a list that does not hold its row must not take it down early: a wreck is never `missing`.
        if (wagon.params.owner_guid != owner || wagon.failed) continue;
        const auto row = std::find_if(vehicles.begin(), vehicles.end(), [&wagon](const StabledVehicle& vehicle) { return vehicle.guid == wagon.vehicle.guid; });
        if (row == vehicles.end()) {
            if (!wagon.dead) missing.push_back({wagon.vehicle.guid, actor, wagon.params.owner_name, wagon.vehicle.crates.held()});
            continue;
        }
        wagon.relic_cargo_unresolved = false;
        wagon.relic_delivery_refused = false;
        wagon.relic_delivery_retry = {};
        if (row->crates == wagon.vehicle.crates) continue;
        spdlog::warn("[Caravan] the stored vehicles of {} were read and the crate store of the wagon actor={:#x} (vehicle {}) is not what the database holds: it held {} crate(s), the database holds {}; the wagon follows the database",
                     wagon.params.owner_name, actor, wagon.vehicle.guid, wagon.vehicle.crates.held(), row->crates.held());
        wagon.vehicle.crates = row->crates;
        wagon.relic_cargo_dirty = true;
    }
    return missing;
}

void CaravanService::vehicles_read(const std::array<uint32_t, 4>& owner, const std::vector<StabledVehicle>& vehicles) {
    // Every wagon is a stored vehicle -- its row is written before it stands -- so a wagon whose row the database no longer holds is a deleted one: a reset or a `!caravan clear` whose commit landed and whose outcome
    // could not be read (CharacterPersistence::reset_vehicles, which then left the wagon standing: the review of the caravans, 2026-10-05, C1), or another process's. It can save no place, take no crate ("not one of
    // the character's") and be turned in nowhere, and the database is the truth: it is taken down as the reset takes one down, once the loop that found it is over.
    for (const auto& gone : follow_vehicles(owner, vehicles)) {
        spdlog::warn("[Caravan] the stored vehicles of {} were read and the vehicle {} of the wagon actor={:#x} is not among them: its row is gone, and the wagon is taken down ({} crate(s) in its store)", gone.owner_name,
                     gone.vehicle_guid, gone.actor, gone.crates);
        take_down(gone.vehicle_guid, owner);
    }
}

// ---- Collect Cargo (docs/caravans.md M7.3 "Collect Cargo"; the rules and the wire are CaravanCollect's) ----------------------------------------------------------

CollectWagon CaravanService::collect_wagon(Wagon& wagon, const std::array<double, 3>& at, uint32_t channel) {
    return CollectWagon{wagon.params.actor, wagon.params.owner_guid, wagon.params.owner_name, at, channel, wagon.conversion.has_value(),
                        wagon.unstuck.casting() || wagon.unstuck.previewing(), wagon.vehicle, wagon.cooldown_key, wagon.collect, wagon.turn_in.active()};
}

bool CaravanService::collect_crate(const std::string& client_key, const std::array<uint32_t, 4>& crate_guid) {
    const auto player = sink_.player(client_key);
    Wagon* wagon = driven_by(client_key);
    if (!wagon) {
        const std::string guid = aoc::protocol::emit::GuidHex::format(crate_guid);
        spdlog::info("[Caravan] {} asks for the crate {} to be collected (990), and drives no wagon: nothing changes", player ? player->name : client_key, guid.empty() ? std::string("(none named)") : guid);
        return true;
    }
    // The pick computes the new store from the wagon's copy: not while that copy is not known to be the database's (the reviewer review CR4b, finding A).
    if (const auto unknown = why_store_unknown(client_key); !unknown.empty()) {
        spdlog::info("[Caravan] {} asks for the crate {} to be collected (990): {}; nothing changes", player ? player->name : client_key, aoc::protocol::emit::GuidHex::format(crate_guid), unknown);
        return true;
    }
    collect_.pick_up(client_key, wagon_driver(player), collect_wagon(*wagon, wagon->ride->drive.location(), wagon->ride->channel), crate_guid);
    return true;
}

bool CaravanService::create_container(const std::string& client_key, const FIntrepidNetworkGUID& container, const std::array<uint32_t, 4>& owner) {
    ClientState* cs = sink_.connection(client_key);
    return cs && cargo_.create_container(*cs, client_key, container, owner);
}

bool CaravanService::cargo_container_ready(const std::string& client_key, uint64_t actor) {
    const auto found = wagons_.find(actor);
    ClientState* cs = sink_.connection(client_key);
    if (found == wagons_.end() || !cs) return false;
    return cargo_.announce_container(*cs, client_key, found->second.params, found->second.vehicle.stabled_node);
}

// ---- Turn In (docs/caravans.md M7.6 "Turn In"; the rules and the owner's messages are CaravanTurnIn's, the wire CaravanTurnInCodec's) ---------------------------------------------------

namespace {

}  // namespace

TurnInWagon CaravanService::turn_in_wagon(Wagon& wagon, const std::array<double, 3>& at) {
    return TurnInWagon{wagon.params.actor, wagon.params.owner_guid, wagon.params.owner_name, at, wagon.conversion.has_value(), wagon.unstuck.casting() || wagon.unstuck.previewing(), wagon.vehicle, wagon.turn_in};
}

std::string CaravanService::owner_connection(const Wagon& wagon, const std::string& preferred) const {
    // By the character a connection plays (the rule of `owned_by`), never by the key it was spawned under.
    const auto plays = [&](const std::string& key) {
        if (key.empty() || !sink_.connection(key)) return false;
        const auto player = sink_.player(key);
        return player && player->guid == wagon.params.owner_guid;
    };
    if (plays(preferred)) return preferred;
    if (wagon.ride && plays(wagon.ride->driver_key)) return wagon.ride->driver_key;
    for (const auto& entry : sink_.connections())
        if (plays(entry.first)) return entry.first;
    return std::string();
}

void CaravanService::start_turn_in(ClientState& cs, const std::string& client_key, Wagon& initial_wagon, TimePoint now) {
    // Arrival and a manual stable button can land before the next world tick.
    // Complete eligible cargo delivery while the vehicle is still Active.
    const auto initial_actor = initial_wagon.params.actor.ObjectId;
    const auto owner = initial_wagon.params.owner_guid;
    const bool cargo_checked = step_relic_deliveries(sink_.connections(), now, owner);
    const auto live = wagons_.find(initial_actor);
    if (live == wagons_.end() || !live->second.ride || !cargo_checked) return;
    auto& wagon = live->second;
    if (wagon.relic_cargo_unresolved || wagon.relic_delivery_refused) {
        spdlog::warn("[Caravan] {} cannot turn in caravan {} while its relic delivery is unsettled",
                     client_key, wagon.vehicle.guid);
        return;
    }
    const auto player = sink_.player(client_key);
    const auto blocks = turn_in_.trigger(cs, client_key, wagon_driver(player), turn_in_wagon(wagon, wagon.ride->drive.location()), now);
    if (!blocks) return;
    // The wagon's blocks go to every connection that has it open, the driver's own included, after the toast (pkt46); a connection whose open is still going out is owed the state, which says the same.
    const uint64_t actor = wagon.params.actor.ObjectId;
    size_t told = 0;
    for (auto& [key, other] : sink_.connections()) {
        const auto view = other.caravan_views.views.find(actor);
        if (view != other.caravan_views.views.end() && view->second.delivery.opened) ++told;
    }
    tell_views(sink_.connections(), actor, *blocks, std::string());
    spdlog::info("[Caravan] bIsTurningIn (h137) and the interactable's four inputs, every one Busy, are sent to the {} connection(s) that have the wagon actor={:#x} open", told, actor);
}

void CaravanService::step_turn_ins(::ClientTable& clients, TimePoint now) {
    for (auto it = wagons_.begin(); it != wagons_.end();) {
        Wagon& wagon = it->second;
        if (wagon.turn_in.pending && wagon.turn_in.pending->unresolved) {
            // The database could not say what became of the turn-in's transaction (the reviewer review CR4b, finding D): the row is asked about again when it is time, and the turn-in is settled by what it says. A vehicle that is
            // not in the database any more takes the wagon with it, which deletes no row.
            if (now >= wagon.turn_in.pending->next_read && settle_turn_in(clients, wagon, now) == Settled::Gone) {
                it = retire(it, Retirement::Cleared);
                continue;
            }
        } else if (wagon.turn_in.pending && now >= wagon.turn_in.pending->due) {
            complete_turn_in(clients, wagon, now);
        }
        if (wagon.turn_in.retiring && now >= wagon.turn_in.retiring->close_at) {
            it = close_turn_in(it);
            continue;
        }
        ++it;
    }
}

void CaravanService::complete_turn_in(::ClientTable& clients, Wagon& wagon, TimePoint now) {
    const FIntrepidNetworkGUID id = wagon.params.actor;
    const uint64_t actor = id.ObjectId;
    const TurnInState::Pending pending = *wagon.turn_in.pending;
    // Where the wagon stands now: the driver's moves keep its place in the params (`drove`), and so do a teleport, an Unstuck and a conversion.
    const std::array<double, 3> at{wagon.params.x_cm, wagon.params.y_cm, wagon.params.z_cm};
    const std::string owner_key = owner_connection(wagon, pending.owner_key);

    // (a) THE DATABASE FIRST. A turn-in that is refused is abandoned: the wagon stays Active, untouched, and every view is told bIsTurningIn is over.
    const auto done = turn_in_.complete(turn_in_wagon(wagon, at), now);
    if (done.unresolved) {
        // Neither done nor abandoned (the reviewer review CR4b, finding D): the transaction may have committed and the database cannot say, so the vehicle's row may be Stabled -- abandoning would leave the player driving a
        // vehicle the database calls Stabled, which the Caravan Master then offers for Pack Crates or launch while its wagon stands. The wagon stays in its turn-in -- bIsTurningIn and the Busy inputs stand, the driver
        // rides on, nothing is sent -- and `settle_turn_in` asks the database about the row until it answers.
        TurnInState::Pending& waiting = *wagon.turn_in.pending;
        waiting.unresolved = true;
        waiting.node = done.node;
        waiting.node_name = done.node_name;
        waiting.next_read = now + seconds_of(CaravanTurnIn::kReadRetrySeconds);
        waiting.warned_at = now;   // `complete` has said so, loudly, just now
        return;
    }
    if (!done.done) {
        wagon.turn_in.pending.reset();
        const BunchWriter back = turn_in_.abandon(turn_in_wagon(wagon, at), owner_key, done.why);
        tell_views(clients, actor, back, std::string());
        return;
    }
    finish_turn_in(clients, wagon, done, now);
}

void CaravanService::finish_turn_in(::ClientTable& clients, Wagon& wagon, const CaravanTurnIn::Completion& done, TimePoint now) {
    const uint64_t actor = wagon.params.actor.ObjectId;
    const TurnInState::Pending pending = *wagon.turn_in.pending;
    // Where the wagon stands now, and the connection that plays its owner: as `complete_turn_in` finds them.
    const std::array<double, 3> at{wagon.params.x_cm, wagon.params.y_cm, wagon.params.z_cm};
    const std::string owner_key = owner_connection(wagon, pending.owner_key);

    // The vehicle is in the stable, in the database and in the character's list. The wagon's copy of its record follows what the database holds, and nothing of the row is the wagon's to save or delete from here on: the
    // driver's set-down below ends a ride, which saves where a wagon stands, and that is refused (`persist`) for a vehicle that is Stabled now.
    wagon.vehicle.state = StabledVehicle::kStabled;
    wagon.vehicle.stabled_node = done.node;
    wagon.vehicle.parked.reset();
    wagon.row_gone = true;
    wagon.turn_in.pending.reset();
    wagon.turn_in.retiring = TurnInState::Retiring{done.node, done.node_name, now, now + seconds_of(CaravanTurnInCodec::kCloseAfterSetDownSeconds)};
    // A wagon that fades after its turn-in is in the stable and is nobody's to hit: CaravanDamage lets go of it (a hit on it is Unknown from here).
    damage_.forget(event_key(actor));
    sink_.body_gone(actor);
    // The commit completes the wagon's event ("Defenders successfully protected the caravan"), whichever route reached it -- the countdown's (`complete_turn_in`) or a settled one (`settle_turn_in`) -- and once:
    // the retire that follows the fade ends it Failed, which is quiet by then.
    end_event(wagon, EventOutcome::Completed);

    // (b) The driver is set down by the ride's own teardown -- with the capture's wagon blocks in place of the hand-back's -- and FadeStart goes to every other view. The ride's own messages (45, 50, the controller, the
    // unseat, MountPtr) are the dismount's; the rider's stat arrays are not removed, as a dismount does not remove them (docs/caravans-turn-in.md A.2).
    const auto down = turn_in_.set_down(turn_in_wagon(wagon, at));
    wagon.turn_in.retiring->fade_start = down.fade_start;
    std::string driver_key;
    if (wagon.ride) {
        driver_key = wagon.ride->driver_key;
        end_ride(wagon, sink_.connection(driver_key), "its vehicle is turned in", &down.driver);
    }
    tell_views(clients, actor, down.views, driver_key);

    // (c) The owner's client is told what the capture's pkt830 tells it, in its order: OwnerInfo, the new container, the old one's DESTROY, the 236 Add of each crate.
    if (!owner_key.empty())
        if (ClientState* owner = sink_.connection(owner_key)) turn_in_.hand_over(*owner, owner_key, turn_in_wagon(wagon, at), done.node);
    spdlog::info("[Caravan] the wagon actor={:#x} is turned in at {} ({:#x}): the driver is set down{}, FadeStart is the world clock + {:.0f} s ({:.3f}), the owner is {}; the wagon closes in {:.3f} s", actor, done.node_name, done.node,
                 driver_key.empty() ? " (nobody was riding)" : "", CaravanTurnInCodec::kFadeStartDelaySeconds, down.fade_start, owner_key.empty() ? "not connected: nothing is told" : "told its container in the stable",
                 CaravanTurnInCodec::kCloseAfterSetDownSeconds);
}

CaravanService::Settled CaravanService::settle_turn_in(::ClientTable& clients, Wagon& wagon, TimePoint now) {
    const uint64_t actor = wagon.params.actor.ObjectId;
    TurnInState::Pending& pending = *wagon.turn_in.pending;
    const std::array<double, 3> at{wagon.params.x_cm, wagon.params.y_cm, wagon.params.z_cm};
    const std::string owner_key = owner_connection(wagon, pending.owner_key);

    // The character's vehicles are read again, once, through the sink: the vehicle's own row is among them.
    const auto read = turn_in_.reread(turn_in_wagon(wagon, at));
    if (read.row == CaravanTurnIn::Reread::Row::Unreadable) {
        // Still unknown: the wagon waits in its turn-in, and the row is asked about again in a few seconds. The log says so once a minute.
        pending.next_read = now + seconds_of(CaravanTurnIn::kReadRetrySeconds);
        if (now - pending.warned_at >= seconds_of(CaravanTurnIn::kReadWarnSeconds)) {
            pending.warned_at = now;
            spdlog::warn("[Caravan] the row of the vehicle {} of the wagon actor={:#x} cannot be read: the outcome of its turn-in at {} ({:#x}) is still unknown, and the wagon waits in its turn-in; the row is asked about again every {:.0f} s",
                         wagon.vehicle.guid, actor, pending.node_name, pending.node, CaravanTurnIn::kReadRetrySeconds);
        }
        return Settled::Waiting;
    }
    // The vehicles are read: the persistence's gate is open again, and the wagons of this owner take the list's crate stores -- the ONE place that does (finding A) -- before anything the owner's client is told is made from them.
    follow_vehicles(wagon.params.owner_guid, read.vehicles);   // not `vehicles_read`: a wagon whose vehicle the list lacks -- this one, when the row is Gone -- is settled below, and `wagon` must stay

    if (read.row == CaravanTurnIn::Reread::Row::Gone) {
        spdlog::warn("[Caravan] the vehicle {} of the wagon actor={:#x} is not in the database any more: the outcome of its turn-in cannot be settled and there is nothing to turn in; the wagon is taken down, and no row is deleted", wagon.vehicle.guid,
                     actor);
        wagon.row_deleted = true;   // nothing is saved into a row that is not there (`persist`), and `retire` deletes none
        return Settled::Gone;
    }
    if (read.row == CaravanTurnIn::Reread::Row::Stabled) {
        // The transaction committed: the turn-in happened, and is completed as one that was seen to.
        CaravanTurnIn::Completion done;
        done.done = true;
        done.healed = true;
        done.node = read.node;
        done.node_name = read.node == pending.node ? pending.node_name : fmt::format("node {:#x}", read.node);
        spdlog::info("[Caravan] the vehicle {} of the wagon actor={:#x} is Stabled at {} ({:#x}) in the database: the turn-in whose outcome could not be read HAPPENED, and is completed now", wagon.vehicle.guid, actor, done.node_name, done.node);
        finish_turn_in(clients, wagon, done, now);
        return Settled::Done;
    }
    // The row is there and is not Stabled: the transaction did not commit. Abandoned as a refusal is -- the vehicle stays as the database holds it, every view is told bIsTurningIn is over and the owner by a callout.
    const std::string why = fmt::format("the outcome was unknown and the database says the vehicle is in state {}, not Stabled", static_cast<unsigned>(read.state));
    spdlog::info("[Caravan] the vehicle {} of the wagon actor={:#x} is in state {} in the database: the turn-in whose outcome could not be read did NOT happen, and is abandoned as a refusal is; nothing is stored", wagon.vehicle.guid, actor,
                 static_cast<unsigned>(read.state));
    wagon.turn_in.pending.reset();
    const BunchWriter back = turn_in_.abandon(turn_in_wagon(wagon, at), owner_key, why);
    tell_views(clients, actor, back, std::string());
    // The blows the wagon was struck with while the turn-in's outcome was unknown were refused (`hit`), but the combat world had taken them before the service was asked: its body may be hurt, even dead, and the wagon is
    // not -- a wagon no blow could hit again and so none could kill. A refused blow did not count: the body is stood again at the Health the wagon has, by the sink's own two calls that stand it at `raise`.
    sink_.body_gone(actor);
    stand_body(wagon);
    return Settled::Abandoned;
}

std::map<uint64_t, CaravanService::Wagon>::iterator CaravanService::close_turn_in(std::map<uint64_t, Wagon>::iterator it) {
    Wagon& wagon = it->second;
    const std::array<double, 3> at{wagon.params.x_cm, wagon.params.y_cm, wagon.params.z_cm};
    const std::string owner_key = owner_connection(wagon, std::string());
    if (!owner_key.empty())
        if (ClientState* owner = sink_.connection(owner_key)) turn_in_.closed(*owner, owner_key, turn_in_wagon(wagon, at));
    spdlog::info("[Caravan] the wagon actor={:#x} closes: its turn-in was done {:.3f} s ago and its vehicle {} is in the stable at {} ({:#x}); the views close over the next ticks, no row is deleted", it->first,
                 CaravanTurnInCodec::kCloseAfterSetDownSeconds, wagon.vehicle.guid, wagon.turn_in.retiring->node_name, wagon.turn_in.retiring->node);
    return retire(it, Retirement::TurnedIn);
}

}  // namespace aoc::net
