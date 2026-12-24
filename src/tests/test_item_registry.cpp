// "One place per item" (migration 31, 48, 49 and 61, docs/persistence.md): item.instances holds every live item instance id
// once, whichever table keeps the item (item.inventory_items, item.warehouse_items, item.mule_cargo, and since 49 a stabled
// vehicle's parts and crates, and since 190 a crate lying on the ground: item.ground_crates). Triggers on those
// tables keep it in step; its primary key is deferrable initially deferred, so a move inside one transaction may delete
// and insert in either order, while at COMMIT an id may exist only once (SQLSTATE 23505). The backfill of a database
// that already holds items refuses a cross-table duplicate instead of picking a survivor.
//
// Needs the operator's database: set AOC_DATABASE_URL to run it. It works in databases of its own
// (aoc::test::OwnDatabase, pg_test_schema.h). Every check throws rather than assert()s, so a failed one still leaves
// through OwnDatabase's destructor, which drops the database.
#include "tests/pg_test_schema.h"
#include "storage/postgres/schema.h"

#include <algorithm>
#include <cstdlib>
#include <exception>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

using namespace aoc::storage::pg;

namespace {

void check(bool condition, const std::string& what) {
    if (!condition) throw std::runtime_error(what);
}

// Runs `action` and returns the SQLSTATE of the DatabaseError it raised; empty when it raised none.
template <class F>
std::string sqlstate_of(F&& action, std::string* message = nullptr) {
    try {
        action();
    } catch (const DatabaseError& error) {
        if (message) *message = error.what();
        return error.sqlstate().empty() ? "?" : error.sqlstate();
    }
    return "";
}

// One item of a character in each table that keeps items. Plain SQL: the triggers are what is under test.
void inventory_row(Session& session, const std::string& character, int slot, const std::string& instance) {
    session.exec("insert into item.inventory_items (character_id, container, bag_slot, slot, instance_id, item_id,"
                 " variation_id) values ($1, 0, 0, $2::int, $3, 1, 0)", {character, std::to_string(slot), instance});
}
void warehouse_row(Session& session, const std::string& character, int slot, const std::string& instance) {
    session.exec("insert into item.warehouse_items (character_id, node_id, container_record, slot, instance_id,"
                 " item_id, variation_id) values ($1, 1, 1, $2::int, $3, 1, 0)",
                 {character, std::to_string(slot), instance});
}
void mule_row(Session& session, const std::string& character, int bag, const std::string& instance) {
    session.exec("insert into item.mule_cargo (character_id, mount_item_id, bag, instance_id, item_id, variation_id)"
                 " values ($1, 1, $2::smallint, $3, 1, 0)", {character, std::to_string(bag), instance});
}
// A part of a stabled vehicle (49): the vehicle's own row first, named after the instance so that two calls make two vehicles.
void part_row(Session& session, const std::string& character, const std::string& instance) {
    session.exec("insert into player.stabled_vehicles (vehicle_guid, character_id, vehicle_type, template_id, stabled_node, created_ticks)"
                 " values ($1, $2, 1, 1, 1, 1)", {"v" + instance, character});
    session.exec("insert into item.stabled_vehicle_parts (vehicle_guid, ordinal, slot, is_base, instance_id, item_id, variation_id)"
                 " values ($1, 0, 42, true, $2, 1, 0)", {"v" + instance, instance});
}
// A crate in a stabled vehicle's store (49).
void vehicle_crate_row(Session& session, const std::string& character, const std::string& instance) {
    session.exec("insert into player.stabled_vehicles (vehicle_guid, character_id, vehicle_type, template_id, stabled_node, created_ticks)"
                 " values ($1, $2, 1, 1, 1, 1)", {"c" + instance, character});
    session.exec("insert into item.stabled_vehicle_crates (vehicle_guid, slot, instance_id, item_id, variation_id) values ($1, 0, $2, 1, 0)", {"c" + instance, instance});
}

// Where the registry says `instance` is: its locations, comma-joined; empty when it is not registered.
std::string where_is(Database& database, const std::string& instance) {
    const auto rows = database.session().exec(
        "select coalesce(string_agg(location, ',' order by location), '') from item.instances where instance_id = $1",
        {instance});
    return rows.text(0, 0);
}

int64_t registered(Database& database) {
    return database.session().exec("select count(*) from item.instances").integer(0, 0);
}

// A ground pile of a character with one item in slot 0 (133 registers loot_pile_items).
void pile_row(Session& session, const std::string& pile, const std::string& character, const std::string& instance) {
    session.exec("insert into item.loot_piles (id, character_id, x, y, z, expires_at) values ($1, $2, 0, 0, 0, now() + interval '1 hour')", {pile, character});
    session.exec("insert into item.loot_pile_items (pile_id, slot, instance_id, item_id, variation_id, quantity, quality) values ($1, 0, $2, 1, 0, 1, 1)", {pile, instance});
}

// A crate lying on the ground (190): the world's, no owner. Its item column is a placeholder here, the registry only looks at instance_id.
void ground_row(Session& session, const std::string& instance) {
    session.exec("insert into item.ground_crates (instance_id, item, spawn_x, spawn_y, spawn_z, rest_x, rest_y, rest_z, expires_at)"
                 " values ($1, '{}'::jsonb, 0, 0, 0, 0, 0, 30, now() + interval '12 hours')", {instance});
}

void character(Database& database, const std::string& id) {
    auto session = database.session();
    session.exec("insert into characters (id) values ($1)", {id});
    session.exec("insert into item.inventories (character_id) values ($1)", {id});
}

}  // namespace

