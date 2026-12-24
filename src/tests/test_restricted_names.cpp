// Restricted character names (migration 144, docs/gm-tools.md "Names"): the folding, the rules, the trigger that holds
// every path that writes a name (creation, online and offline renames), and the store the GM console manages them by.
#include "features/gm_tools/storage/restricted_names_store.h"
#include "storage/postgres/character_store.h"
#include "storage/postgres/schema.h"
#include "tests/pg_test_schema.h"

#undef NDEBUG
#include <cassert>
#include <cstdlib>
#include <iostream>
#include <stdexcept>
#include <string>

int main() {
    const auto* url = std::getenv("AOC_DATABASE_URL");
    if (!url || !*url) { std::cout << "SKIP: restricted name tests need AOC_DATABASE_URL\n"; return 0; }
    aoc::test::OwnDatabase own(url, "aoc_test_restricted_names");
    aoc::storage::pg::Database database(own.url());
    assert(aoc::storage::pg::apply_schema(database) == 233);
    auto session = database.session();
    const auto fold = [&](const std::string& name) { return session.exec("select player.fold_name($1)", {name}).text(0, 0); };
    assert(fold("St3v3n") == "steven" && fold("G.M.") == "gm" && fold("\xC3\x84" "dm" "\xC3\xAF" "n") == "admin" && fold("4dm1n") == "admin");

    // A new character may not take a restricted name, nor one that only looks different.
    const auto insert = [&](const std::string& id, const std::string& name, bool gm = false) {
        try {
            session.exec("insert into player.characters (id, name, world_id, game_master) values ($1, $2, 'w', $3)",
                         {id, name, gm ? "true" : "false"});
            return std::string("ok");
        } catch (const aoc::storage::pg::DatabaseError& error) {
            return error.is("AR001") ? std::string("restricted") : std::string(error.what());
        }
    };
    assert(insert("c1", "Steven") == "restricted");
    assert(insert("c2", "St3v3n") == "restricted");
    assert(insert("c3", "xXIntrepidXx") == "restricted");   // contains
    assert(insert("c4", "Game Master") == "restricted");
    assert(insert("c5", "Stevenson") == "ok");               // the exact rule only
    assert(insert("c6", "Badminton") == "ok");               // "admin" is exact, not contains
    assert(insert("c7", "Admin", true) == "ok");             // a game master's own character is exempt

    // A rename to one is refused (the stored path a GM rename uses), a save that keeps the name is not judged.
    aoc::storage::pg::CharacterStore characters(database);
    try { characters.save_name("c5", "Moderator"); assert(false); }
    catch (const std::invalid_argument& error) { assert(std::string(error.what()).find("restricted") != std::string::npos); }
    characters.save_name("c5", "Stevenlee");

    // The store: add, check, the characters a new rule catches, remove.
    aoc::gm_tools::RestrictedNamesStore store(database);
    const auto before = store.list().size();
    assert(before > 10);
    const auto rule = store.add("Badmin", "contains", "test rule", "tester");
    assert(rule.at("folded") == "badmin" && store.list().size() == before + 1);
    try { store.add("BADMIN", "contains", "again", "tester"); assert(false); } catch (const std::invalid_argument&) {}
    try { store.add("2-2", "exact", "no letters", "tester"); assert(false); } catch (const std::invalid_argument&) {}
    try { store.add("x", "sometimes", "kind", "tester"); assert(false); } catch (const std::invalid_argument&) {}
    assert(store.restriction("Badminton") == std::optional<std::string>("test rule"));
    assert(!store.restriction("Ordinary"));
    const auto caught = store.matches();
    assert(caught.size() == 1 && caught.at(0).at("name") == "Badminton");  // made before the rule: listed, not renamed
    // A character made before a rule still saves while it keeps its name.
    session.exec("update player.characters set level = 2 where id = 'c6'");
    session.exec("update player.characters set name = name where id = 'c6'");
    assert(store.remove(rule.at("id").get<int64_t>()) && !store.remove(rule.at("id").get<int64_t>()));
    assert(!store.restriction("Badminton") && store.matches().empty());
    std::cout << "restricted names: folding, the trigger on every name write, the GM exemption and the store hold\n";
    return 0;
}
