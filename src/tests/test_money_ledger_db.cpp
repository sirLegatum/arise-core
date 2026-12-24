// The money ledger (migration 131, docs/item-ledger.md "Money"): economy.adjust and node.adjust_copper book one row of
// economy.money_ledger for every change that moves money, in the statement that moves it, with the balance the change left
// (read under the row lock). A delta of 0 and a refused debit (AR001) book nothing; the 2-argument lock call of the node
// functions books nothing either. Every leg of one transaction shares a transfer id, separate transactions have their own,
// and a savepoint rolled back takes the id it set with it. The table refuses UPDATE, DELETE and TRUNCATE (AR003) even to
// its owner, and a reason outside the list, a gm_* one without an actor, an actor on any other and a party that does not
// match its kind are refused by the CHECKs (23514). Every MoneyReason of money_tag.h passes the reason's CHECK, and the
// CHECK lists exactly those. A database that stood at 130 gets one opening_balance row per wallet entry and per treasury
// above 0, and from then on the rows of a holder add up to its balance.
//
// Needs the operator's database: set AOC_DATABASE_URL to run it. It works in databases of its own (aoc::test::OwnDatabase,
// pg_test_schema.h). Every check throws rather than assert()s, so a failed one still leaves through OwnDatabase's
// destructor, which drops the database.
#include "tests/pg_test_schema.h"
#include "storage/postgres/money_tag.h"
#include "storage/postgres/schema.h"

#include <cstdlib>
#include <exception>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

using namespace aoc::storage::pg;

namespace {

// CurrencyDef Copper 0x5429e4107d6e0000 (CharacterPersistence::kCopper), and a treasury is booked under it.
constexpr const char* kCopper = "6064629132706054144";
constexpr const char* kNode = "6064630615668555776";  // any node guid: node.node_inventories has no foreign key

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

// economy.adjust of one character's Copper with a tag; a null party or actor is the empty string.
int64_t adjust(Session& session, const std::string& character, int64_t delta, MoneyReason reason, PartyKind kind = PartyKind::System,
               const std::string& party = "", const std::string& actor = "") {
    const auto why = money_tag_parameters({reason, kind, party, actor});
    return session.exec("select economy.adjust($1, $2::bigint, $3::bigint, $4, $5, $6, $7)",
                        {character, kCopper, std::to_string(delta), why[0], why[1], why[2], why[3]}).integer(0, 0);
}

int64_t credit_node(Session& session, int64_t delta, MoneyReason reason, PartyKind kind = PartyKind::System, const std::string& party = "",
                    const std::string& actor = "") {
    const auto why = money_tag_parameters({reason, kind, party, actor});
    return session.exec("select node.adjust_copper($1::numeric, $2::bigint, $3, $4, $5, $6)",
                        {kNode, std::to_string(delta), why[0], why[1], why[2], why[3]}).integer(0, 0);
}

int64_t ledger_rows(Database& database) { return count(database, "select count(*) from economy.money_ledger"); }

}  // namespace

