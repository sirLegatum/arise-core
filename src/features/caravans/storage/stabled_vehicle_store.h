#pragma once
// ============================================================================
//  features/caravans/storage/stabled_vehicle_store.h
//
//  What a character's stabled vehicles are in the database (migration 49, docs/persistence.md "Stabled vehicles"): `player.stabled_vehicles`, one row per vehicle, and
//  `item.stabled_vehicle_parts`, one row per part -- an item instance, in the registry of `item.instances` (a part is in one place at COMMIT: an instance that is in the
//  backpack, a warehouse or a mule's bag cannot also be a part, SQLSTATE 23505). The tables are generic by `vehicle_type` (1 Caravan, 2 Boat) so that the ships a harbour
//  sells can be kept in them; this store began with what the Caravan Master's purchase and launch need -- `load`, `purchase` and `set_state` -- and slices 4 and 5 of docs/caravans-master.md added the columns
//  of a vehicle that stays in the world (where it is parked, its mode, where a placed deployable stands and when its wagon is due) and its crates, below.
//
//  SINCE MIGRATION 151 THE STORE NAMES NO TABLE (docs/persistence.md "Database functions"): it reads and writes the three tables only through `player.stabled_vehicles_of`, `stabled_vehicles_in_world`, `stabled_vehicle_insert`,
//  `_set_state`, `_place`, `_place_summoned_empty`, `_activate`, `_turn_in`, `_destroy`, `_park`, `_remove`, `_lock_active`, `stabled_vehicles_remove_in_world` and `item.stabled_vehicle_parts_of`, `_parts_in_world`,
//  `_parts_replace`, `_crates_of`, `_crates_in_world`, `_crates_replace` and `_crate_remove` (all security definer, run in the caller's transaction). A compare-and-set answers whether a row was there and the
//  store refuses on false; the checks with several reasons raise AR005 (kStabledVehicleRefused), which the store maps to VehicleWriteRefused as it does every refusal of its own. The tables stay writable for one more release.
//
//  A PURCHASE IS ONE TRANSACTION: the vehicle row, its parts and economy.adjust(-price) (migration 30), the way WarehouseStore::purchase takes a tab's unlock and its
//  price. The purse cannot pay: AR001 (kInsufficientFunds), nothing stored. A part instance held elsewhere: 23505 at COMMIT, nothing stored (and no debit). The caller's
//  character adopts the balance it returns only after the commit (CharacterPersistence::purchase_vehicle): the database is the one authority for money.
//
//  A LAUNCH IS ONE TRANSACTION TOO, and this store's share of it is `set_state`: the vehicle's row goes from Stabled to WaitingDeploy with the deploy item's instance id, as
//  the COMPANION of the inventory save that grants the item (PostgresInventoryRepository::with_companion, CharacterPersistence::launch_vehicle) after economy.adjust(-fee) --
//  the way MuleCargoStore::write moves a crate in the same transaction as the inventory change. The copper, the item and the state commit together or not at all.
//
//  A PLACEMENT IS THE THIRD (slice 4, docs/caravans-master.md E "Slice 4"): `place` writes where the deployable stands and when its wagon is due and lets go of the deploy item
//  (`deploy_item_id` NULL), as the companion of the inventory save that REMOVES the item from the backpack (CharacterPersistence::place_vehicle) -- the item and the row commit together
//  or not at all, so a vehicle is never placed with its item still in the backpack nor its item gone with the vehicle waiting for it. `activate` is the wagon's birth, 118 s later: the row
//  goes from WaitingDeploy (placed) to Active at the place the deployable stood, with nothing left of the placement; `park` saves where an Active wagon stands at every settled
//  change; `remove` is a GM's `!caravan clear` of a vehicle that stands (a vehicle leaves the world only by an explicit act: docs/caravans-master.md C.8); `load_world` is every character's
//  vehicles that are IN the world -- placed deployables and Active wagons -- for the server's start. NO migration: the columns are migration 49's.
//
//  A GM'S WAGON IS A ROW TOO (slice 5, docs/caravans.md "M7.4 slice 5 part 1"): `add_active` writes a vehicle that is Active from its first moment -- the row with its parked place and mode, and its
//  six parts -- in ONE transaction, with the writer a purchase uses and no money, so that `!caravan`'s wagon stands again after a restart like every other.
//
//  THE CRATES IN A VEHICLE'S STORE (docs/caravans-master.md C.7, "M7.4 slice 5 part 2"): `item.stabled_vehicle_crates` holds one row per occupied slot, the instance that left the back or the warehouse's crate tab, in
//  the item registry like a part. `load` and `load_world` read them into `StabledVehicle::crates` (the template's grid, `empty_crate_store`, and a crate in each slot that has one), so that a vehicle in the stable, a wagon
//  that is born from a placed deployable and one that stands again after a restart hold what was put on them. `write_crates` REPLACES a vehicle's rows -- the mule store's way -- as the COMPANION of the save that moves the
//  crate (the inventory save that takes it off the back or puts it on, or the warehouse's rows when it comes from a crate tab: `save_crates`): the crate is in the inventory, the warehouse or the vehicle's rows at
//  COMMIT, never in two (23505 from the registry) and never in none. The vehicle is found by the character AND the guid: a vehicle that is not the character's is refused, nothing written.
// ============================================================================
#include "features/caravans/data/stabled_vehicle.h"
#include "storage/postgres/connection.h"

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace aoc::storage::pg {

/// A write this store refused itself, before it could commit anything -- a compare-and-set that found no row, a vehicle that is not the character's: nothing was stored, and the caller need not wonder whether
/// something was. A DatabaseError whose outcome IS in doubt (the connection died around the COMMIT) carries no SQLSTATE and is not one of these (CharacterPersistence, "outcome unknown").
class VehicleWriteRefused final : public DatabaseError {
public:
    explicit VehicleWriteRefused(const std::string& what) : DatabaseError(what) {}
};

class StabledVehicleStore {
public:
    explicit StabledVehicleStore(Database& database, aoc::net::CaravanPartStatLookup part_stat = {})
        : database_(database), part_stat_(std::move(part_stat)) {}

    /// Sets the item-stat lookup used when computing caravan crate store dimensions from stored parts.
    void set_part_stat_lookup(aoc::net::CaravanPartStatLookup part_stat) { part_stat_ = std::move(part_stat); }

    /// The character's vehicles, of both types, in the order they were bought (the second, then the guid), each with its parts in the order they were written and, while it
    /// waits to be placed, its deploy item.
    std::vector<aoc::net::StabledVehicle> load(const std::string& character_id);

    /// `vehicle` is bought for `copper` of `currency`: its row, its parts and economy.adjust(-copper) in ONE transaction. Returns the wallet's new balance (the caller's
    /// character adopts it after the commit). Throws, nothing stored, when the purse cannot pay (a DatabaseError with kInsufficientFunds), when a part's instance is held
    /// in another place or the vehicle's guid is taken (23505), or when the database refuses; std::invalid_argument, before any statement, for a vehicle the tables
    /// cannot hold (no guid, a type or state outside the checks, a part with no creation state or a slot of eight bits) and for a price that is not positive. `also` runs in the transaction after the debit (nothing when empty; nothing in
    /// production today, as `turn_in`'s): where the tests of an outcome that is unknown commit the transaction themselves and lose the answer, which no statement of a test could do after the store's own COMMIT.
    int64_t purchase(const std::string& character_id, const aoc::net::StabledVehicle& vehicle, uint64_t currency, int64_t copper, const std::function<void(Session&)>& also = {});

    /// A vehicle that stands in the world from its first moment is stored: a GM's `!caravan` wagon (docs/caravans.md M7.4 slice 5: every wagon is a row, so that it stands again after a
    /// restart). `vehicle` is Active and says where it stands (`parked`: place, yaw and mode); its row, its parts and the parked columns are written in ONE transaction -- the purchase's
    /// writer without the money --, so a part that cannot be written (an instance held in another place: 23505 at commit) leaves no row. Throws, nothing stored, for that and for any other
    /// refusal of the database; std::invalid_argument, before any statement, for a vehicle the tables cannot hold (what `purchase` refuses) and for one that is not Active or has no place.
    /// The crates in its store are not written: Pack Crates is the task that stores them.
    void add_active(const std::string& character_id, const aoc::net::StabledVehicle& vehicle);

    /// The vehicle's state goes from `from` to `to`, and `deploy_item_id` becomes its deploy item (NULL when empty: the item leaves the vehicle with the state that held it), in
    /// the CALLER'S open transaction -- the companion of an inventory save, which hands its session over. The row is `character_id`'s own and must be in state `from` at
    /// this moment: that is a compare-and-set, so a vehicle launched by another writer first, one that is gone and one that is another character's all find no row, and
    /// then this THROWS a VehicleWriteRefused (the store's own refusal: nothing is stored, and a caller need not read the database again) -- which rolls back the inventory rows and the debit that came before it in the transaction, so that no copper is taken and no item
    /// is granted for a launch that did not happen. std::invalid_argument, before a statement, for ids and states the table's checks would refuse. (A deploy item that is
    /// another vehicle's is refused by the column's unique: 23505.)
    static void set_state(Session& session, const std::string& character_id, const std::string& vehicle_guid, uint8_t from, uint8_t to, const std::string& deploy_item_id);

    /// The vehicle is PLACED: its deploy item `deploy_item_id` is let go of (the column becomes NULL) and where its deployable stands and when its wagon is due are written, in the
    /// CALLER'S open transaction -- the companion of the inventory save that removes the item from the backpack. A compare-and-set on the row: it is `character_id`'s own, in state
    /// WaitingDeploy, holds exactly that deploy item and has not been placed already; one that is another character's, gone, launched again with another item, or placed by another
    /// writer first finds no row, and this THROWS a VehicleWriteRefused (the store's own refusal, as `set_state`'s) -- which rolls back the removal of the item that came before it. std::invalid_argument, before a statement, for
    /// ids and numbers the table cannot hold (a guid that is no FGuid, a place that is not a number).
    static void place(Session& session, const std::string& character_id, const std::string& vehicle_guid, const std::string& deploy_item_id, const aoc::net::DeployedAt& at);

    /// A Caravan Request Beacon (`Caravan_Spawn_Item_Empty`) places an EMPTY stabled caravan directly into the world: in the CALLER'S open transaction -- the companion of the inventory save
    /// that removes the beacon from the backpack -- the row is locked (`for update`), verified to be `character_id`'s own Caravan in state Stabled with no deploy item, no placement and zero
    /// rows in `item.stabled_vehicle_crates` (and no other caravan of `character_id` already Active or placed), then updated to state WaitingDeploy with `at` and `deploy_due_at`. Throws
    /// VehicleWriteRefused when any of those checks fails, rolling back the beacon removal.
    static void place_summoned_empty(Session& session, const std::string& character_id, const std::string& vehicle_guid, const aoc::net::DeployedAt& at);

    /// Replaces the component rows of a Stabled caravan (`item.stabled_vehicle_parts`) in the CALLER'S open transaction -- the companion of the inventory save that removes the installed part
    /// from the backpack (695 ServerInstallStabledVehicleComponent). Locks the vehicle row (`for update`), verifies it is `character_id`'s own Caravan in state Stabled, checks no stored crate
    /// sits at or past `max_crate_slots`, and replaces the part rows. Throws VehicleWriteRefused when any check fails.
    static void replace_parts(Session& session, const std::string& character_id, const std::string& vehicle_guid, const std::vector<aoc::net::StabledPart>& parts, size_t max_crate_slots);

    /// The wagon is born: the vehicle goes from WaitingDeploy -- PLACED, a `deploy_due_at` in the row -- to Active at `at`, a transaction of its own (one statement), with the placement
    /// cleared. A compare-and-set. A vehicle that is ACTIVE already is the birth having been stored by an earlier try, and counts as done (the caller retries until the store answers: the
    /// wagon stands at once and its row follows); one that is another's, gone or never placed throws a VehicleWriteRefused (the store's own refusal, as `set_state`'s and `place`'s: nothing stored).
    void activate(const std::string& character_id, const std::string& vehicle_guid, const aoc::net::ParkedAt& at);

    /// The vehicle is TURNED IN (docs/caravans.md M7.6, docs/caravans-turn-in.md C.2): an ACTIVE caravan of `character_id` becomes Stabled at `node` -- the state, `stabled_node` and nothing else of what a vehicle in the
    /// stable is: the parked place and the mode are cleared, and its parts and its crates are NOT touched, because they are rows of the vehicle (the client's "new container" is a network object, not a place) -- in a
    /// transaction of its own, one compare-and-set, with `also` run in it after the update (the other half of a move that touches another table; nothing when empty). The row is `character_id`'s own, a caravan, in state
    /// Active at this moment, and the character holds fewer than `limit` caravans at `node` that are not Destroyed -- not counting this one, whose own place at `node` is its slot when it was stabled there before it was
    /// launched (the purchase's rule, CaravanMaster: a launched vehicle still holds its node's slot). A vehicle that is another's, gone, not Active or past the limit finds no row: a VehicleWriteRefused, nothing stored,
    /// and the reason says which. A vehicle that is Stabled at `node` already is the turn-in having been stored by an earlier try, and counts as done (`also` is not run again). std::invalid_argument, before a statement, for a
    /// character with no id, a guid that is no FGuid and no node.
    void turn_in(const std::string& character_id, const std::string& vehicle_guid, uint64_t node, uint32_t limit, const std::function<void(Session&)>& also = {});

    /// Returns an offline owner's Active caravan to its existing home, including a GM caravan's node 0, without moving cargo or running delivery rewards.
    void restable_after_logout(const std::string& character_id, const std::string& vehicle_guid, uint64_t home_node);

    /// The wagon is DESTROYED (docs/caravans-kill.md): an ACTIVE caravan of `character_id` becomes Destroyed (state 5) in a transaction of its own, ONE compare-and-set with the crates taken out in the same
    /// commit. The state changes and the parked place and the mode are cleared, as `turn_in` clears them; the crates of its store are DELETED -- their rows go, and the registry's entry of each instance goes with its row (migration 31's trigger on
    /// `item.stabled_vehicle_crates`), so a crate is in no place of the database afterwards: the caller has laid it on the ground before this commit and memory is its only place (the way a mule's emptied bags are stored,
    /// `store_mule_cargo_emptied`, where the crate is not in a row any more). The parts are not touched: they are rows of the vehicle, as a turn-in leaves them. The row stays for good (a reset does not delete a Destroyed one, docs/caravans.md
    /// "M7.4 slice 5 part 1"); `load_world` does not stand it, `kept_at` does not count it, no window lists it. The row is `character_id`'s own, a caravan, in state Active at this moment: a vehicle that is another's, gone, a
    /// ship, Stabled or WaitingDeploy finds no row -- a VehicleWriteRefused, nothing stored (the crates in its rows are untouched), the reason says which --, with `turn_in`'s shape. A vehicle that is Destroyed already is the destroy having
    /// been stored by an earlier try (the answer to it was lost) and counts as done, `also` not run again, nothing changed: a caller that retries after an unknown outcome gets the same answer from the first try's commit as from a second.
    /// Any other failure (a DatabaseError that is not a VehicleWriteRefused) leaves the outcome in doubt: the caller reads the row again (CharacterPersistence::destroy_vehicle). `also` runs in the transaction after the crates are
    /// deleted (nothing when empty; nothing in production today, as `turn_in`'s). std::invalid_argument, before a statement, for a character with no id and a guid that is no FGuid.
    void destroy(const std::string& character_id, const std::string& vehicle_guid, const std::function<void(Session&)>& also = {});

    /// One vehicle of the character's as `load` reads it -- its row, its parts and its crates --, or nothing when the character has no such vehicle: the read a writer whose transaction ended in doubt adopts the
    /// database's answer from (CharacterPersistence::turn_in_vehicle).
    std::optional<aoc::net::StabledVehicle> load_vehicle(const std::string& character_id, const std::string& vehicle_guid);

    /// Where an Active vehicle stands: written at every settled change of the wagon (its birth, the end of a ride, a teleport, the end of a conversion, an Unstuck). Nothing is written
    /// for a vehicle that is not Active (false: no row changed -- the vehicle is gone or was never born). std::invalid_argument, before a statement, for a place that is not a number.
    bool park(const std::string& vehicle_guid, const aoc::net::ParkedAt& at);

    /// A vehicle that stands is taken away for good (a GM's `!caravan clear`): its row, and with it its parts and its crates (the foreign keys cascade). False when there was no such row.
    bool remove(const std::string& vehicle_guid);

    /// What the Caravan Master's reset deleted of one vehicle: its guid, the state it was in (Active, or WaitingDeploy -- placed or not) and, while it waited for its item, the deploy item's
    /// instance id (empty otherwise).
    struct Removed {
        std::string guid;
        uint8_t state = 0;
        std::string deploy_item;
    };

    /// "I would like to delete any active or deploying vehicles" (docs/caravans.md M7.4 slice 5 part 1, AR_ResetCaravans): the vehicles of `character_id` among `guids` that are caravans in
    /// state Active or WaitingDeploy are deleted for good -- rows, and with them the parts and the crates in their stores: the foreign keys cascade -- in the CALLER'S open transaction (the
    /// companion of the inventory save that takes the deploy items out of the backpack, so the two commit together or not at all). One statement, a compare-and-set on the character, the
    /// type and the state: a vehicle that is another character's, a ship, Stabled or Destroyed, or already gone, is not deleted and is not among the answer; nothing of an offline owner's is
    /// reached either, the character being named. Returns what it deleted. std::invalid_argument, before a statement, for a character with no id and a guid that is no FGuid; nothing sent
    /// for no guid at all.
    static std::vector<Removed> remove_in_the_world(Session& session, const std::string& character_id, const std::vector<std::string>& guids);
    /// The same, in a transaction of its own (one statement), for a reset that has no deploy item to take out of a backpack.
    std::vector<Removed> remove_in_the_world(const std::string& character_id, const std::vector<std::string>& guids);

    /// A vehicle that is in the world, with its owner: what the server restores at its start.
    using World = aoc::net::WorldVehicle;
    /// Every character's vehicles that stand in the world: the PLACED deployables (WaitingDeploy with a due time) and the ACTIVE wagons (with a parked place), parts and all, in the order
    /// they were bought. A row whose place is missing -- state 3 with no parked place, state 2 with a deploy item and no due time -- is not in the world and is not returned.
    std::vector<World> load_world();

    /// The crates of the vehicle `vehicle_guid` as the database holds them now -- the template's grid, a crate in each occupied slot -- or nothing when the character has no such vehicle. The read a writer
    /// whose transaction ended in doubt adopts the database's answer from (CharacterPersistence::store_vehicle_crates_with_goods); `load` and `load_world` read the same rows the same way.
    std::optional<aoc::net::CrateStore> load_crates(const std::string& character_id, const std::string& vehicle_guid);

    /// The vehicle's crate rows replaced by `next`'s occupied slots, in the CALLER'S open transaction -- the companion of the save that moves the crate (PostgresInventoryRepository::with_companion): the vehicle's
    /// row is locked (`for update`) and found by the character and the guid, its rows are deleted and `next`'s inserted. A vehicle that is not the character's, or is gone, is a VehicleWriteRefused -- which rolls back
    /// the inventory rows that came before it in the transaction --; a crate instance that is in another place is refused by the registry at COMMIT, 23505. std::invalid_argument, before a statement, for a
    /// character with no id, a guid that is no FGuid, a crate without its instance id or with a creation state the tables cannot hold, and a slot beyond what a smallint takes.
    static void write_crates(Session& session, const std::string& character_id, const std::string& vehicle_guid, const aoc::net::CrateStore& next);
    // Caller owns the transaction. Lock the owned Active Caravan and current
    // cargo, verify the full selected instance, and remove just that row. Other
    // slots are read from authority and preserved; no stale whole-store replace.
    static aoc::net::CrateStore take_active_crate(Session& session, const std::string& character_id,
        const std::string& vehicle_guid, size_t slot, const aoc::items::ItemInstance& expected,
        const aoc::net::CaravanPartStatLookup& part_stat = {});

    /// The same in a transaction of its own, with `also` run in it first (nothing when empty): the other side of a move that touches no inventory -- a warehouse's crate tab (WarehouseStore::write_container) --
    /// so that the crate leaves the one and enters the other in ONE commit.
    void save_crates(const std::string& character_id, const std::string& vehicle_guid, const aoc::net::CrateStore& next, const std::function<void(Session&)>& also = {});

private:
    void store_stabled(const std::string& character_id, const std::string& vehicle_guid, uint64_t node, uint32_t limit,
                      const std::function<void(Session&)>& also, bool home_only);
    Database& database_;
    aoc::net::CaravanPartStatLookup part_stat_;
};

}  // namespace aoc::storage::pg
