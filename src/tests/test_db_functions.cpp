// The database functions of migration 30 (docs/persistence.md "Database functions"), called as SQL:
// economy.adjust keeps a balance at or above zero and adds concurrent writers up, and item.replace_inventory applies
// the difference between the stored set and the new one under a revision check. The C++ callers of both
// (WalletStore::adjust, PostgresInventoryRepository) are tested in test_atomic_purchase.
//
// Needs the operator's database: set AOC_DATABASE_URL to run it. It works in a database of its own
// (aoc::test::OwnDatabase, pg_test_schema.h). Every check throws rather than assert()s, so a failed one still leaves
// through OwnDatabase's destructor, which drops the database.
#include "tests/pg_test_schema.h"
#include "storage/postgres/schema.h"

#include <atomic>
#include <cstdlib>
#include <exception>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

using namespace aoc::storage::pg;

namespace {

constexpr const char* kCopper = "6133267562186350592";  // CurrencyDef Copper 0x5429e4107d6e0000

void check(bool condition, const std::string& what) {
    if (!condition) throw std::runtime_error(what);
}

// Runs `action` and returns the SQLSTATE of the DatabaseError it raised; empty when it raised none.
template <class F>
std::string sqlstate_of(F&& action) {
    try {
        action();
    } catch (const DatabaseError& error) {
        return error.sqlstate().empty() ? "?" : error.sqlstate();
    }
    return "";
}

int64_t adjust(Database& database, const std::string& character, const std::string& delta) {
    return database.session()
        .exec("select economy.adjust($1, $2::bigint, $3::bigint, 'gm_give', 'system', null, 'test')", {character, kCopper, delta})
        .integer(0, 0);
}

std::string balance(Database& database, const std::string& character) {
    const auto rows = database.session().exec(
        "select amount from character_currencies where character_id = $1 and currency_def = $2::bigint",
        {character, kCopper});
    return rows.empty() ? "none" : rows.text(0, 0);
}

// One row of the p_items array. Instance ids and item ids are digits and letters, so nothing needs escaping.
std::string row(int container, int bag_slot, int slot, const std::string& instance, int quantity,
                const std::string& item_id = "6133267562186350592", int enchantment = -1) {
    return "{\"container\":" + std::to_string(container) + ",\"bag_slot\":" + std::to_string(bag_slot) +
           ",\"slot\":" + std::to_string(slot) + ",\"instance_id\":\"" + instance + "\",\"item_id\":" + item_id +
           ",\"variation_id\":0,\"quantity\":" + std::to_string(quantity) + ",\"quality\":null,\"durability\":null," +
           "\"creation_time\":null,\"crate_guid\":null,\"node_purchased_from\":null" +
           (enchantment < 0 ? "" : ",\"enchantment\":" + std::to_string(enchantment)) + "}";
}

std::string items(const std::vector<std::string>& rows) {
    std::string out = "[";
    for (const auto& r : rows) out += (out.size() > 1 ? "," : "") + r;
    return out + "]";
}

// replace_inventory with a revision to expect ("" = NULL, no check); returns the new revision.
int64_t replace(Database& database, const std::string& character, const std::string& expected,
                const std::vector<std::string>& rows) {
    Parameters parameters{character, expected.empty() ? Parameter{} : Parameter{expected}, "Fighter", "30", "true",
                          items(rows)};
    return database.session()
        .exec("select item.replace_inventory($1, $2::bigint, $3, $4::integer, $5::boolean, $6::jsonb)", parameters)
        .integer(0, 0);
}

int64_t revision(Database& database, const std::string& character) {
    return database.session().exec("select revision from inventories where character_id = $1", {character})
        .integer(0, 0);
}

// "ctid xmin" of one slot's row, which changes whenever the row is rewritten.
std::string version_of(Database& database, const std::string& character, int slot) {
    const auto rows = database.session().exec(
        "select ctid::text || ' ' || xmin::text from inventory_items where character_id = $1 and slot = $2",
        {character, std::to_string(slot)});
    return rows.empty() ? "none" : rows.text(0, 0);
}

std::string quantities(Database& database, const std::string& character) {
    const auto rows = database.session().exec(
        "select slot, instance_id, quantity from inventory_items where character_id = $1 order by slot", {character});
    std::string out;
    for (int i = 0; i < rows.rows(); ++i)
        out += rows.text(i, 0) + ":" + rows.text(i, 1) + "x" + rows.text(i, 2) + (i + 1 < rows.rows() ? " " : "");
    return out;
}

}  // namespace