int main() {
    const char* url = std::getenv("AOC_DATABASE_URL");
    if (!url || !*url) {
        std::cout << "test_item_registry: skipped (set AOC_DATABASE_URL to run it)\n";
        return 0;
    }
    try {
        // ---- a fresh database: the triggers keep the registry in step ----
        {
            const aoc::test::OwnDatabase owned(url, "aoc_test_item_registry");
            Database database(owned.url());
            apply_schema(database);
            character(database, "ir-a");
            character(database, "ir-b");
            const std::string kX = "00000000000000000000000000000001", kY = "00000000000000000000000000000002",
                              kZ = "00000000000000000000000000000003", kV = "00000000000000000000000000000005";

            // An insert registers, an update of instance_id re-registers, a delete unregisters.
            {
                auto session = database.session();
                inventory_row(session, "ir-a", 0, kX);
                check(where_is(database, kX) == "item.inventory_items", "an inventory row registers its instance");
                session.exec("update item.inventory_items set instance_id = $1 where instance_id = $2", {kY, kX});
                check(where_is(database, kX).empty() && where_is(database, kY) == "item.inventory_items",
                      "an update of instance_id moves the registration");
                session.exec("update item.inventory_items set quantity = 2 where instance_id = $1", {kY});
                check(registered(database) == 1, "an update of another column changes nothing");
                session.exec("delete from item.inventory_items where instance_id = $1", {kY});
                check(registered(database) == 0, "a delete unregisters");
                warehouse_row(session, "ir-a", 0, kX);
                mule_row(session, "ir-a", 0, kZ);
                check(where_is(database, kX) == "item.warehouse_items" && where_is(database, kZ) == "item.mule_cargo",
                      "warehouse and mule rows register under their own table (48 attached the mule trigger)");
                part_row(session, "ir-a", kY);
                vehicle_crate_row(session, "ir-a", kV);
                check(where_is(database, kY) == "item.stabled_vehicle_parts" && where_is(database, kV) == "item.stabled_vehicle_crates",
                      "a stabled vehicle's part and crate register under their own table (49)");
                session.exec("delete from player.stabled_vehicles");
                check(where_is(database, kY).empty() && where_is(database, kV).empty(), "deleting the vehicles unregisters their parts and crates (the cascade)");
                session.exec("delete from characters where id = 'ir-a'");
                check(registered(database) == 0, "deleting a character cascades to the registry");
                session.exec("insert into characters (id) values ('ir-a')");
                session.exec("insert into item.inventories (character_id) values ('ir-a')");
                inventory_row(session, "ir-a", 0, kX);
                session.exec("truncate item.inventory_items");
                check(registered(database) == 0, "a truncate unregisters the table's rows");
                ground_row(session, kY);
                check(where_is(database, kY) == "item.ground_crates", "a crate on the ground registers under its own table (190)");
                session.exec("delete from item.ground_crates where instance_id = $1", {kY});
                check(registered(database) == 0, "taking it off the ground unregisters it");
                ground_row(session, kY);
                session.exec("truncate item.ground_crates");
                check(registered(database) == 0, "a truncate of the ground's crates unregisters them");
            }
            std::cout << "  [ok] inserts, updates of instance_id, deletes, cascades and truncates keep item.instances in step\n";

            // The same id in two tables in one transaction: accepted until COMMIT, refused there with 23505.
            const auto both_tables = [&](const std::string& first_table, const std::string& second_table) {
                auto session = database.session();
                Transaction transaction(session);
                const auto put = [&](const std::string& table) {
                    if (table == "inventory") inventory_row(session, "ir-b", 0, kX);
                    else if (table == "warehouse") warehouse_row(session, "ir-b", 0, kX);
                    else if (table == "part") part_row(session, "ir-b", kX);
                    else if (table == "crate") vehicle_crate_row(session, "ir-b", kX);
                    else if (table == "ground") ground_row(session, kX);
                    else mule_row(session, "ir-b", 0, kX);
                };
                put(first_table);
                put(second_table);
                transaction.commit();
            };
            for (const auto& [first, second] : std::vector<std::pair<std::string, std::string>>{
                     {"inventory", "warehouse"}, {"warehouse", "inventory"}, {"inventory", "mule"}, {"mule", "warehouse"},
                     {"inventory", "part"}, {"part", "mule"}, {"crate", "warehouse"}, {"part", "crate"},
                     // a vehicle's crate against every other place a crate can be, in BOTH orders of the two inserts (a crate in the bag and in a vehicle's store at once is what the crate transaction must never leave)
                     {"warehouse", "crate"}, {"inventory", "crate"}, {"crate", "inventory"}, {"mule", "crate"}, {"crate", "mule"}, {"crate", "part"},
                     // a crate on the ground against every other place, in both orders: the bag and the ground at once is what a drop or a pick-up must never leave at COMMIT
                     {"inventory", "ground"}, {"ground", "inventory"}, {"warehouse", "ground"}, {"ground", "warehouse"}, {"mule", "ground"}, {"ground", "mule"},
                     {"crate", "ground"}, {"ground", "crate"}, {"part", "ground"}, {"ground", "part"}}) {
                std::string message;
                check(sqlstate_of([&] { both_tables(first, second); }, &message) == "23505",
                      "the same id in " + first + " and " + second + " must fail at COMMIT with 23505");
                check(registered(database) == 0 &&
                          database.session().exec("select count(*) from item.inventory_items").integer(0, 0) == 0,
                      "the refused commit stored nothing (" + first + ", " + second + ")");
            }
            std::cout << "  [ok] the same id in two tables in one transaction fails at commit with 23505\n";

            // A move: delete here and insert there, or insert there and delete here, both pass.
            {
                auto session = database.session();
                inventory_row(session, "ir-b", 0, kX);
                {
                    Transaction transaction(session);
                    session.exec("delete from item.inventory_items where instance_id = $1", {kX});
                    warehouse_row(session, "ir-b", 0, kX);
                    transaction.commit();
                }
                check(where_is(database, kX) == "item.warehouse_items", "delete-then-insert moves the registration");
                {
                    Transaction transaction(session);
                    inventory_row(session, "ir-b", 0, kX);
                    session.exec("delete from item.warehouse_items where instance_id = $1", {kX});
                    transaction.commit();
                }
                check(where_is(database, kX) == "item.inventory_items", "insert-then-delete moves the registration back");
                {
                    Transaction transaction(session);
                    session.exec("delete from item.inventory_items where instance_id = $1", {kX});
                    mule_row(session, "ir-b", 0, kX);
                    transaction.commit();
                }
                check(where_is(database, kX) == "item.mule_cargo", "a move into a mule's bag passes too");
                session.exec("delete from item.mule_cargo");
                check(registered(database) == 0, "and the last delete empties the registry");
            }
            // A crate between a vehicle's store and the inventory, a warehouse tab or a mule's bag -- the move of the F store and of Pack Crates: delete here and insert there (the order
            // StabledVehicleStore::write_crates uses: it deletes the vehicle's rows, then inserts) or insert there and delete here; both pass at COMMIT, in both directions, and the registry follows.
            {
                auto session = database.session();
                session.exec("insert into player.stabled_vehicles (vehicle_guid, character_id, vehicle_type, template_id, stabled_node, created_ticks) values ('movers', 'ir-b', 1, 1, 1, 1)");
                const auto location = [](const std::string& table) {
                    return table == "inventory" ? "item.inventory_items" : table == "warehouse" ? "item.warehouse_items" : table == "mule" ? "item.mule_cargo" : "item.stabled_vehicle_crates";
                };
                const auto put = [&](const std::string& table) {
                    if (table == "inventory") inventory_row(session, "ir-b", 0, kX);
                    else if (table == "warehouse") warehouse_row(session, "ir-b", 0, kX);
                    else if (table == "mule") mule_row(session, "ir-b", 0, kX);
                    else session.exec("insert into item.stabled_vehicle_crates (vehicle_guid, slot, instance_id, item_id, variation_id) values ('movers', 0, $1, 1, 0)", {kX});
                };
                const auto drop = [&](const std::string& table) {
                    session.exec(std::string("delete from ") + location(table) + " where instance_id = $1", {kX});
                };
                for (const std::string other : {"inventory", "warehouse", "mule"}) {
                    put(other);
                    for (const bool delete_first : {true, false}) {
                        {
                            Transaction transaction(session);
                            if (delete_first) { drop(other); put("crate"); } else { put("crate"); drop(other); }
                            transaction.commit();
                        }
                        check(where_is(database, kX) == "item.stabled_vehicle_crates",
                              std::string("a crate moves from ") + other + " into a vehicle's store (" + (delete_first ? "delete, insert" : "insert, delete") + ")");
                        {
                            Transaction transaction(session);
                            if (delete_first) { drop("crate"); put(other); } else { put(other); drop("crate"); }
                            transaction.commit();
                        }
                        check(where_is(database, kX) == location(other),
                              std::string("and back out of it into ") + other + " (" + (delete_first ? "delete, insert" : "insert, delete") + ")");
                    }
                    drop(other);
                    check(registered(database) == 0, std::string("the last delete empties the registry (") + other + ")");
                }
                session.exec("delete from player.stabled_vehicles where vehicle_guid = 'movers'");
            }
            // A crate between the ground (190) and every place that holds one: a drop is a move from the bag (or the warehouse, a mule's bag, a vehicle's store) to the ground, a pick-up the move back, and a
            // crate lying there can be taken straight into a vehicle's store. In one transaction, delete here and insert there or the reverse; both pass at COMMIT, in both directions.
            {
                auto session = database.session();
                session.exec("insert into player.stabled_vehicles (vehicle_guid, character_id, vehicle_type, template_id, stabled_node, created_ticks) values ('groundmovers', 'ir-b', 1, 1, 1, 1)");
                const auto location = [](const std::string& table) {
                    return table == "inventory" ? "item.inventory_items" : table == "warehouse" ? "item.warehouse_items" : table == "mule" ? "item.mule_cargo"
                           : table == "ground" ? "item.ground_crates" : "item.stabled_vehicle_crates";
                };
                const auto put = [&](const std::string& table) {
                    if (table == "inventory") inventory_row(session, "ir-b", 0, kX);
                    else if (table == "warehouse") warehouse_row(session, "ir-b", 0, kX);
                    else if (table == "mule") mule_row(session, "ir-b", 0, kX);
                    else if (table == "ground") ground_row(session, kX);
                    else session.exec("insert into item.stabled_vehicle_crates (vehicle_guid, slot, instance_id, item_id, variation_id) values ('groundmovers', 0, $1, 1, 0)", {kX});
                };
                const auto drop = [&](const std::string& table) {
                    session.exec(std::string("delete from ") + location(table) + " where instance_id = $1", {kX});
                };
                for (const std::string other : {"inventory", "warehouse", "mule", "crate"}) {
                    put(other);
                    for (const bool delete_first : {true, false}) {
                        const std::string order = delete_first ? "delete, insert" : "insert, delete";
                        {
                            Transaction transaction(session);
                            if (delete_first) { drop(other); put("ground"); } else { put("ground"); drop(other); }
                            transaction.commit();
                        }
                        check(where_is(database, kX) == "item.ground_crates", "a crate goes from " + other + " to the ground (" + order + ")");
                        {
                            Transaction transaction(session);
                            if (delete_first) { drop("ground"); put(other); } else { put(other); drop("ground"); }
                            transaction.commit();
                        }
                        check(where_is(database, kX) == location(other), "and back from the ground to " + other + " (" + order + ")");
                    }
                    drop(other);
                    check(registered(database) == 0, "the last delete empties the registry (ground and " + other + ")");
                }
                // Ground to a vehicle's store and out again, with the ground as the place the crate starts from.
                put("ground");
                {
                    Transaction transaction(session);
                    drop("ground");
                    put("crate");
                    transaction.commit();
                }
                check(where_is(database, kX) == "item.stabled_vehicle_crates", "a crate on the ground goes into a vehicle's store");
                {
                    Transaction transaction(session);
                    put("ground");
                    drop("crate");
                    transaction.commit();
                }
                check(where_is(database, kX) == "item.ground_crates", "and a vehicle's crate goes out onto the ground");
                drop("ground");
                check(registered(database) == 0, "the last delete empties the registry (ground and vehicle)");
                session.exec("delete from player.stabled_vehicles where vehicle_guid = 'groundmovers'");
            }
            std::cout << "  [ok] a move inside one transaction passes in both orders\n";

            // The checked function still swaps and moves rows inside one inventory, and a second character
            // cannot take an instance another holds (the per-table unique answers first, immediately).
            {
                auto session = database.session();
                const auto items = [&](const std::string& a, const std::string& b) {
                    const auto item = [&](int slot, const std::string& id) {
                        return "{\"container\":0,\"bag_slot\":0,\"slot\":" + std::to_string(slot) + ",\"instance_id\":\"" +
                               id + "\",\"item_id\":1,\"variation_id\":0,\"quantity\":1,\"quality\":null,"
                               "\"durability\":null,\"creation_time\":null,\"crate_guid\":null,"
                               "\"node_purchased_from\":null}";
                    };
                    return "[" + item(0, a) + "," + item(1, b) + "]";
                };
                session.exec("select item.replace_inventory('ir-b', null, 'Fighter', 10, true, $1::jsonb)", {items(kX, kY)});
                session.exec("select item.replace_inventory('ir-b', null, 'Fighter', 10, true, $1::jsonb)", {items(kY, kX)});
                check(where_is(database, kX) == "item.inventory_items" && where_is(database, kY) == "item.inventory_items" &&
                          registered(database) == 2,
                      "a swap of two instances through replace_inventory keeps both registered once");
                check(sqlstate_of([&] {
                          database.session().exec(
                              "select item.replace_inventory('ir-a', null, 'Fighter', 10, true, $1::jsonb)",
                              {items(kX, kZ)});
                      }) == "23505",
                      "an instance another character holds is refused");
                check(registered(database) == 2, "and the refusal left the registry as it was");
            }
            std::cout << "  [ok] replace_inventory swaps stay registered once; a duplicate across characters is refused\n";
        }

        // ---- a database that holds items before 31: the backfill, and its refusal of a duplicate ----
        {
            const aoc::test::OwnDatabase owned(url, "aoc_test_item_registry_backfill", aoc::test::OwnDatabase::Mode::Empty);
            Database database(owned.url());
            std::vector<Migration> before;
            for (const auto& migration : migrations())
                if (migration_module_of(migration) == "core" &&
                    migration.version != 31 && migration.version != 33 && migration.version != 48 && migration.version != 49 && migration.version != 51 &&
                    migration.version != 61 && migration.version != 84 && migration.version != 86 && migration.version != 110 && migration.version != 111 && migration.version != 131 && migration.version < 133)
                    before.push_back(migration);  // 33 alters 31's functions (and the six-argument replace_inventory, which 84 replaces); 48, 49 and 61 register mule_cargo, the stabled vehicles' item tables and guild.storage_items; 51 alters 49's tables; 86 alters 48's, 49's and 61's and restates 84's replace_inventory; 131 redefines 84's trigger function, which 84 then could not create; 133 alters 84's ledger, restates 84's function and registers the loot piles through 31's function
            check(apply_schema(database, before) == 132, "the database stands at 132 before 133, with the registry prerequisites omitted");
            check(database.session().exec("select to_regclass('item.instances') is null").boolean(0, 0),
                  "item.instances does not exist yet");
            character(database, "ir-a");
            const std::string kX = "00000000000000000000000000000001", kY = "00000000000000000000000000000002",
                              kZ = "00000000000000000000000000000003", kW = "00000000000000000000000000000004";
            {
                auto session = database.session();
                inventory_row(session, "ir-a", 0, kX);
                warehouse_row(session, "ir-a", 0, kX);  // the same instance in two tables: allowed before 31
                mule_row(session, "ir-a", 0, kY);
            }
            std::string message;
            check(sqlstate_of([&] { apply_schema(database); }, &message) == "23505",
                  "a cross-table duplicate stops the migration with 23505");
            check(message.find(kX) != std::string::npos && message.find("item.warehouse_items") != std::string::npos,
                  "and the message names the instance and the tables: " + message);
            check(database.session().exec("select count(*) from schema_version where version in (31, 48, 49, 51, 61)").integer(0, 0) == 0 &&
                      database.session().exec("select to_regclass('item.instances') is null").boolean(0, 0),
                  "the refused migration left nothing behind: no version, no registry");
            // The operator resolves the duplicate. A mule's bag and the warehouse still hold one id: refused too.
            database.session().exec("delete from item.warehouse_items where instance_id = $1", {kX});
            {
                auto session = database.session();
                warehouse_row(session, "ir-a", 2, kZ);
                mule_row(session, "ir-a", 1, kZ);
            }
            check(sqlstate_of([&] { apply_schema(database); }, &message) == "23505" && message.find(kZ) != std::string::npos,
                  "a crate in a mule's bag and the warehouse is refused: " + message);
            database.session().exec("delete from item.warehouse_items where instance_id = $1", {kZ});
            database.session().exec("delete from item.mule_cargo where instance_id = $1", {kZ});
            // A crate in a mule's bag AND the inventory is the old two-step move's crash leftover: the inventory wins.
            {
                auto session = database.session();
                inventory_row(session, "ir-a", 3, kW);
                mule_row(session, "ir-a", 1, kW);
            }
            check(apply_schema(database) == 233, "after the duplicates are gone, the leftover is settled and every omitted migration through 233 applies");
            check(where_is(database, kW) == "item.inventory_items" &&
                      database.session().exec("select count(*) from item.mule_cargo where instance_id = $1", {kW}).integer(0, 0) == 0,
                  "the inventory copy of a crate also in a mule's bag is kept, the bag's row is deleted");
            check(where_is(database, kX) == "item.inventory_items" && where_is(database, kY) == "item.mule_cargo" &&
                      registered(database) == 3,
                  "the backfill registers the inventory and the mule rows under their tables");
            check(sqlstate_of([&] {
                      auto session = database.session();
                      Transaction transaction(session);
                      warehouse_row(session, "ir-a", 1, kY);
                      transaction.commit();
                  }) == "23505",
                  "after the backfill, an instance a mule holds cannot also enter the warehouse");
            check(apply_schema(database) == 233 && registered(database) == 3, "applying again changes nothing");
            // 190 under another number, as a round database that ran it before a renumbering meets it: the table is there, a crate lies in it, and the migration runs again over both.
            const std::string kGround = "00000000000000000000000000000006";
            {
                auto session = database.session();
                ground_row(session, kGround);
                session.exec("delete from schema_version where version = 190");
            }
            check(apply_schema(database) == 233 && where_is(database, kGround) == "item.ground_crates" && registered(database) == 4,
                  "190 run again over a database that has its table and a crate on the ground changes nothing");
        }
        std::cout << "  [ok] the backfill registers existing rows and refuses an existing duplicate\n";

        // ---- 49 is a gap below the highest version: a database already at 74 without it still gets the stabled vehicles' tables ----
        {
            const aoc::test::OwnDatabase owned(url, "aoc_test_item_registry_gap49", aoc::test::OwnDatabase::Mode::Empty);
            Database database(owned.url());
            std::vector<Migration> without_49;  // and without 51 and 86, which alter 49's two item tables, and 133, which restates 86's function
            for (const auto& migration : migrations())
                if (migration_module_of(migration) == "core" &&
                    migration.version != 49 && migration.version != 51 && migration.version != 86 && migration.version < 133) without_49.push_back(migration);
            check(apply_schema(database, without_49) == 132, "the database stands at 132 without 49 (and 51, 86 and 133)");
            check(database.session().exec("select to_regclass('player.stabled_vehicles') is null").boolean(0, 0),
                  "the stabled vehicles' table does not exist at 112 without 49");
            check(apply_schema(database) == 233, "the full list still ends at 233");
            check(database.session().exec("select count(*) from schema_version where version in (49, 51)").integer(0, 0) == 2 &&
                      !database.session().exec("select to_regclass('item.stabled_vehicle_parts') is null").boolean(0, 0) &&
                      !database.session().exec("select to_regclass('item.stabled_vehicle_crates') is null").boolean(0, 0),
                  "49 ran below the recorded maximum and created the stabled vehicles' tables, and 51 after it");
        }
        std::cout << "  [ok] 49 fills its gap on a database that is already at 74\n";

        // ---- 133 puts the loot pile items under the registry: a take that empties a slot hands the bag the pile's own id ----
        {
            const aoc::test::OwnDatabase owned(url, "aoc_test_item_registry_piles", aoc::test::OwnDatabase::Mode::Empty);
            Database database(owned.url());
            std::vector<Migration> before;
            for (const auto& migration : migrations())
                if (migration_module_of(migration) == "core" && migration.version < 133) before.push_back(migration);
            check(apply_schema(database, before) == 132, "the database stands at 132 without 133");
            character(database, "ir-a");
            const std::string kX = "00000000000000000000000000000001", kY = "00000000000000000000000000000002",
                              kZ = "00000000000000000000000000000003";
            {
                auto session = database.session();
                pile_row(session, "pile-1", "ir-a", kX);
                inventory_row(session, "ir-a", 0, kX);  // the same id in a pile and a bag: nothing registered the pile before 133
            }
            std::string message;
            check(sqlstate_of([&] { apply_schema(database); }, &message) == "23505" && message.find(kX) != std::string::npos,
                  "the backfill refuses a pile item whose id a bag holds: " + message);
            check(database.session().exec("select count(*) from schema_version where version = 133").integer(0, 0) == 0,
                  "the refused 133 left no version");
            database.session().exec("delete from item.inventory_items");
            check(apply_schema(database) == 233 && where_is(database, kX) == "item.loot_pile_items",
                  "133 backfills the pile items under their table");
            std::cout << "  [ok] 133 backfills the loot pile items and refuses an id a bag holds as well\n";

            // Triggers keep it in step: an insert registers, an expiry delete and the cascade unregister.
            {
                auto session = database.session();
                pile_row(session, "pile-2", "ir-a", kY);
                check(where_is(database, kY) == "item.loot_pile_items", "a new pile item registers");
                session.exec("delete from item.loot_piles where id = 'pile-2'");
                check(where_is(database, kY).empty(), "deleting the pile unregisters its items (the cascade)");
            }
            // The same id in a pile and a bag at COMMIT is refused...
            check(sqlstate_of([&] {
                      auto session = database.session();
                      Transaction transaction(session);
                      pile_row(session, "pile-3", "ir-a", kZ);
                      inventory_row(session, "ir-a", 1, kZ);
                      transaction.commit();
                  }) == "23505",
                  "an id in a pile and a bag at commit is refused");
            // ...and the take, which deletes the pile row in the transaction that puts the id in the bag, commits.
            {
                auto session = database.session();
                pile_row(session, "pile-3", "ir-a", kZ);
                Transaction transaction(session);
                inventory_row(session, "ir-a", 1, kZ);
                session.exec("delete from item.loot_pile_items where pile_id = 'pile-3' and slot = 0");
                transaction.commit();
            }
            check(where_is(database, kZ) == "item.inventory_items", "a pile take in one transaction hands the bag the pile's id");
            std::cout << "  [ok] a pile item is registered; its id may move into a bag in the transaction that deletes the pile row\n";
        }
        std::cout << "test_item_registry: ok\n";
    } catch (const std::exception& error) {
        std::cerr << "test_item_registry: FAILED: " << error.what() << "\n";
        return 1;
    }
    return 0;
}