int main() {
    const char* url = std::getenv("AOC_DATABASE_URL");
    if (!url || !*url) {
        std::cout << "test_money_ledger_db: skipped (set AOC_DATABASE_URL to run it)\n";
        return 0;
    }
    try {
        const aoc::test::OwnDatabase owned(url, "aoc_test_money_ledger_db");
        Database database(owned.url());
        apply_schema(database);
        for (const char* id : {"anna", "bert", "gm"}) database.session().exec("insert into characters (id) values ($1)", {id});

        // One row per change, with the balance the change left and what it was for.
        {
            check(ledger_rows(database) == 0, "a fresh database starts with an empty ledger");
            auto session = database.session();
            check(adjust(session, "anna", 100, MoneyReason::VendorSell) == 100, "a credit");
            check(adjust(session, "anna", -30, MoneyReason::VendorBuy, PartyKind::Character, "bert") == 70, "a debit");
            const auto rows = database.session().exec(
                "select holder_kind, holder, currency, delta, balance_after, reason, party_kind, coalesce(party, '-'), coalesce(actor, '-')"
                " from economy.money_ledger order by id");
            check(rows.rows() == 2, "two changes, two rows");
            check(rows.text(0, 0) == "character" && rows.text(0, 1) == "anna" && rows.text(0, 2) == kCopper && rows.integer(0, 3) == 100 &&
                      rows.integer(0, 4) == 100 && rows.text(0, 5) == "vendor_sell" && rows.text(0, 6) == "system" && rows.text(0, 7) == "-" &&
                      rows.text(0, 8) == "-",
                  "the credit's row: holder, currency, delta, balance, reason, no other side, no actor");
            check(rows.integer(1, 3) == -30 && rows.integer(1, 4) == 70 && rows.text(1, 5) == "vendor_buy" && rows.text(1, 6) == "character" &&
                      rows.text(1, 7) == "bert",
                  "the debit's row names the other side");
            std::cout << "  [ok] one row per adjust, with the balance after it, the reason and the other side\n";

            // Nothing booked: a delta of 0, and a debit the balance cannot pay (AR001).
            const auto before = ledger_rows(database);
            check(adjust(session, "anna", 0, MoneyReason::VendorSell) == 70, "a delta of 0 returns the balance");
            check(sqlstate_of([&] { adjust(session, "anna", -71, MoneyReason::VendorBuy); }) == kInsufficientFunds, "a debit past the balance is AR001");
            check(sqlstate_of([&] { adjust(session, "bert", -1, MoneyReason::VendorBuy); }) == kInsufficientFunds, "a debit without a row is AR001");
            check(ledger_rows(database) == before, "a delta of 0 and a refusal book no row");
            std::cout << "  [ok] delta 0 and an AR001 refusal write no row\n";
        }

        // A node's treasury is a holder of its own, booked under Copper.
        {
            auto session = database.session();
            check(credit_node(session, 500, MoneyReason::StationTax, PartyKind::Character, "anna") == 500, "a treasury credit");
            check(credit_node(session, -200, MoneyReason::MayorCommission) == 300, "a treasury debit");
            const auto rows = database.session().exec(
                "select holder_kind, holder, currency, delta, balance_after, reason, party_kind, coalesce(party, '-') from economy.money_ledger"
                " where holder_kind = 'node' order by id");
            check(rows.rows() == 2 && rows.text(0, 1) == kNode && rows.text(0, 2) == kCopper && rows.integer(0, 3) == 500 && rows.integer(0, 4) == 500 &&
                      rows.text(0, 5) == "station_tax" && rows.text(0, 6) == "character" && rows.text(0, 7) == "anna" &&
                      rows.integer(1, 3) == -200 && rows.integer(1, 4) == 300 && rows.text(1, 5) == "mayor_commission",
                  "the treasury's rows: holder node, Copper, delta, balance, reason, other side");
            // The lock call (NodePlotStore::save_inventory, BuyOrderStore::fulfil) is a delta of 0 with four NULLs and books nothing; so does the old
            // binary's 2-argument form, a compatibility wrapper (below).
            const auto before = ledger_rows(database);
            check(session.exec("select node.adjust_copper($1::numeric, 0::bigint, null, null, null, null)", {kNode}).integer(0, 0) == 300, "the lock call returns the balance");
            check(session.exec("select node.adjust_copper($1::numeric, 0::bigint)", {kNode}).integer(0, 0) == 300, "the 2-argument call returns the balance");
            check(ledger_rows(database) == before, "neither lock call books a row");
            // A debit past the treasury is AR001 and books nothing; a change without a reason is refused by NOT NULL.
            check(sqlstate_of([&] { credit_node(session, -301, MoneyReason::PlotBuild); }) == kInsufficientFunds, "a debit past the treasury is AR001");
            check(sqlstate_of([&] { session.exec("select node.adjust_copper($1::numeric, 5::bigint, null, null, null, null)", {kNode}); }) == "23502",
                  "a non-zero treasury change without a reason fails NOT NULL");
            check(ledger_rows(database) == before && session.exec("select node.adjust_copper($1::numeric, 0::bigint)", {kNode}).integer(0, 0) == 300,
                  "and the refused change moved nothing");
            std::cout << "  [ok] a treasury books under Copper, the lock calls book nothing, a reasonless change is refused\n";
        }

        // One transaction is one operation: its legs share the transfer id; separate transactions do not.
        {
            auto session = database.session();
            {
                Transaction transaction(session);
                adjust(session, "anna", -10, MoneyReason::PlayerTrade, PartyKind::Character, "bert");
                adjust(session, "bert", 10, MoneyReason::PlayerTrade, PartyKind::Character, "anna");
                credit_node(session, 1, MoneyReason::VendorTax, PartyKind::Character, "anna");
                transaction.commit();
            }
            adjust(session, "bert", 1, MoneyReason::VendorSell);
            adjust(session, "bert", 1, MoneyReason::VendorSell);
            const auto rows = database.session().exec("select transfer from economy.money_ledger order by id desc limit 5");
            check(rows.text(0, 0) != rows.text(1, 0), "two statements of their own are two transfers");
            check(rows.text(2, 0) == rows.text(3, 0) && rows.text(3, 0) == rows.text(4, 0) && rows.text(2, 0) != rows.text(1, 0),
                  "the three legs of one transaction share one transfer");
            std::cout << "  [ok] legs of one transaction share a transfer id, separate transactions have their own\n";

            // A savepoint rolled back takes its row and its id with it: the next leg starts a new one, and no stray id is left behind.
            Transaction transaction(session);
            session.exec("savepoint leg");
            adjust(session, "anna", 1, MoneyReason::VendorSell);
            const auto stray = session.exec("select transfer from economy.money_ledger order by id desc limit 1").text(0, 0);
            session.exec("rollback to savepoint leg");
            check(session.exec("select nullif(current_setting('arise.money_transfer', true), '') is null").boolean(0, 0),
                  "the rolled-back savepoint left no transfer id set");
            adjust(session, "anna", 1, MoneyReason::VendorSell);
            check(session.exec("select count(*) from economy.money_ledger where transfer = $1::uuid", {stray}).integer(0, 0) == 0,
                  "the rolled-back leg's row and id are gone");
            adjust(session, "anna", 1, MoneyReason::VendorSell);
            check(session.exec("select count(distinct transfer) from (select transfer from economy.money_ledger order by id desc limit 2) t").integer(0, 0) == 1,
                  "the legs after the rollback share the new id");
            transaction.commit();
            std::cout << "  [ok] a savepoint rollback leaves no stray transfer id\n";
        }

        // The previous binary's signatures (release.sh migrates while it still serves): they work for one release and book 'legacy'; a delta of 0 books nothing.
        {
            auto session = database.session();
            const auto before = ledger_rows(database);
            check(session.exec("select economy.adjust('anna', $1::bigint, 11::bigint)", {kCopper}).integer(0, 0) > 0, "the 3-argument economy.adjust still works");
            check(session.exec("select economy.adjust('anna', $1::bigint, 0::bigint)", {kCopper}).integer(0, 0) > 0 && ledger_rows(database) == before + 1,
                  "and books one row for a delta of 11, none for 0");
            check(count(database, "select count(*) from economy.money_ledger where reason = 'legacy' and holder = 'anna' and holder_kind = 'character' and delta = 11"
                                  " and party_kind = 'system' and party is null and actor is null") == 1,
                  "the row says legacy, with no other side");
            check(session.exec("select node.adjust_copper($1::numeric, 9::bigint)", {kNode}).integer(0, 0) > 0 &&
                      count(database, "select count(*) from economy.money_ledger where reason = 'legacy' and holder_kind = 'node' and delta = 9") == 1,
                  "the 2-argument node.adjust_copper books a legacy row for a non-zero delta");
            check(sqlstate_of([&] { session.exec("select economy.adjust('anna', $1::bigint, -1000000::bigint)", {kCopper}); }) == kInsufficientFunds,
                  "and the wrapper keeps AR001");
            std::cout << "  [ok] the old signatures of economy.adjust and node.adjust_copper work and book 'legacy'\n";
        }

        // A transfer id left over from another transaction (a session-level set_config) is ignored, so it cannot merge two operations.
        {
            auto session = database.session();
            session.exec("select set_config('arise.money_transfer', '1:' || gen_random_uuid()::text, false)");
            const auto stale = session.exec("select current_setting('arise.money_transfer')").text(0, 0).substr(2);
            adjust(session, "anna", 1, MoneyReason::VendorSell);
            check(session.exec("select transfer::text from economy.money_ledger order by id desc limit 1").text(0, 0) != stale,
                  "a transfer id from another transaction is not reused");
            session.exec("select set_config('arise.money_transfer', '', false)");
            std::cout << "  [ok] a stale transfer id of another transaction is ignored\n";
        }

        // Append-only, for every role: the owner here. AR003 for UPDATE, DELETE and TRUNCATE.
        for (const char* statement : {"update economy.money_ledger set delta = delta", "delete from economy.money_ledger", "truncate economy.money_ledger"}) {
            const auto state = sqlstate_of([&] { database.session().exec(statement); });
            check(state == kAppendOnly, std::string("refused with AR003: ") + statement + " (" + state + ")");
        }
        {
            std::string message;
            try { database.session().exec("delete from economy.money_ledger"); } catch (const DatabaseError& error) { message = error.what(); }
            check(message.find("economy.money_ledger is append-only; DELETE is not allowed") != std::string::npos, "the refusal names the table: " + message);
            try { database.session().exec("delete from item.ledger_entries"); } catch (const DatabaseError& error) { message = error.what(); }
            check(message.find("item.ledger_entries is append-only; DELETE is not allowed") != std::string::npos,
                  "the item ledger's refusal reads as it did: " + message);
        }
        std::cout << "  [ok] the ledger refuses UPDATE, DELETE and TRUNCATE\n";

        // The CHECKs: a reason outside the list, a gm_* without an actor, an actor on another reason, a party that does not match its kind.
        {
            auto session = database.session();
            const auto insert = [&](const std::string& reason, const std::string& party_kind, const char* party, const char* actor) {
                session.exec("insert into economy.money_ledger (transfer, holder_kind, holder, currency, delta, balance_after, reason, party_kind, party, actor)"
                             " values (gen_random_uuid(), 'character', 'anna', 1, 1, 1, $1, $2, $3, $4)",
                             {reason, party_kind, party ? Parameter(party) : Parameter(), actor ? Parameter(actor) : Parameter()});
            };
            insert("vendor_sell", "system", nullptr, nullptr);
            check(sqlstate_of([&] { insert("sold_a_horse", "system", nullptr, nullptr); }) == "23514", "an unknown reason is refused");
            check(sqlstate_of([&] { insert("gm_give", "system", nullptr, nullptr); }) == "23514", "a gm_* reason without an actor is refused");
            check(sqlstate_of([&] { insert("vendor_sell", "system", nullptr, "gm"); }) == "23514", "an actor on a reason that is not a game master's is refused");
            check(sqlstate_of([&] { insert("vendor_sell", "character", nullptr, nullptr); }) == "23514", "a party kind without a party is refused");
            check(sqlstate_of([&] { insert("vendor_sell", "system", "bert", nullptr); }) == "23514", "a party without a party kind is refused");
            check(sqlstate_of([&] { insert("vendor_sell", "bank", "bert", nullptr); }) == "23514", "an unknown party kind is refused");
            check(sqlstate_of([&] { adjust(session, "anna", 1, MoneyReason::GmGive); }) == "23514", "economy.adjust: gm_give without an actor is refused");
            check(sqlstate_of([&] { session.exec("select economy.adjust('anna', $1::bigint, 1::bigint, 'sold_a_horse', 'system', null, null)", {kCopper}); }) == "23514",
                  "economy.adjust: an unknown reason is refused");
            check(sqlstate_of([&] { session.exec("select economy.adjust('anna', $1::bigint, 1::bigint, null, null, null, null)", {kCopper}); }) == "23502",
                  "economy.adjust: no reason is refused");
            std::cout << "  [ok] an unknown reason, a gm_* reason without an actor and a mismatched party are refused (23514)\n";
        }

        // Every MoneyReason passes the CHECK, and the CHECK lists exactly those.
        {
            auto session = database.session();
            const auto before = ledger_rows(database);
            for (const auto reason : kMoneyReasons) {
                const bool gm = money_reason_name(reason).rfind("gm_", 0) == 0;
                adjust(session, "bert", 1, reason, PartyKind::System, "", gm ? "gm" : "");
                check(count(database, "select count(*) from economy.money_ledger where reason = $1 and ($2::boolean = (actor is not null))",
                            {std::string(money_reason_name(reason)), gm ? "true" : "false"}) >= 1,
                      "booked: " + std::string(money_reason_name(reason)));
            }
            check(ledger_rows(database) == before + static_cast<int64_t>(kMoneyReasons.size()), "one row per reason");
            // The CHECK lists those and 'legacy', which only the wrappers of the old signatures book and no MoneyReason names.
            check(count(database, "select count(*) from regexp_matches((select pg_get_constraintdef(oid) from pg_constraint"
                                  " where conrelid = 'economy.money_ledger'::regclass and conname = 'money_ledger_reason'), '''[a-z_]+''', 'g')") ==
                      static_cast<int64_t>(kMoneyReasons.size()) + 1,
                  "the CHECK lists as many reasons as MoneyReason has values, and 'legacy'");
            std::cout << "  [ok] every MoneyReason passes the CHECK, which lists no other\n";
        }

        // A database that stood at 130: one opening_balance row per wallet entry and treasury above 0, and the rows then add up to the balance.
        {
            const aoc::test::OwnDatabase old_owned(url, "aoc_test_money_ledger_opening", aoc::test::OwnDatabase::Mode::Empty);
            Database old(old_owned.url());
            std::vector<Migration> before;
            for (const auto& migration : migrations())
                if (migration_module_of(migration) == "core" && migration.version < 131) before.push_back(migration);
            check(apply_schema(old, before) == 130, "the database stands at 130");
            for (const char* id : {"anna", "bert", "cara"}) old.session().exec("insert into characters (id) values ($1)", {id});
            old.session().exec("insert into economy.character_currencies (character_id, currency_def, amount) values"
                               " ('anna', " + std::string(kCopper) + ", 1234), ('anna', 99, 7), ('bert', " + kCopper + ", 0), ('cara', " + kCopper + ", 5)");
            old.session().exec("insert into node.node_inventories (node_guid, copper) values (" + std::string(kNode) + ", 777), (42, 0)");
            check(apply_schema(old) == 233, "and takes 131 through 233");
            check(count(old, "select count(*) from economy.money_ledger") == 4 &&
                      count(old, "select count(*) from economy.money_ledger where reason = 'opening_balance' and party_kind = 'system' and actor is null") == 4,
                  "four balances above 0 (three wallet entries and one treasury) are four opening rows; the entries at 0 have none");
            check(count(old, "select count(distinct transfer) from economy.money_ledger") == 4, "each opening row is its own transfer");
            check(count(old, "select count(*) from economy.money_ledger where holder_kind = 'node' and holder = $1 and currency = $2::bigint and delta = 777"
                             " and balance_after = 777", {kNode, kCopper}) == 1,
                  "the treasury is booked under Copper");
            // From here on, sum(delta) per holder and currency = the balance.
            {
                auto session = old.session();
                adjust(session, "anna", -234, MoneyReason::VendorBuy);
                adjust(session, "cara", 10, MoneyReason::VendorSell);
                credit_node(session, -77, MoneyReason::PlotBuild);
            }
            check(count(old, "select count(*) from economy.character_currencies c where c.amount <> coalesce((select sum(delta) from economy.money_ledger l"
                             " where l.holder_kind = 'character' and l.holder = c.character_id and l.currency = c.currency_def), 0)") == 0,
                  "every wallet entry equals the sum of its holder's rows");
            check(count(old, "select count(*) from node.node_inventories n where n.copper <> coalesce((select sum(delta) from economy.money_ledger l"
                             " where l.holder_kind = 'node' and l.holder = n.node_guid::text), 0)") == 0,
                  "every treasury equals the sum of its rows");
            std::cout << "  [ok] migration 131 opens the ledger with the balances of 130, and the rows add up to them\n";
        }

        std::cout << "test_money_ledger_db: ok\n";
    } catch (const std::exception& error) {
        std::cerr << "test_money_ledger_db: FAILED: " << error.what() << "\n";
        return 1;
    }
    return 0;
}