int main() {
    const char* url = std::getenv("AOC_DATABASE_URL");
    if (!url || !*url) {
        std::cout << "test_db_functions: skipped (set AOC_DATABASE_URL to run it)\n";
        return 0;
    }
    try {
        // A database that already ran every other migration, as a live one has, takes 30 and keeps its rows.
        {
            const aoc::test::OwnDatabase upgraded(url, "aoc_test_db_functions_upgrade", aoc::test::OwnDatabase::Mode::Empty);
            Database live(upgraded.url());
            // 32 redefines 30's replace_inventory, 33 alters both and 59 (the playtest line's custom data) redefines
            // replace_inventory again, so they wait for 30 too: 59 before 30 would make the function early, and 30 after
            // 59 would put back one without custom_data. 84 (the item ledger) drops the six-argument function and
            // makes the seven-argument one, and 86 (the enchantment level) restates that one, so both wait as well. 131 (the money
            // ledger) drops economy.adjust and reuses the trigger function of 84, so it waits for them, and 133 (the item ledger's reasons) alters 84's table, as 134 does 133's list.
            // 138 (a buy order's reserve) restates 131's money_ledger reason check, so it waits for 131.
            // 148 (the warehouse functions) names warehouse_items.enchantment, which 86 adds, so it waits for 86.
            // 151 (the stabled vehicle functions) names stabled_vehicle_parts.enchantment and crates.enchantment, which 86 adds, so it waits for 86 as well.
            // 153 (the mule cargo and loot pile functions) names mule_cargo.enchantment (86) and loot_piles.kind (136), so it waits for both.
            // 158 and 182 (indexes on economy.money_ledger) need the table 131 makes, so they wait for 131.
            // 161 (the guild storage functions) names storage_items.custom_data (59) and enchantment (86), so it waits for both.
            // 164 (the argument guards) restates 153's item.loot_pile_item_set_quantity, which 153 then could not create, so it waits for 153.
            // 168 (the buy order functions) names buy_orders.reserved (138) and calls 131's node.adjust_copper, so it waits for both.
            // 205 (a node's building maintenance) widens 131's money_ledger reason check and calls 131's node.adjust_copper, so it waits for 131.
            // 192 restates 168's node.buy_orders_open and node.buy_orders_sweep (168's plain create would then fail), so it waits for 168.
            // 218 (quality corrections) restates 136's ledger reason check on 84's table, so it waits for both.
            std::vector<Migration> without_30;
            for (const auto& migration : migrations())
                if (migration.version != 30 && migration.version != 32 && migration.version != 33 && migration.version != 59 &&
                    migration.version != 84 && migration.version != 86 && migration.version != 131 && migration.version != 133 && migration.version != 136 &&
                    migration.version != 138 && migration.version != 148 && migration.version != 151 && migration.version != 153 && migration.version != 158 &&
                    migration.version != 161 && migration.version != 164 && migration.version != 168 && migration.version != 182 &&
                    migration.version != 192 && migration.version != 205 && migration.version != 218 && migration.version != 220)
                    without_30.push_back(migration);
            apply_schema(live, without_30);
            check(live.session().exec("select count(*) from pg_proc where proname in ('adjust', 'replace_inventory')")
                          .integer(0, 0) == 0,
                  "the functions do not exist before 30");
            live.session().exec("insert into characters (id) values ('old')");
            live.session().exec("insert into inventories (character_id, class_name, backpack_capacity,"
                                " starting_equipment_granted, revision) values ('old', 'Fighter', 30, true, 7)");
            live.session().exec("insert into inventory_items (character_id, container, bag_slot, slot, instance_id,"
                                " item_id, variation_id, quantity) values ('old', 0, 0, 0,"
                                " '00000000000000000000000000000a01', 6133267562186350592, 0, 5)");
            live.session().exec("insert into character_currencies (character_id, currency_def, amount)"
                                " values ('old', 6133267562186350592, 50)");
            const auto version = apply_schema(live);
            check(version == 233, "apply_schema ends at 233, got " + std::to_string(version));
            check(live.session().exec("select count(distinct (n.nspname, p.proname)) from pg_proc p join pg_namespace n on n.oid = p.pronamespace"
                                      " where (n.nspname, p.proname) in (('economy', 'adjust'), ('item', 'replace_inventory'))")
                          .integer(0, 0) == 2,
                  "30 creates both functions in their schemas");
            check(live.session().exec("select count(*) from pg_proc p join pg_namespace n on n.oid = p.pronamespace"
                                      " where n.nspname = 'item' and p.proname = 'replace_inventory'"
                                      " and p.prosrc like '%custom_data%' and p.prosecdef")
                          .integer(0, 0) == 1,
                  "59 and 84, after 30, 32 and 33, leave one replace_inventory with custom_data and its owner's rights");
            check(adjust(live, "old", "-20") == 30 && balance(live, "old") == "30", "adjust on a migrated balance");
            const auto untouched = version_of(live, "old", 0);
            check(replace(live, "old", "7", {row(0, 0, 0, "00000000000000000000000000000a01", 5)}) == 8,
                  "a stored revision 7 is accepted");
            check(version_of(live, "old", 0) == untouched, "the migrated row, unchanged, is not rewritten");
            std::cout << "  [ok] migration 30 on a database that holds 1-29, 31, 34-49, 51, 56-58 and 60-74 (then takes 30, 32, 33 and 59) keeps its rows and works\n";
        }

        const aoc::test::OwnDatabase owned(url, "aoc_test_db_functions");
        Database database(owned.url(), 4);
        apply_schema(database);
        for (const char* id : {"anna", "bert", "cora", "dina"})
            database.session().exec("insert into characters (id) values ($1)", {id});

        // ---- economy.adjust ------------------------------------------------------------------------------------
        // A credit creates the row, a debit within the balance moves it, the new balance comes back.
        check(balance(database, "anna") == "none", "anna starts without a row");
        check(adjust(database, "anna", "100") == 100 && balance(database, "anna") == "100", "a credit creates the row");
        check(adjust(database, "anna", "-30") == 70, "a debit within the balance");
        check(adjust(database, "anna", "0") == 70, "a zero delta changes nothing");
        // Going below zero raises AR001 and leaves the balance as it was.
        check(sqlstate_of([&] { adjust(database, "anna", "-71"); }) == kInsufficientFunds,
              "a debit past the balance raises AR001");
        check(balance(database, "anna") == "70", "a refused debit leaves the balance unchanged");
        check(adjust(database, "anna", "-70") == 0 && balance(database, "anna") == "0",
              "spending to exactly zero is allowed and keeps the row");
        // A debit from a character with no row is a debit from nothing: AR001, and no row appears.
        check(sqlstate_of([&] { adjust(database, "bert", "-1"); }) == kInsufficientFunds, "a debit without a row");
        check(balance(database, "bert") == "none", "a refused debit creates no row");
        // An unknown character is the foreign key's, not ours.
        check(sqlstate_of([&] { adjust(database, "nobody", "5"); }) == "23503", "an unknown character raises 23503");
        std::cout << "  [ok] adjust: credit, debit, AR001 leaves the balance, no row from a refused debit\n";

        // Two sessions adjusting at once add up. Credits: 200 x 3 and 200 x 5 on top of 0.
        {
            std::thread a([&] { for (int i = 0; i < 200; ++i) adjust(database, "cora", "3"); });
            std::thread b([&] { for (int i = 0; i < 200; ++i) adjust(database, "cora", "5"); });
            a.join();
            b.join();
            check(balance(database, "cora") == "1600", "concurrent credits sum to " + balance(database, "cora"));
        }
        // And no overspend: 100 copper, two writers each trying to take 1 a hundred times; exactly 100 succeed.
        {
            adjust(database, "dina", "100");
            std::atomic<int> taken{0}, refused{0};
            const auto worker = [&] {
                for (int i = 0; i < 100; ++i) {
                    const auto state = sqlstate_of([&] { adjust(database, "dina", "-1"); });
                    if (state.empty()) ++taken;
                    else if (state == kInsufficientFunds) ++refused;
                    else throw std::runtime_error("unexpected SQLSTATE " + state);
                }
            };
            std::thread a(worker), b(worker);
            a.join();
            b.join();
            check(taken == 100 && refused == 100 && balance(database, "dina") == "0",
                  "concurrent debits: taken " + std::to_string(taken) + ", refused " + std::to_string(refused) +
                      ", left " + balance(database, "dina"));
        }
        std::cout << "  [ok] adjust: two sessions sum correctly and never overspend\n";

        // ---- item.replace_inventory ----------------------------------------------------------------------------
        const std::string a1 = "00000000000000000000000000000a01", a2 = "00000000000000000000000000000a02",
                          a3 = "00000000000000000000000000000a03", b1 = "00000000000000000000000000000b01";
        check(replace(database, "anna", "0", {row(0, 0, 0, a1, 5), row(0, 0, 1, a2, 7)}) == 1,
              "a first save (no header yet, expected 0) returns revision 1");
        check(quantities(database, "anna") == "0:" + a1 + "x5 1:" + a2 + "x7", "the first save stores the set");

        // Diff: slot 0 is unchanged, slot 1's quantity changed, slot 2 is new. Slot 0's row is not rewritten.
        const auto untouched = version_of(database, "anna", 0);
        const auto changed = version_of(database, "anna", 1);
        check(replace(database, "anna", "1", {row(0, 0, 0, a1, 5), row(0, 0, 1, a2, 8), row(0, 0, 2, a3, 1)}) == 2,
              "the second save returns revision 2");
        check(version_of(database, "anna", 0) == untouched, "an unchanged row keeps its ctid and xmin");
        check(version_of(database, "anna", 1) != changed, "a changed row is rewritten");
        check(quantities(database, "anna") == "0:" + a1 + "x5 1:" + a2 + "x8 2:" + a3 + "x1", "the diff is applied");
        // The same set again: nothing is rewritten, the revision still moves.
        const auto still = version_of(database, "anna", 1);
        check(replace(database, "anna", "2", {row(0, 0, 0, a1, 5), row(0, 0, 1, a2, 8), row(0, 0, 2, a3, 1)}) == 3,
              "an identical set returns revision 3");
        check(version_of(database, "anna", 0) == untouched && version_of(database, "anna", 1) == still,
              "an identical set rewrites no row");
        // A row that left is deleted; a swap of two instances between slots does not trip unique(instance_id).
        check(replace(database, "anna", "3", {row(0, 0, 0, a2, 8), row(0, 0, 1, a1, 5)}) == 4, "a swap");
        check(quantities(database, "anna") == "0:" + a2 + "x8 1:" + a1 + "x5", "the swap and the removal of slot 2");
        // An instance that moves slot keeps its identity; the same call may hand the old slot to another instance.
        check(replace(database, "anna", "4", {row(0, 0, 5, a2, 8), row(0, 0, 0, a3, 2), row(1, 0, 9, a1, 5)}) == 5, "moves");
        check(quantities(database, "anna") == "0:" + a3 + "x2 5:" + a2 + "x8 9:" + a1 + "x5", "moved rows");
        // An empty set empties the inventory but keeps the header and moves the revision.
        check(replace(database, "anna", "5", {}) == 6 && quantities(database, "anna").empty(), "an empty set");
        std::cout << "  [ok] replace_inventory: an unchanged row keeps its ctid and xmin, swaps and moves work\n";

        // A stale revision raises AR002 and changes nothing.
        check(replace(database, "anna", "6", {row(0, 0, 0, a1, 1)}) == 7, "setup");
        check(sqlstate_of([&] { replace(database, "anna", "6", {row(0, 0, 0, a1, 99)}); }) == kStaleRevision,
              "a stale revision raises AR002");
        check(revision(database, "anna") == 7 && quantities(database, "anna") == "0:" + a1 + "x1",
              "a stale save changes neither the revision nor the rows");
        check(sqlstate_of([&] { replace(database, "bert", "3", {row(0, 0, 0, b1, 1)}); }) == kStaleRevision,
              "a first save expecting a revision other than 0 raises AR002");
        check(database.session().exec("select 1 from inventories where character_id = 'bert'").empty(),
              "a refused first save leaves no header");
        // NULL skips the check (the importer).
        check(replace(database, "anna", "", {row(0, 0, 0, a1, 2)}) == 8, "NULL expected skips the check");
        std::cout << "  [ok] replace_inventory: a stale revision raises AR002 and changes nothing\n";

        // An instance id is unique across characters: 23505, and the failed save changes nothing of its own.
        replace(database, "bert", "0", {row(0, 0, 0, b1, 1)});
        check(sqlstate_of([&] { replace(database, "anna", "8", {row(0, 0, 0, a1, 2), row(0, 0, 1, b1, 1)}); }) == "23505",
              "an instance held by another character raises 23505");
        check(revision(database, "anna") == 8 && quantities(database, "anna") == "0:" + a1 + "x2",
              "the failed save rolled back its header and rows");
        check(sqlstate_of([&] { replace(database, "anna", "8", {row(0, 0, 0, a1, 2), row(0, 0, 1, a1, 2)}); }) == "23505",
              "one instance twice in a set raises 23505");
        check(sqlstate_of([&] { replace(database, "nobody", "0", {}); }) == "23503", "an unknown character raises 23503");
        std::cout << "  [ok] replace_inventory: a duplicate instance id raises 23505\n";

        // Two writers that loaded the same revision: exactly one wins.
        {
            std::atomic<int> won{0}, stale{0};
            const auto writer = [&](int quantity) {
                const auto state = sqlstate_of([&] { replace(database, "bert", "1", {row(0, 0, 0, b1, quantity)}); });
                if (state.empty()) ++won;
                else if (state == kStaleRevision) ++stale;
                else throw std::runtime_error("unexpected SQLSTATE " + state);
            };
            std::thread a(writer, 10), b(writer, 20);
            a.join();
            b.join();
            check(won == 1 && stale == 1 && revision(database, "bert") == 2, "one of two writers on revision 1 wins");
        }
        std::cout << "  [ok] replace_inventory: of two writers on one revision exactly one wins\n";
        // Migration 86 accepts an explicit level and defaults an older document to zero.
        check(replace(database, "anna", "8", {row(0, 0, 0, a1, 2, "6133267562186350592", 7)}) == 9,
              "replace_inventory accepts an enchantment");
        check(database.session().exec("select enchantment from item.inventory_items where character_id = 'anna'").integer(0, 0) == 7,
              "the stored row keeps level 7");
        check(replace(database, "anna", "9", {row(0, 0, 0, a1, 2)}) == 10,
              "replace_inventory accepts a document without enchantment");
        check(database.session().exec("select enchantment from item.inventory_items where character_id = 'anna'").integer(0, 0) == 0,
              "a missing enchantment stores zero");
        std::cout << "test_db_functions: ok\n";
    } catch (const std::exception& error) {
        std::cerr << "test_db_functions: FAILED: " << error.what() << "\n";
        return 1;
    }
    return 0;
}
