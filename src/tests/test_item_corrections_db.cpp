// An operator's quality correction (migration 218, docs/item-ledger.md "Corrections"): item.correction_begin opens a transaction, correction_stage
// stages instances (the same values again are a no-op, other values 23505), correction_apply changes every staged instance still held at its
// quality_before wherever it is held -- a backpack (the holder's revision moves), a warehouse, a marketplace listing (its node's header version
// moves), a ship's installed components -- and books one gm_quality_correction ledger row each, chained to the instance's row before it; the rest
// are skipped as changed or gone. An action bar slot showing a corrected instance follows it. A second apply changes nothing, a staged instance
// after it is 55000, and correction_revert undoes it as a new correction (reverts_id) that skips what moved on since. The ledger's CHECK ties the
// reason to correction_id.
//
// Needs the operator's database: set AOC_DATABASE_URL to run it. It works in a database of its own (aoc::test::OwnDatabase, pg_test_schema.h).
// Every check throws, so a failed one still leaves through OwnDatabase's destructor, which drops the database.
#include "tests/pg_test_schema.h"
#include "storage/postgres/schema.h"

#include <cstdint>
#include <cstdlib>
#include <exception>
#include <iostream>
#include <stdexcept>
#include <string>

using namespace aoc::storage::pg;

namespace {

constexpr const char* kItem = "6064628793932710078";  // 0x5429e3c19cf700be, Armorsmithing_T1_Armor_2ndSwordDivision_Head's output (to-correct.tsv)
constexpr const char* kNode = "6064630615668555776";
constexpr const char* kA = "04bfd9d1f55f66373084c6f1e9b74a5f";  // anna's backpack, q30
constexpr const char* kB = "7e2a66829a0ea485ac76e71747f5344d";  // anna's backpack, q30, staged as if it were 31: changed
constexpr const char* kC = "d4a717fa469befa6de201dddb5dcc6d4";  // held nowhere: gone
constexpr const char* kW = "8f92c8ae49725bd72966399f103180f1";  // bert's warehouse, q20
constexpr const char* kM = "576cdd45b8268ca16081f9133b564151";  // bert's marketplace listing, q40
constexpr const char* kS = "726d0b15523123f85c4d4d2f50121a51";  // a component installed in anna's ship, q12

void check(bool condition, const std::string& what) {
    if (!condition) throw std::runtime_error(what);
}

template <class F>
std::string sqlstate_of(F&& action) {
    try {
        action();
    } catch (const DatabaseError& error) {
        return error.sqlstate().empty() ? "?" : error.sqlstate();
    }
    return "";
}

int64_t count(Database& database, const std::string& statement, const Parameters& values = {}) {
    return database.session().exec(statement, values).integer(0, 0);
}

std::string text(Database& database, const std::string& statement, const Parameters& values = {}) {
    return database.session().exec(statement, values).text(0, 0);
}

std::string item_record(int slot, const char* instance, int quality) {
    return std::string("{\"container\":0,\"bag_slot\":0,\"slot\":") + std::to_string(slot) + ",\"instance_id\":\"" + instance + "\",\"item_id\":" + kItem +
           ",\"variation_id\":0,\"quantity\":1,\"quality\":" + std::to_string(quality) + ",\"durability\":100,\"creation_time\":1}";
}

// The action bar's spelling of an item guid: the instance id's four words of eight hex digits, in decimal (CharacterGuidCodec::parse,
// CharacterStateStore::guid_to_text).
std::string guid_words(const std::string& instance) {
    std::string out;
    for (size_t word = 0; word < 4; ++word) out += (word ? "-" : "") + std::to_string(std::stoul(instance.substr(word * 8, 8), nullptr, 16));
    return out;
}

std::string quality_of(Database& database, const std::string& table, const char* instance) {
    return text(database, "select coalesce(quality::text, 'null') from " + table + " where instance_id = $1", {instance});
}

std::string ship_quality(Database& database) {
    return text(database, "select e->>'quality' from item.stabled_ships s, jsonb_array_elements(s.components) e where e->>'instance_id' = $1", {kS});
}

// "applied changed gone" of item.correction_apply.
std::string apply(Database& database, int64_t correction) {
    const auto row = database.session().exec("select * from item.correction_apply($1)", {std::to_string(correction)});
    return row.text(0, 0) + " " + row.text(0, 1) + " " + row.text(0, 2);
}

bool stage(Database& database, int64_t correction, const char* instance, int before, int after, const char* note = "") {
    return database.session()
        .exec("select item.correction_stage($1, $2, $3::numeric, $4, $5, 3::smallint, 2::smallint, 733620, $6)",
              {std::to_string(correction), instance, kItem, std::to_string(before), std::to_string(after), note})
        .boolean(0, 0);
}

}  // namespace

