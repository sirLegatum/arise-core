// ============================================================================
//  features/caravans/storage/stabled_vehicle_store.cpp -- see stabled_vehicle_store.h and docs/persistence.md "Stabled vehicles".
// ============================================================================
#include "features/caravans/storage/stabled_vehicle_store.h"

#include "storage/postgres/character_state_store.h"
#include "storage/postgres/inventory_repository.h"

#include <cmath>
#include <cstdio>
#include <limits>
#include <map>
#include <stdexcept>
#include <utility>

namespace aoc::storage::pg {

using aoc::items::ItemInstance;
using aoc::items::PostgresInventoryRepository;
using aoc::net::CrateStore;
using aoc::net::DeployedAt;
using aoc::net::ParkedAt;
using aoc::net::StabledPart;
using aoc::net::StabledVehicle;

namespace {

// A vehicle's guid is an FGuid in CharacterGuidCodec's text form: 32 lowercase hex digits.
bool is_guid_text(const std::string& text) {
    if (text.size() != 32) return false;
    for (const char c : text)
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    return true;
}

// A double as a parameter: all 17 digits it takes to read back the same number (std::to_string keeps six decimals, which a coordinate in centimetres can do without and a time cannot).
std::string exact(double value) {
    if (!std::isfinite(value)) throw std::invalid_argument("A place or a time is a number");
    char text[40];
    std::snprintf(text, sizeof(text), "%.17g", value);
    return text;
}

void check_place(const ParkedAt& at) {
    if (at.mode != ParkedAt::kGround && at.mode != ParkedAt::kRaft) throw std::invalid_argument("A vehicle's mode is 1, a wagon, or 2, a raft");
    (void)exact(at.x_cm);
    (void)exact(at.y_cm);
    (void)exact(at.z_cm);
    (void)exact(at.yaw_deg);
}

// What the tables' own checks say, refused before a statement is sent: a vehicle the rows could not hold, or could not be told to the client afterwards.
void validate(const std::string& character_id, const StabledVehicle& vehicle) {
    if (character_id.empty()) throw std::invalid_argument("A stabled vehicle needs its character");
    if (!is_guid_text(vehicle.guid)) throw std::invalid_argument("A stabled vehicle needs its guid, 32 hex digits");
    if (vehicle.type != StabledVehicle::kCaravan && vehicle.type != StabledVehicle::kBoat)
        throw std::invalid_argument("A stabled vehicle is a caravan or a boat");
    if (vehicle.state < 1 || vehicle.state > 7) throw std::invalid_argument("A stabled vehicle's state is 1 to 7");
    if (!vehicle.template_id || !vehicle.created_ticks) throw std::invalid_argument("A stabled vehicle needs its template and the second it was made");
    // A vehicle is stored with its store empty: the crates are written by `write_crates` and by nothing else, and a vehicle that arrived here with crates in its copy would be held in memory with crates
    // the database does not hold.
    if (vehicle.crates.held() != 0) throw std::invalid_argument("A stabled vehicle is stored with an empty crate store: its crates are written by write_crates");
    if (vehicle.parked) check_place(*vehicle.parked);
    for (const auto& part : vehicle.parts) {
        if (part.slot > 127) throw std::invalid_argument("A part's slot is seven bits");
        if (part.item.id.empty()) throw std::invalid_argument("A part needs its instance id");
        if (!part.item.creation) throw std::invalid_argument("A part needs its creation state: the vehicle's list tells it to the client");
        part.item.creation->validate();
    }
}

// EAoCCaravanState and EAoCStabledVehicleType as migration 151's functions spell them (their SQL says 1, 2, 3 and 5 where it names a state, and 1 for a caravan): a renumbering here must renumber there.
static_assert(StabledVehicle::kStabled == 1 && StabledVehicle::kWaitingDeploy == 2 && StabledVehicle::kActive == 3 && StabledVehicle::kDestroyed == 5 && StabledVehicle::kCaravan == 1,
              "migration 151's functions hold these numbers");

// The parts as the item.stabled_vehicle_* functions take them (migration 151): the jsonb array of item objects item.replace_inventory's p_items holds, written by the one writer of them
// (PostgresInventoryRepository::add_json_item). The key prefix is the old writer's (owner, a, b, slot) = (vehicle_guid, ordinal, slot, is_base): the part's place in the client's list is `container`,
// its slot `bag_slot`, and `slot` is 1 for the vehicle's own part and 0 for an installed one.
std::string parts_json(const std::vector<StabledPart>& parts) {
    std::string out = "[";
    for (size_t ordinal = 0; ordinal < parts.size(); ++ordinal)
        PostgresInventoryRepository::add_json_item(out, ordinal, parts[ordinal].slot, parts[ordinal].base ? 1u : 0u, parts[ordinal].item, {});
    return out + "]";
}

// The crates as item.stabled_vehicle_crates_replace takes them: item objects whose `slot` is the crate's slot.
std::string crates_json(const CrateStore& next) {
    std::string out = "[";
    for (size_t slot = 0; slot < next.slots.size(); ++slot)
        if (next.slots[slot]) PostgresInventoryRepository::add_json_item(out, 0, 0, static_cast<uint32_t>(slot), *next.slots[slot], {});
    return out + "]";
}

// The vehicle's row and its parts, in the caller's open transaction -- the one writer of a new vehicle, which a purchase (a vehicle in the stable: no parked place, the columns NULL) and a
// GM's `!caravan` wagon (Active from the start: where it stands and its mode) both call.
void insert_vehicle(Session& session, const std::string& character_id, const StabledVehicle& vehicle) {
    Parameter x, y, z, yaw, mode;   // NULL
    if (vehicle.parked) {
        x = exact(vehicle.parked->x_cm);
        y = exact(vehicle.parked->y_cm);
        z = exact(vehicle.parked->z_cm);
        yaw = exact(vehicle.parked->yaw_deg);
        mode = std::to_string(vehicle.parked->mode);
    }
    session.exec("select player.stabled_vehicle_insert($1, $2, $3::smallint, $4::numeric, $5::numeric, $6::smallint, $7::numeric,"
                 "                                     $8::double precision, $9::double precision, $10::double precision, $11::double precision, $12::smallint, $13::jsonb)",
                 {character_id, vehicle.guid, std::to_string(vehicle.type), std::to_string(vehicle.template_id), std::to_string(vehicle.stabled_node), std::to_string(vehicle.state),
                  std::to_string(vehicle.created_ticks), x, y, z, yaw, mode, parts_json(vehicle.parts)});
}

// The vehicle's row as player.stabled_vehicles_of gives it: {character, guid} for one vehicle, {character, NULL} for all of a character's. The columns, in this order; the owner's id and name follow in
// player.stabled_vehicles_in_world's.
Result read_vehicles(Session& session, const std::string& character_id, const Parameter& guid) {
    return session.exec("select * from player.stabled_vehicles_of($1, $2::text)", {character_id, guid});
}

StabledVehicle read_vehicle(const Result& rows, int row) {
    StabledVehicle vehicle;
    vehicle.guid = rows.text(row, 0);
    vehicle.type = static_cast<uint8_t>(rows.unsigned_integer(row, 1));
    vehicle.template_id = rows.identifier(row, 2);
    vehicle.stabled_node = rows.identifier(row, 3);
    vehicle.state = static_cast<uint8_t>(rows.unsigned_integer(row, 4));
    vehicle.created_ticks = rows.identifier(row, 5);
    vehicle.crates = aoc::net::empty_crate_store(vehicle.template_id);   // the template's grid; `read_crates` puts the rows into it
    vehicle.deploy_item = rows.text_or(row, 6, "");   // NULL unless the vehicle waits to be placed
    // A placed deployable and a parked wagon are each all of their columns or nothing: a half-written place is no place.
    bool placed = true, parked = true;
    for (int column = 7; column <= 11; ++column) placed = placed && !rows.null(row, column);
    for (int column = 12; column <= 16; ++column) parked = parked && !rows.null(row, column);
    if (placed) vehicle.placed = DeployedAt{rows.real(row, 7), rows.real(row, 8), rows.real(row, 9), rows.real(row, 10), rows.real(row, 11)};
    if (parked)
        vehicle.parked = ParkedAt{rows.real(row, 12), rows.real(row, 13), rows.real(row, 14), rows.real(row, 15), static_cast<uint8_t>(rows.unsigned_integer(row, 16))};
    return vehicle;
}

// The parts of the vehicles `scope` names ({character, guid or NULL}; empty: every vehicle in the world), put into `out` by guid. The columns after the key prefix (vehicle_guid, slot,
// is_base) are an item's: the one reader of them, as WarehouseStore reads its own.
void read_parts(Session& session, const Parameters& scope, std::vector<StabledVehicle>& out, const std::map<std::string, size_t>& at,
                const aoc::net::CaravanPartStatLookup& part_stat) {
    const auto parts = scope.empty() ? session.exec("select * from item.stabled_vehicle_parts_in_world()")
                                     : session.exec("select * from item.stabled_vehicle_parts_of($1, $2::text)", scope);
    for (int row = 0; row < parts.rows(); ++row) {
        const auto owner = at.find(parts.text(row, 0));
        if (owner == at.end()) continue;  // bought between the two reads
        StabledPart part;
        part.slot = static_cast<uint8_t>(parts.unsigned_integer(row, 1));
        part.base = parts.boolean(row, 2);
        part.item = PostgresInventoryRepository::read_item(parts, row);
        out[owner->second].parts.push_back(std::move(part));
    }
    for (auto& vehicle : out) {
        const auto [width, height] = aoc::net::caravan_crate_dimensions(vehicle.template_id, vehicle.parts, part_stat);
        if (width != 0 && height != 0) vehicle.crates = CrateStore::of_size(width, height);
    }
}

// The crates of the vehicles `scope` names, put into the stores `read_vehicle` made for them (by guid, `at`). The columns after the key prefix (vehicle_guid, slot) are an item's: read by the one reader of them,
// PostgresInventoryRepository::read_item, from the third column. A crate in a slot beyond the template's grid -- a store that is not a Basic caravan's: a template this server knows no grid of -- grows the store
// to hold it rather than lose it.
void read_crates(Session& session, const Parameters& scope, std::vector<StabledVehicle>& out, const std::map<std::string, size_t>& at) {
    const auto crates = scope.empty() ? session.exec("select * from item.stabled_vehicle_crates_in_world()")
                                      : session.exec("select * from item.stabled_vehicle_crates_of($1, $2::text)", scope);
    for (int row = 0; row < crates.rows(); ++row) {
        const auto owner = at.find(crates.text(row, 0));
        if (owner == at.end()) continue;  // stored between the two reads
        CrateStore& store = out[owner->second].crates;
        const auto slot = static_cast<size_t>(crates.unsigned_integer(row, 1));
        if (slot >= store.slots.size()) {
            store.slots.resize(slot + 1);
            store.width = static_cast<uint16_t>(store.slots.size());
            store.height = 1;
        }
        store.slots[slot] = PostgresInventoryRepository::read_item(crates, row, 2);
    }
}

// What `write_crates` and `save_crates` check before a statement is sent: the character and the guid, and every crate -- it has its instance id and a creation state the tables hold -- in a slot a smallint takes.
void check_crates(const std::string& character_id, const std::string& vehicle_guid, const CrateStore& next) {
    if (character_id.empty()) throw std::invalid_argument("A vehicle's crate store needs its character");
    if (!is_guid_text(vehicle_guid)) throw std::invalid_argument("A vehicle's crate store needs the vehicle's guid, 32 hex digits");
    if (next.slots.size() > aoc::net::kMaxCaravanCrateSlots) throw std::invalid_argument("A vehicle's crate store has a slot a smallint cannot number");
    for (const auto& crate : next.slots) {
        if (!crate) continue;
        if (crate->id.empty()) throw std::invalid_argument("A crate in a vehicle's store needs its instance id");
        if (crate->creation) crate->creation->validate();
    }
}

}  // namespace

std::vector<StabledVehicle> StabledVehicleStore::load(const std::string& character_id) {
    auto session = database_.session();
    const auto vehicles = read_vehicles(session, character_id, std::nullopt);
    std::vector<StabledVehicle> out;
    std::map<std::string, size_t> at;
    for (int row = 0; row < vehicles.rows(); ++row) {
        auto vehicle = read_vehicle(vehicles, row);
        at.emplace(vehicle.guid, out.size());
        out.push_back(std::move(vehicle));
    }
    if (out.empty()) return out;
    read_parts(session, {character_id, std::nullopt}, out, at, part_stat_);
    read_crates(session, {character_id, std::nullopt}, out, at);
    return out;
}

std::optional<StabledVehicle> StabledVehicleStore::load_vehicle(const std::string& character_id, const std::string& vehicle_guid) {
    if (character_id.empty()) throw std::invalid_argument("A stabled vehicle needs its character");
    if (!is_guid_text(vehicle_guid)) throw std::invalid_argument("A stabled vehicle needs its guid, 32 hex digits");
    auto session = database_.session();
    const auto found = read_vehicles(session, character_id, vehicle_guid);
    if (found.empty()) return std::nullopt;
    std::vector<StabledVehicle> one;
    one.push_back(read_vehicle(found, 0));
    std::map<std::string, size_t> at;
    at.emplace(vehicle_guid, 0);
    read_parts(session, {character_id, vehicle_guid}, one, at, part_stat_);
    read_crates(session, {character_id, vehicle_guid}, one, at);
    return std::move(one.front());
}

std::optional<CrateStore> StabledVehicleStore::load_crates(const std::string& character_id, const std::string& vehicle_guid) {
    if (character_id.empty()) throw std::invalid_argument("A vehicle's crate store needs its character");
    if (!is_guid_text(vehicle_guid)) throw std::invalid_argument("A vehicle's crate store needs the vehicle's guid, 32 hex digits");
    auto session = database_.session();
    const auto found = read_vehicles(session, character_id, vehicle_guid);
    if (found.empty()) return std::nullopt;
    std::vector<StabledVehicle> one;
    one.push_back(read_vehicle(found, 0));
    std::map<std::string, size_t> at;
    at.emplace(vehicle_guid, 0);
    read_parts(session, {character_id, vehicle_guid}, one, at, part_stat_);
    read_crates(session, {character_id, vehicle_guid}, one, at);
    return one.front().crates;
}

std::vector<StabledVehicleStore::World> StabledVehicleStore::load_world() {
    auto session = database_.session();
    // In the world: a placed deployable (WaitingDeploy, a due time, no deploy item) or an Active wagon (a parked place). Caravans only: a ship is the boats lane's. The function holds the rule.
    const auto vehicles = session.exec("select * from player.stabled_vehicles_in_world()");
    std::vector<World> out;
    std::vector<StabledVehicle> held;
    std::map<std::string, size_t> at;
    for (int row = 0; row < vehicles.rows(); ++row) {
        auto vehicle = read_vehicle(vehicles, row);
        // A row that says it is in the world and holds no place for it (a half-written one) is not.
        if ((vehicle.state == StabledVehicle::kWaitingDeploy && !vehicle.placed) || (vehicle.state == StabledVehicle::kActive && !vehicle.parked)) continue;
        at.emplace(vehicle.guid, held.size());
        World world;
        world.character_id = vehicles.text(row, 17);
        world.character_name = vehicles.text(row, 18);
        out.push_back(std::move(world));
        held.push_back(std::move(vehicle));
    }
    if (held.empty()) return out;
    read_parts(session, {}, held, at, part_stat_);
    read_crates(session, {}, held, at);   // the wagon that stands again after a restart holds what was in its store
    for (size_t i = 0; i < out.size(); ++i) out[i].vehicle = std::move(held[i]);
    return out;
}

void StabledVehicleStore::write_crates(Session& session, const std::string& character_id, const std::string& vehicle_guid, const CrateStore& next) {
    check_crates(character_id, vehicle_guid, next);
    // The vehicle is this character's -- found by the character AND the guid -- and its row is locked until the commit, so that two writers of one store take turns. A vehicle that is not, or is gone, is refused and
    // nothing is written; the refusal rolls back whatever the caller's transaction did before it. The function answers false for it.
    if (!session.exec("select item.stabled_vehicle_crates_replace($1, $2, $3::jsonb)", {character_id, vehicle_guid, crates_json(next)}).boolean(0, 0))
        throw VehicleWriteRefused("The vehicle " + vehicle_guid + " is not one of " + character_id + "'s: its crates are not written");
}

CrateStore StabledVehicleStore::take_active_crate(Session& session, const std::string& character_id,
        const std::string& vehicle_guid, size_t slot, const ItemInstance& expected,
        const aoc::net::CaravanPartStatLookup& part_stat) {
    check_crates(character_id, vehicle_guid, {});
    if (expected.id.empty() || expected.quantity != 1)
        throw VehicleWriteRefused("A relic delivery takes one exact crate");
    // The function locks the character's Active caravan's row and then all its crate rows (for update, to the caller's transaction end): all application writers lock the vehicle first, and the
    // comparison and the exact delete below use one durable cargo version.
    if (!session.exec("select player.stabled_vehicle_lock_active($1, $2)", {character_id, vehicle_guid}).boolean(0, 0))
        throw VehicleWriteRefused("The relic vehicle is not this owner's Active Caravan");
    const auto found = read_vehicles(session, character_id, vehicle_guid);
    if (found.empty()) throw VehicleWriteRefused("The relic vehicle is not this owner's Active Caravan");
    std::vector<StabledVehicle> one{read_vehicle(found, 0)};
    const std::map<std::string, size_t> at{{vehicle_guid, 0}};
    read_parts(session, {character_id, vehicle_guid}, one, at, part_stat);
    read_crates(session, {character_id, vehicle_guid}, one, at);
    auto after = std::move(one.front().crates);
    if (slot >= after.slots.size() || !after.slots[slot] || *after.slots[slot] != expected)
        throw VehicleWriteRefused("The relic cargo changed; read the caravan again");
    if (!session.exec("select item.stabled_vehicle_crate_remove($1, $2::smallint, $3)", {vehicle_guid, std::to_string(slot), expected.id}).boolean(0, 0))
        throw VehicleWriteRefused("The relic cargo was already delivered");
    after.slots[slot].reset();
    return after;
}

void StabledVehicleStore::save_crates(const std::string& character_id, const std::string& vehicle_guid, const CrateStore& next, const std::function<void(Session&)>& also) {
    check_crates(character_id, vehicle_guid, next);
    auto session = database_.session();
    Transaction transaction(session);
    write_crates(session, character_id, vehicle_guid, next);
    if (also) also(session);
    transaction.commit();
}

int64_t StabledVehicleStore::purchase(const std::string& character_id, const StabledVehicle& vehicle, uint64_t currency, int64_t copper, const std::function<void(Session&)>& also) {
    validate(character_id, vehicle);
    if (copper <= 0) throw std::invalid_argument("A purchase has a price: a vehicle given for nothing is not one");
    auto session = database_.session();
    Transaction transaction(session);
    insert_vehicle(session, character_id, vehicle);
    const int64_t balance = WalletStore::adjust(session, character_id, currency, -copper, {MoneyReason::VehicleBuy});
    if (also) also(session);
    transaction.commit();
    return balance;
}

void StabledVehicleStore::add_active(const std::string& character_id, const StabledVehicle& vehicle) {
    validate(character_id, vehicle);
    if (vehicle.state != StabledVehicle::kActive || !vehicle.parked) throw std::invalid_argument("A vehicle that stands from the start is Active and says where");
    auto session = database_.session();
    Transaction transaction(session);
    insert_vehicle(session, character_id, vehicle);
    transaction.commit();
}

void StabledVehicleStore::set_state(Session& session, const std::string& character_id, const std::string& vehicle_guid, uint8_t from, uint8_t to, const std::string& deploy_item_id) {
    if (character_id.empty()) throw std::invalid_argument("A stabled vehicle needs its character");
    if (!is_guid_text(vehicle_guid)) throw std::invalid_argument("A stabled vehicle needs its guid, 32 hex digits");
    if (from < 1 || from > 7 || to < 1 || to > 7) throw std::invalid_argument("A stabled vehicle's state is 1 to 7");
    // A compare-and-set, and the function says whether it set: an update that matched no row would let the debit and the item commit for a launch that did not happen.
    const bool changed = session.exec("select player.stabled_vehicle_set_state($1, $2, $3::smallint, $4::smallint, $5::text)",
                                      {character_id, vehicle_guid, std::to_string(from), std::to_string(to), deploy_item_id.empty() ? Parameter{} : Parameter(deploy_item_id)}).boolean(0, 0);
    if (!changed)
        throw VehicleWriteRefused("The vehicle " + vehicle_guid + " is not one of " + character_id + "'s in state " + std::to_string(from) + ": its state is not changed");
}

void StabledVehicleStore::place(Session& session, const std::string& character_id, const std::string& vehicle_guid, const std::string& deploy_item_id, const DeployedAt& at) {
    if (character_id.empty()) throw std::invalid_argument("A stabled vehicle needs its character");
    if (!is_guid_text(vehicle_guid)) throw std::invalid_argument("A stabled vehicle needs its guid, 32 hex digits");
    if (deploy_item_id.empty()) throw std::invalid_argument("A placement lets go of the deploy item it names");
    // A compare-and-set on the whole of the row's claim: the character's own, WaitingDeploy, holding THIS item and not placed yet. The function says whether it set.
    const bool changed = session.exec("select player.stabled_vehicle_place($1, $2, $3, $4::double precision, $5::double precision, $6::double precision, $7::double precision, $8::double precision)",
                                      {character_id, vehicle_guid, deploy_item_id, exact(at.x_cm), exact(at.y_cm), exact(at.z_cm), exact(at.yaw_deg), exact(at.due_at)}).boolean(0, 0);
    if (!changed)
        throw VehicleWriteRefused("The vehicle " + vehicle_guid + " is not one of " + character_id + "'s, waiting to be placed with the deploy item " + deploy_item_id + ": it is not placed");
}

void StabledVehicleStore::place_summoned_empty(Session& session, const std::string& character_id, const std::string& vehicle_guid, const DeployedAt& at) {
    if (character_id.empty()) throw std::invalid_argument("A stabled vehicle needs its character");
    if (!is_guid_text(vehicle_guid)) throw std::invalid_argument("A stabled vehicle needs its guid, 32 hex digits");
    const std::string x = exact(at.x_cm), y = exact(at.y_cm), z = exact(at.z_cm), yaw = exact(at.yaw_deg), due = exact(at.due_at);
    // The function locks all caravan rows of this character (for update) so neither a concurrent crate pack nor a concurrent second beacon placement can race past its checks, and raises AR005 with the reason for
    // each refusal: another caravan in the world, not the character's Stabled caravan, cargo in it, or a row that changed under the lock.
    try {
        session.exec("select player.stabled_vehicle_place_summoned_empty($1, $2, $3::double precision, $4::double precision, $5::double precision, $6::double precision, $7::double precision)",
                     {character_id, vehicle_guid, x, y, z, yaw, due});
    } catch (const DatabaseError& error) {
        if (error.is(kStabledVehicleRefused)) throw VehicleWriteRefused(error.what());
        throw;
    }
}

void StabledVehicleStore::replace_parts(Session& session, const std::string& character_id, const std::string& vehicle_guid, const std::vector<StabledPart>& parts,
                                        size_t max_crate_slots) {
    if (character_id.empty()) throw std::invalid_argument("A stabled vehicle needs its character");
    if (!is_guid_text(vehicle_guid)) throw std::invalid_argument("A stabled vehicle needs its guid, 32 hex digits");
    for (const auto& part : parts) {
        if (part.slot > 127) throw std::invalid_argument("A part's slot is seven bits");
        if (part.item.id.empty()) throw std::invalid_argument("A part needs its instance id");
        if (!part.item.creation) throw std::invalid_argument("A part needs its creation state: the vehicle's list tells it to the client");
        part.item.creation->validate();
    }
    // One call: the function locks the vehicle row (for update), checks it is the character's own Stabled caravan holding no crate at or past `max_crate_slots`, and replaces the part rows. AR005 says which check refused.
    try {
        session.exec("select item.stabled_vehicle_parts_replace($1, $2, $3::jsonb, $4::integer)", {character_id, vehicle_guid, parts_json(parts), std::to_string(max_crate_slots)});
    } catch (const DatabaseError& error) {
        if (error.is(kStabledVehicleRefused)) throw VehicleWriteRefused(error.what());
        throw;
    }
}

void StabledVehicleStore::activate(const std::string& character_id, const std::string& vehicle_guid, const ParkedAt& at) {
    if (character_id.empty()) throw std::invalid_argument("A stabled vehicle needs its character");
    if (!is_guid_text(vehicle_guid)) throw std::invalid_argument("A stabled vehicle needs its guid, 32 hex digits");
    check_place(at);
    auto session = database_.session();
    // One statement: the state, the place the wagon stands at and the placement's end -- nothing of the placement is left behind.
    const bool changed = session.exec("select player.stabled_vehicle_activate($1, $2, $3::double precision, $4::double precision, $5::double precision, $6::double precision, $7::smallint)",
                                      {character_id, vehicle_guid, exact(at.x_cm), exact(at.y_cm), exact(at.z_cm), exact(at.yaw_deg), std::to_string(at.mode)}).boolean(0, 0);
    if (changed) return;
    // An earlier try stored the birth and the answer to it was lost: nothing more to write.
    const auto now = read_vehicles(session, character_id, vehicle_guid);
    if (!now.empty() && now.unsigned_integer(0, 4) == StabledVehicle::kActive) return;
    // A compare-and-set that found no row, like `set_state`'s, `place`'s and `turn_in`'s: the store's own refusal, nothing stored -- and not a DatabaseError with no SQLSTATE, which CharacterPersistence's one classifier
    // (`nothing_committed`) takes for a connection that died around the COMMIT.
    throw VehicleWriteRefused("The vehicle " + vehicle_guid + " is not one of " + character_id + "'s, placed and waiting for its wagon: it is not born");
}

void StabledVehicleStore::turn_in(const std::string& character_id, const std::string& vehicle_guid, uint64_t node, uint32_t limit, const std::function<void(Session&)>& also) {
    store_stabled(character_id, vehicle_guid, node, limit, also, false);
}

void StabledVehicleStore::restable_after_logout(const std::string& character_id, const std::string& vehicle_guid, uint64_t home_node) {
    store_stabled(character_id, vehicle_guid, home_node, std::numeric_limits<uint32_t>::max(), {}, true);
}

void StabledVehicleStore::store_stabled(const std::string& character_id, const std::string& vehicle_guid, uint64_t node, uint32_t limit,
                                       const std::function<void(Session&)>& also, bool home_only) {
    if (character_id.empty()) throw std::invalid_argument("A stabled vehicle needs its character");
    if (!is_guid_text(vehicle_guid)) throw std::invalid_argument("A stabled vehicle needs its guid, 32 hex digits");
    if (!node && !home_only) throw std::invalid_argument("A turn-in stables a vehicle at a node: a record, not none");
    auto session = database_.session();
    Transaction transaction(session);
    if (home_only) {
        const auto home = read_vehicles(session, character_id, vehicle_guid);
        if (home.empty()) throw VehicleWriteRefused("The vehicle " + vehicle_guid + " is not one of " + character_id + "'s: it is not restabled after logout");
        if (home.identifier(0, 3) != node)
            throw VehicleWriteRefused("The home node of vehicle " + vehicle_guid + " changed: it is not restabled after logout");
    }
    // One compare-and-set: the character's own caravan, Active at this moment, and room at the node for it -- the caravans the character keeps there (the purchase's rule: not a Destroyed one) other than this vehicle.
    const bool changed = session.exec("select player.stabled_vehicle_turn_in($1, $2, $3::numeric, $4::bigint)", {character_id, vehicle_guid, std::to_string(node), std::to_string(limit)}).boolean(0, 0);
    if (!changed) {
        const auto now = read_vehicles(session, character_id, vehicle_guid);   // columns: 1 the type, 3 the node, 4 the state
        if (now.empty()) throw VehicleWriteRefused("The vehicle " + vehicle_guid + " is not one of " + character_id + "'s: it is not turned in");
        const auto state = static_cast<uint8_t>(now.unsigned_integer(0, 4));
        if (now.unsigned_integer(0, 1) != StabledVehicle::kCaravan) throw VehicleWriteRefused("The vehicle " + vehicle_guid + " is not a caravan: it is not turned in");
        // An earlier try stored the turn-in and the answer to it was lost: nothing more to write.
        if (state == StabledVehicle::kStabled && now.identifier(0, 3) == node) return;
        if (state != StabledVehicle::kActive)
            throw VehicleWriteRefused("The vehicle " + vehicle_guid + " is in state " + std::to_string(state) + ", not Active (" + std::to_string(StabledVehicle::kActive) + "): it is not turned in");
        throw VehicleWriteRefused("The character already keeps " + std::to_string(limit) + " or more caravans at the node " + std::to_string(node) + ": the vehicle " + vehicle_guid + " is not turned in");
    }
    if (also) also(session);
    transaction.commit();
}

void StabledVehicleStore::destroy(const std::string& character_id, const std::string& vehicle_guid, const std::function<void(Session&)>& also) {
    if (character_id.empty()) throw std::invalid_argument("A stabled vehicle needs its character");
    if (!is_guid_text(vehicle_guid)) throw std::invalid_argument("A stabled vehicle needs its guid, 32 hex digits");
    auto session = database_.session();
    Transaction transaction(session);
    // One compare-and-set: the character's own caravan, Active at this moment. The parked place and the mode are cleared as `turn_in` clears them (a Destroyed vehicle stands nowhere); the node stays, as the row's history.
    // The crates leave the database with the state, in the same call: their rows go, and the registry's entry of each instance goes with its row (migration 31's trigger), as the emptied bags of a mule do. `write_crates` is
    // not used: a Destroyed vehicle's store is not a store any writer is to fill.
    const bool changed = session.exec("select player.stabled_vehicle_destroy($1, $2)", {character_id, vehicle_guid}).boolean(0, 0);
    if (!changed) {
        const auto now = read_vehicles(session, character_id, vehicle_guid);   // columns: 1 the type, 4 the state
        if (now.empty()) throw VehicleWriteRefused("The vehicle " + vehicle_guid + " is not one of " + character_id + "'s: it is not destroyed");
        if (now.unsigned_integer(0, 1) != StabledVehicle::kCaravan) throw VehicleWriteRefused("The vehicle " + vehicle_guid + " is not a caravan: it is not destroyed");
        const auto state = static_cast<uint8_t>(now.unsigned_integer(0, 4));
        // An earlier try stored the destroy and the answer to it was lost: its crates left the rows in that commit, so there is nothing more to write.
        if (state == StabledVehicle::kDestroyed) return;
        throw VehicleWriteRefused("The vehicle " + vehicle_guid + " is in state " + std::to_string(state) + ", not Active (" + std::to_string(StabledVehicle::kActive) + "): it is not destroyed");
    }
    if (also) also(session);
    transaction.commit();
}

bool StabledVehicleStore::park(const std::string& vehicle_guid, const ParkedAt& at) {
    if (!is_guid_text(vehicle_guid)) throw std::invalid_argument("A stabled vehicle needs its guid, 32 hex digits");
    check_place(at);
    auto session = database_.session();
    return session.exec("select player.stabled_vehicle_park($1, $2::double precision, $3::double precision, $4::double precision, $5::double precision, $6::smallint)",
                        {vehicle_guid, exact(at.x_cm), exact(at.y_cm), exact(at.z_cm), exact(at.yaw_deg), std::to_string(at.mode)}).boolean(0, 0);
}

bool StabledVehicleStore::remove(const std::string& vehicle_guid) {
    if (!is_guid_text(vehicle_guid)) throw std::invalid_argument("A stabled vehicle needs its guid, 32 hex digits");
    auto session = database_.session();
    return session.exec("select player.stabled_vehicle_remove($1)", {vehicle_guid}).boolean(0, 0);
}

std::vector<StabledVehicleStore::Removed> StabledVehicleStore::remove_in_the_world(Session& session, const std::string& character_id, const std::vector<std::string>& guids) {
    if (character_id.empty()) throw std::invalid_argument("A stabled vehicle needs its character");
    // A Postgres array literal of the guids: each is 32 lowercase hex digits (checked), so there is nothing to quote.
    std::string list = "{";
    for (const auto& guid : guids) {
        if (!is_guid_text(guid)) throw std::invalid_argument("A stabled vehicle needs its guid, 32 hex digits");
        list += (list.size() > 1 ? "," : "") + guid;
    }
    list += "}";
    std::vector<Removed> out;
    if (guids.empty()) return out;
    // A compare-and-set on the character, the type and the state, so that what is not the character's, not a caravan or not in the world is left alone.
    const auto deleted = session.exec("select * from player.stabled_vehicles_remove_in_world($1, $2::text[])", {character_id, list});
    for (int row = 0; row < deleted.rows(); ++row) out.push_back({deleted.text(row, 0), static_cast<uint8_t>(deleted.unsigned_integer(row, 1)), deleted.text_or(row, 2, "")});
    return out;
}

std::vector<StabledVehicleStore::Removed> StabledVehicleStore::remove_in_the_world(const std::string& character_id, const std::vector<std::string>& guids) {
    auto session = database_.session();
    return remove_in_the_world(session, character_id, guids);
}

}  // namespace aoc::storage::pg