int main() {
    const char* url = std::getenv("AOC_DATABASE_URL");
    if (!url || !*url) {
        std::cout << "test_item_corrections_db: skipped (set AOC_DATABASE_URL to run it)\n";
        return 0;
    }
    try {
        const aoc::test::OwnDatabase own(url, "aoc_test_item_corrections_db");
        Database database(own.url());
        check(apply_schema(database) == 233, "apply_schema ends at 233");

        // ---- the holdings: anna's backpack through the save the server makes (a ledger row each), bert's warehouse and listing, anna's ship and bar ----
        for (const char* id : {"anna", "bert"})
            database.session().exec("insert into player.characters (id, name, class_name, level) values ($1, $1, 'Fighter', 10)", {id});
        database.session().exec("select item.replace_inventory('anna', 0, 'Fighter', 30, false, $1::jsonb, 'craft', null)",
                                {"[" + item_record(0, kA, 30) + "," + item_record(1, kB, 30) + "]"});
        database.session().exec("insert into item.warehouse_items (character_id, node_id, container_record, slot, instance_id, item_id, variation_id, quality)"
                                " values ('bert', $1::numeric, 1, 0, $2, $3::numeric, 0, 20)",
                                {kNode, kW, kItem});
        database.session().exec("insert into node.marketplace_listings (id, node_guid, seller_id, instance_id, item_id, variation_id, quantity, quality,"
                                " item_name, price_per_unit, issued_at, expires_at) values ($1, $2::numeric, 'bert', $1, $3::numeric, 0, 1, 40, 'Head', 100, 1, 2)",
                                {kM, kNode, kItem});
        database.session().exec("insert into item.stabled_ships (vehicle_guid, character_id, template_id, home_node, components, created_at, updated_at)"
                                " values ('ship-1', 'anna', 1, $1::numeric, $2::jsonb, 1, 1)",
                                {kNode, std::string("[{\"slot\":0,\"base\":true,\"instance_id\":\"other\",\"item_id\":\"0x1\",\"variation_id\":\"0x0\",\"quantity\":1,\"quality\":12},"
                                                    "{\"slot\":1,\"base\":false,\"instance_id\":\"") + kS + "\",\"item_id\":\"0x5429e3c19cf700be\","
                                                    "\"variation_id\":\"0x0\",\"quantity\":1,\"enchantment\":0,\"quality\":12}]"});
        database.session().exec("insert into player.character_actionbar (character_id, bank, slot, item, item_guid, rarity, quality)"
                                " values ('anna', 0, 3, $1::numeric, $2, 3, 30)",
                                {kItem, guid_words(kA)});
        const auto revision = count(database, "select revision from item.inventories where character_id = 'anna'");
        const auto a_trail = count(database, "select max(id) from item.ledger_entries where instance_id = $1", {kA});
        check(a_trail > 0, "the save booked anna's backpack");
        check(text(database, "select item.hex_id('0x5429e3c19cf700be')::text") == kItem && text(database, "select item.hex_id('0x0')::text") == "0" &&
                  text(database, "select item.hex_id('0xFFFFFFFFFFFFFFFF')::text") == "18446744073709551615",
              "item.hex_id reads item_json's ids, the unsigned top included");

        // ---- staging ----
        const auto correction = count(database, "select item.correction_begin('crafted_quality', 'too high under the old rule', 'test run', 'operator')");
        check(stage(database, correction, kA, 30, 25, "Armorsmithing_T1_Armor_2ndSwordDivision_Head") && stage(database, correction, kB, 31, 25) &&
                  stage(database, correction, kC, 30, 25) && stage(database, correction, kW, 20, 15) && stage(database, correction, kM, 40, 35) &&
                  stage(database, correction, kS, 12, 10),
              "six instances stage");
        check(!stage(database, correction, kA, 30, 25, "Armorsmithing_T1_Armor_2ndSwordDivision_Head"), "the same values again stage nothing");
        check(sqlstate_of([&] { stage(database, correction, kA, 30, 24); }) == "23505", "other values for a staged instance are 23505");
        check(sqlstate_of([&] { stage(database, 999999, kA, 30, 25); }) == "22023", "an unknown correction is 22023");
        check(sqlstate_of([&] { stage(database, correction, kA, 30, 30); }) == "23514", "a quality that does not change is refused (CHECK)");
        check(count(database, "select count(*) from item.ledger_entries where reason = 'gm_quality_correction'") == 0 && quality_of(database, "item.inventory_items", kA) == "30",
              "staging changes nothing held");
        std::cout << "  [ok] staging: once per instance, the same values again a no-op, others refused\n";

        // ---- apply ----
        check(apply(database, correction) == "4 1 1", "apply: four applied (backpack, warehouse, listing, ship), one changed, one gone");
        check(quality_of(database, "item.inventory_items", kA) == "25" && quality_of(database, "item.inventory_items", kB) == "30" &&
                  quality_of(database, "item.warehouse_items", kW) == "15" && quality_of(database, "node.marketplace_listings", kM) == "35" && ship_quality(database) == "10",
              "the held instances at quality_before took quality_after, the changed one kept its own");
        check(text(database, "select components->0->>'quality' from item.stabled_ships") == "12", "the ship's other component kept its quality");
        check(count(database, "select revision from item.inventories where character_id = 'anna'") == revision + 1, "anna's revision moved by one (migration 32)");
        check(count(database, "select version from node.marketplace_header_versions where node_guid = $1::numeric", {kNode}) == 2, "the listing's node moved its header version");
        check(count(database, "select count(*) from player.character_actionbar where character_id = 'anna' and quality = 25 and rarity = 2") == 1,
              "the action bar slot showing the corrected instance follows it");
        check(text(database, "select string_agg(instance_id || ':' || coalesce(skipped_reason, 'applied') || ':' || coalesce(location, '-'), ' ' order by instance_id)"
                             " from item.correction_items where correction_id = $1", {std::to_string(correction)}) ==
                  std::string(kA) + ":applied:item.inventory_items " + kM + ":applied:node.marketplace_listings " + kS + ":applied:item.stabled_ships " +
                      kB + ":changed:item.inventory_items " + kW + ":applied:item.warehouse_items " + kC + ":gone:-",
              "each staged instance says what became of it and where it is held");
        const auto a_row = count(database, "select ledger_entry_id from item.correction_items where correction_id = $1 and instance_id = $2", {std::to_string(correction), kA});
        check(count(database, "select prev_ledger_entry_id from item.correction_items where correction_id = $1 and instance_id = $2", {std::to_string(correction), kA}) == a_trail,
              "the corrected instance's row before is its save's row: the chain into the item trail");
        check(text(database, "select concat_ws(' ', character_id, reason, actor, quantity, moved_from, moved_to, correction_id) from item.ledger_entries where id = $1",
                   {std::to_string(a_row)}) == "anna gm_quality_correction operator 0 backpack:0 backpack:0 " + std::to_string(correction),
              "the ledger row names the holder, the operator, its place on both sides and the correction");
        check(text(database, "select string_agg(concat_ws(' ', character_id, moved_from), ', ' order by instance_id) from item.ledger_entries where correction_id = $1",
                   {std::to_string(correction)}) == "anna backpack:0, bert marketplace:" + std::string(kNode) + ", anna ship:ship-1, bert warehouse:" + kNode,
              "one row per applied instance, booked to its holder at its place");
        check(count(database, "select count(*) from item.corrections where id = $1 and applied_at is not null", {std::to_string(correction)}) == 1, "the correction is applied");
        std::cout << "  [ok] apply: every place, the revision, the listing's version, the bar, the ledger row and its chain\n";

        // ---- idempotence ----
        check(apply(database, correction) == "4 1 1" && count(database, "select count(*) from item.ledger_entries where reason = 'gm_quality_correction'") == 4 &&
                  count(database, "select revision from item.inventories where character_id = 'anna'") == revision + 1,
              "a second apply returns the same counts and changes nothing");
        check(sqlstate_of([&] { stage(database, correction, "0123456789abcdef0123456789abcdef", 30, 25); }) == "55000", "an applied correction takes no more instances");
        std::cout << "  [ok] apply twice is a no-op; an applied correction takes nothing more\n";

        // ---- the ledger's CHECK: the reason and the correction come together ----
        const auto insert_row = [&](const std::string& reason, const std::string& actor, const std::string& correction_id) {
            return sqlstate_of([&] {
                database.session().exec("insert into item.ledger_entries (character_id, reason, actor, instance_id, item_id, variation_id, quantity, moved_from, moved_to,"
                                        " correction_id) values ('anna', $1, $2, 'x', 1, 0, 0, 'backpack:0', 'backpack:0', $3::bigint)",
                                        {reason, actor.empty() ? Parameter{} : Parameter{actor}, correction_id.empty() ? Parameter{} : Parameter{correction_id}});
            });
        };
        check(insert_row("gm_quality_correction", "operator", "") == "23514", "a correction row without its correction is refused");
        check(insert_row("gm_quality_correction", "", std::to_string(correction)) == "23514", "a correction row without an actor is refused (133's gm_ rule)");
        check(insert_row("pickup", "", std::to_string(correction)) == "23514", "a correction id on another reason is refused");
        std::cout << "  [ok] the ledger ties gm_quality_correction to a correction id and an actor\n";

        // ---- revert: a new correction chained to the first, skipping what moved on since ----
        database.session().exec("update item.warehouse_items set quality = 16 where instance_id = $1", {kW});
        const auto revert = count(database, "select item.correction_revert($1, 'operator', '')", {std::to_string(correction)});
        check(revert != correction && count(database, "select reverts_id from item.corrections where id = $1", {std::to_string(revert)}) == correction,
              "the revert is a correction of its own that names the one it undoes");
        check(quality_of(database, "item.inventory_items", kA) == "30" && quality_of(database, "node.marketplace_listings", kM) == "40" && ship_quality(database) == "12" &&
                  quality_of(database, "item.warehouse_items", kW) == "16",
              "the revert restores quality_before where quality_after still stands, and leaves a quality changed since");
        check(apply(database, revert) == "3 1 0", "the revert: three restored, the warehouse instance changed since");
        check(count(database, "select count(*) from player.character_actionbar where character_id = 'anna' and quality = 30 and rarity = 3") == 1, "the bar follows back");
        check(count(database, "select prev_ledger_entry_id from item.correction_items where correction_id = $1 and instance_id = $2", {std::to_string(revert), kA}) == a_row,
              "the revert's row for an instance chains to the correction's row");
        check(count(database, "select count(*) from item.corrections where id = $1 and reverted_at is not null", {std::to_string(correction)}) == 1, "the original says it was reverted");
        check(count(database, "select item.correction_revert($1, 'operator', '')", {std::to_string(correction)}) == revert &&
                  count(database, "select count(*) from item.ledger_entries where reason = 'gm_quality_correction'") == 7,
              "reverting again returns the same revert and books nothing");
        const auto unapplied = count(database, "select item.correction_begin('crafted_quality', 'never applied', '', 'operator')");
        check(sqlstate_of([&] { count(database, "select item.correction_revert($1, 'operator', '')", {std::to_string(unapplied)}); }) == "55000",
              "a correction that was never applied cannot be reverted");
        std::cout << "  [ok] revert: chained, restores what still stands, once\n";
    } catch (const std::exception& error) {
        std::cerr << "test_item_corrections_db: FAILED: " << error.what() << '\n';
        return 1;
    }
    return 0;
}
