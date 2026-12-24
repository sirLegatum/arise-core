#ifdef NDEBUG
#undef NDEBUG
#endif
// GuildBankStore (features/guilds/storage/guild_bank_store.h, migration 78, docs/guilds.md "Guild bank"): a transfer is ONE transaction with the
// character's wallet (a refusal on either side changes neither), the balance never goes below zero or past bigint, every change has its ledger row
// (newest first, with its kind, and it pages by id), a deleted character leaves its name, and a disband takes the account, the ledger and the tax
// settings with it. Migration 79: the old rows get their kind from the sign, a taxed credit (the wallet's net and the bank's share through
// GuildBankStore::tax, as GameServer::tax_credit composes them) is ONE transaction with the goods, and a guild's tax settings upsert.
//
// Skipped without AOC_DATABASE_URL, like every Postgres test; runs in a database of its own (pg_test_schema.h).
#include "tests/pg_test_schema.h"
#include "features/guilds/data/guild_captured_ranks.h"
#include "features/guilds/data/guild_defaults.h"
#include "features/guilds/storage/guild_bank_store.h"
#include "features/guilds/storage/guild_store.h"
#include "protocol/emit/guid_hex.h"
#include "storage/postgres/character_state_store.h"
#include "storage/postgres/inventory_repository.h"
#include "storage/postgres/schema.h"

#include <cassert>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <iostream>
#include <stdexcept>
#include <string_view>
#include <vector>

using namespace aoc::storage::pg;
using namespace aoc::guilds;
using aoc::items::InventorySnapshot;
using aoc::items::PostgresInventoryRepository;
using aoc::protocol::emit::GuidHex;

namespace {

const std::string kAnna = "00000000000000000000000000000a01", kBert = "00000000000000000000000000000a02";
constexpr uint64_t kCopper = 0x5429e4107d6e0000ULL;  // the copper CurrencyDef (test_db_roles.cpp)

GuildRecord guild_of(const std::string& name, Guid guid, const std::string& founder) {
    GuildRecord guild;
    guild.guid = guid;
    guild.name = name;
    guild.capacity = 50;
    guild.created_at = 1770000000;
    guild.leader = founder;
    guild.ranks = captured_ranks();
    guild.members.push_back({founder, "", "", 0, kLeaderRank, 1770000000});
    return guild;
}

void create(Database& database, const GuildRecord& guild) {
    auto session = database.session();
    Transaction transaction(session);
    GuildStore::create(session, guild);
    transaction.commit();
}

bool throws_with(const std::function<void()>& attempt, const char* sqlstate) {
    try {
        attempt();
    } catch (const DatabaseError& error) {
        return error.is(sqlstate);
    }
    return false;
}

}  // namespace

int main() {
    const char* url = std::getenv("AOC_DATABASE_URL");
    if (!url || !*url) {
        std::cout << "test_guild_bank_store: skipped (set AOC_DATABASE_URL to run it)\n";
        return 0;
    }
    const aoc::test::OwnDatabase schema(url, "aoc_test_guild_bank_store");
    Database database(schema.url());
    assert(apply_schema(database) >= 79);
    for (const auto& c : {std::pair{kAnna, "Anna"}, std::pair{kBert, "Bert"}})
        database.session().exec("insert into characters (id, name, class_name, level) values ($1,$2,'Cleric',12)", {c.first, c.second});
    const Guid night{1, 2, 3, 4}, other{5, 6, 7, 8};
    const auto night_id = GuidHex::format(night), other_id = GuidHex::format(other);
    create(database, guild_of("Night Watch", night, kAnna));
    create(database, guild_of("Ghosts", other, kBert));
    GuildBankStore bank(database);
    WalletStore wallet(database);
    assert(bank.balances().empty() && bank.ledger(night_id, 0, 8).empty());
    assert(wallet.adjust(kAnna, kCopper, 1000, aoc::test::kSeedMoney) == 1000);

    // A deposit moves copper from the wallet into the bank, a withdrawal back; each is a ledger row, newest first.
    {
        assert((bank.transfer(night_id, kAnna, "Anna", kCopper, 400) == BankBalances{600, 400}));
        assert((bank.transfer(night_id, kAnna, "Anna", kCopper, -150) == BankBalances{750, 250}));
        assert(wallet.load(kAnna).at(kCopper) == 750);
        assert(bank.balances().size() == 1 && bank.balances().at(night_id) == 250);
        const auto rows = bank.ledger(night_id, 0, 8);
        assert(rows.size() == 2 && rows[0].delta == -150 && rows[0].balance_after == 250 && rows[0].player_name == "Anna");
        assert(rows[0].kind == "withdraw" && rows[1].kind == "deposit" && rows[0].id > rows[1].id && rows[1].id > 0);
        assert(rows[1].delta == 400 && rows[1].balance_after == 400 && rows[1].at > 0);
        // The wallet's leg is in the money ledger (guild_deposit / guild_withdraw, the guild as the other side) under the transfer of the bank's row.
        assert(database.session().exec("select count(*) from economy.money_ledger m join guild.bank_ledger b on b.transfer = m.transfer"
                                       " where m.holder = $1 and m.party_kind = 'guild' and m.party = $2 and b.guild = $2 and"
                                       " ((m.reason = 'guild_deposit' and m.delta = -400 and b.delta = 400) or"
                                       "  (m.reason = 'guild_withdraw' and m.delta = 150 and b.delta = -150))", {kAnna, night_id}).integer(0, 0) == 2);
        assert(bank.ledger(night_id, 0, 1).size() == 1 && bank.ledger(other_id, 0, 8).empty());
    }
    std::cout << "  [ok] a transfer moves copper between the wallet and the bank and leaves a ledger row\n";

    // A refusal on either side changes neither: the wallet's debit rolls back with the bank's.
    {
        assert(throws_with([&] { bank.transfer(night_id, kAnna, "Anna", kCopper, 751); }, kInsufficientFunds));
        assert(throws_with([&] { bank.transfer(night_id, kAnna, "Anna", kCopper, -251); }, kInsufficientFunds));
        assert(wallet.load(kAnna).at(kCopper) == 750 && bank.balances().at(night_id) == 250 && bank.ledger(night_id, 0, 8).size() == 2);
        // Past bigint's ceiling the bank's addition raises (22003) and the wallet's debit goes with it (this connection may write the table).
        assert(wallet.adjust(kBert, kCopper, 10, aoc::test::kSeedMoney) == 10);
        assert(bank.transfer(other_id, kBert, "Bert", kCopper, 5) == (BankBalances{5, 5}));
        database.session().exec("update guild.bank_accounts set copper = 9223372036854775805 where guild = $1", {other_id});
        assert(throws_with([&] { bank.transfer(other_id, kBert, "Bert", kCopper, 5); }, "22003"));
        assert(wallet.load(kBert).at(kCopper) == 5 && bank.balances().at(other_id) == INT64_MAX - 2);
        database.session().exec("update guild.bank_accounts set copper = 5 where guild = $1", {other_id});
        assert(throws_with([&] { bank.transfer(night_id, kAnna, "Anna", kCopper, 0); }, "23514"));  // delta <> 0
        assert(wallet.load(kAnna).at(kCopper) == 750);
    }
    std::cout << "  [ok] a refused transfer changes neither the wallet nor the bank\n";

    // The ledger is append-only (migration 131): a deleted character leaves its rows as they were, id and name, and the deletion is not refused.
    database.session().exec("delete from characters where id = $1", {kAnna});
    {
        const auto rows = bank.ledger(night_id, 0, 8);
        assert(rows.size() == 2 && rows[0].player_name == "Anna");
        assert(database.session().exec("select count(*) from guild.bank_ledger where guild = $1 and character_id = $2", {night_id, kAnna}).integer(0, 0) == 2);
        for (const char* statement : {"update guild.bank_ledger set delta = delta", "delete from guild.bank_ledger", "truncate guild.bank_ledger"})
            assert(throws_with([&] { database.session().exec(statement); }, "AR003"));
    }
    std::cout << "  [ok] a deleted character leaves the ledger as it was; the ledger refuses UPDATE, DELETE and TRUNCATE\n";

    // A taxed credit: the wallet's net and the bank's share in ONE transaction with the goods (GameServer::tax_credit's composition: the wallet's
    // economy.adjust first, then GuildBankStore::tax, inside the inventory save). Bert holds 5 copper, Ghosts' bank 5.
    {
        PostgresInventoryRepository inventories(database);
        InventorySnapshot bag;
        bag.owner_id = kBert;
        bag.class_name = "Fighter";
        bag.backpack_capacity = 10;
        inventories.save(bag);
        const auto sell = [&](int64_t paid, int64_t to_bank, std::string_view kind, bool goods_fail = false) {
            inventories.with_companion(
                [&](Session& session) {
                    WalletStore::adjust(session, kBert, kCopper, paid - to_bank, aoc::test::kSeedMoney);
                    GuildBankStore::tax(session, other_id, kBert, "Bert", to_bank, kind);
                },
                [&] {
                    if (goods_fail) throw std::runtime_error("the goods do not fit");
                    inventories.save(bag);
                });
        };
        assert(wallet.load(kBert).at(kCopper) == 5 && bank.balances().at(other_id) == 5);
        sell(100, 10, kKindTaxVendor);  // 10% of a vendor sale of 100
        assert(wallet.load(kBert).at(kCopper) == 95 && bank.balances().at(other_id) == 15);
        // The tax row carries the transfer of the wallet leg it was taken with (one transaction, one operation).
        assert(database.session().exec("select count(*) from guild.bank_ledger b join economy.money_ledger m on m.transfer = b.transfer"
                                       " where b.kind = 'tax_vendor' and m.holder = $1 and m.delta = 90", {kBert}).integer(0, 0) == 1);
        auto rows = bank.ledger(other_id, 0, 8);
        assert(rows.size() == 2 && rows[0].kind == "tax_vendor" && rows[0].delta == 10 && rows[0].balance_after == 15 && rows[0].player_name == "Bert");
        assert(database.session().exec("select count(*) from guild.bank_ledger where guild = $1 and kind = 'tax_vendor'", {other_id}).integer(0, 0) == 1);
        // The goods fail (nothing saved): neither the wallet nor the bank nor the ledger moved.
        try {
            sell(100, 10, kKindTaxCrate, true);
            assert(false);
        } catch (const std::runtime_error&) {}
        assert(wallet.load(kBert).at(kCopper) == 95 && bank.balances().at(other_id) == 15 && bank.ledger(other_id, 0, 8).size() == 2);
        // The tax is refused (a kind the ledger does not know): the wallet's net goes back with it.
        assert(throws_with([&] { sell(100, 10, "loot"); }, "23514"));
        assert(wallet.load(kBert).at(kCopper) == 95 && bank.balances().at(other_id) == 15 && bank.ledger(other_id, 0, 8).size() == 2);
        // A tax that is the whole income leaves the wallet unchanged (a net of 0 is a valid adjust).
        sell(7, 7, kKindTaxCrate);
        assert(wallet.load(kBert).at(kCopper) == 95 && bank.balances().at(other_id) == 22);
        sell(50, 5, kKindTaxCrate);
        assert(wallet.load(kBert).at(kCopper) == 140 && bank.balances().at(other_id) == 27);
    }
    std::cout << "  [ok] a taxed credit is one transaction: the wallet's net, the bank's share and a ledger row of its own kind, or nothing\n";

    // The ledger pages by id, newest first: the next page is the rows below the last id seen, empty at the end.
    {
        const auto all = bank.ledger(other_id, 0, 100);
        assert(all.size() == 4 && all[0].kind == "tax_crate" && all[3].kind == "deposit");
        for (size_t i = 1; i < all.size(); ++i) assert(all[i - 1].id > all[i].id);
        const auto first = bank.ledger(other_id, 0, 2);
        assert(first.size() == 2 && first[0].id == all[0].id && first[1].id == all[1].id);
        const auto second = bank.ledger(other_id, first.back().id, 2);
        assert(second.size() == 2 && second[0].id == all[2].id && second[1].id == all[3].id);
        assert(bank.ledger(other_id, second.back().id, 2).empty());
        assert(bank.ledger(other_id, all[0].id, 100).size() == 3 && bank.ledger(night_id, all[0].id, 100).size() == 2);
    }
    std::cout << "  [ok] the ledger pages by id, newest first, and is empty past its end\n";

    // The tax settings: upserted per guild, read back; a value out of range or a guild that does not exist is refused.
    {
        assert(bank.settings().empty());
        bank.save_settings(other_id, 10, 12);
        bank.save_settings(night_id, 100, 15);
        assert(bank.settings().size() == 2 && (bank.settings().at(other_id) == BankSettings{10, 12}) && (bank.settings().at(night_id) == BankSettings{100, 15}));
        bank.save_settings(other_id, 0, 0);
        assert((bank.settings().at(other_id) == BankSettings{0, 0}) && bank.settings().size() == 2);
        assert(throws_with([&] { bank.save_settings(other_id, 101, 0); }, "23514"));
        assert(throws_with([&] { bank.save_settings(other_id, 5, 16); }, "23514"));
        assert(throws_with([&] { bank.save_settings(GuidHex::format(Guid{9, 9, 9, 9}), 5, 1); }, "23503"));
        assert((bank.settings().at(other_id) == BankSettings{0, 0}));
        bank.save_settings(other_id, 25, 4);
    }
    std::cout << "  [ok] a guild's tax settings are upserted and read back; out-of-range values and unknown guilds are refused\n";

    // A disband takes the account and the settings with it; the ledger of what went through the bank stays (migration 131).
    const auto other_rows = bank.ledger(other_id, 0, 8).size();
    assert(other_rows > 0);
    const auto disband_guild = [&](const Guid& guid) {
        auto session = database.session();
        return GuildStore::disband(session, guid);
    };
    assert(disband_guild(other) && !disband_guild(other));
    assert(bank.balances().count(other_id) == 0 && bank.ledger(other_id, 0, 8).size() == other_rows && bank.settings().count(other_id) == 0 &&
           bank.settings().count(night_id) == 1);
    std::cout << "  [ok] a disband takes the guild's bank and settings with it; its ledger stays\n";

    // Migration 79 on a bank that already has rows: their kind comes from the sign (the bank was deposits and withdrawals before 79), the old
    // 4-argument guild.bank_adjust is gone and the 5-argument one writes the kind.
    {
        const aoc::test::OwnDatabase old_schema(url, "aoc_test_guild_bank_kinds", aoc::test::OwnDatabase::Mode::Empty);
        Database old(old_schema.url());
        std::vector<Migration> before;
        for (const auto& migration : migrations())
            if (migration_module_of(migration) == "core" && migration.version <= 78) before.push_back(migration);
        assert(apply_schema(old, before) == 78);
        old.session().exec("insert into characters (id, name, class_name, level) values ($1,'Anna','Cleric',12)", {kAnna});
        // GuildStore::create calls guild.guild_create (migration 160), which a database at 78 does not have: the guild row as 78 knew it.
        old.session().exec("insert into guild.guilds (guid, name, capacity, created_at, leader) values ($1, 'Night Watch', 50, 1770000000, $2)",
                           {night_id, kAnna});
        old.session().exec("select guild.bank_adjust($1, null, 'Anna', 500::bigint)", {night_id});
        old.session().exec("select guild.bank_adjust($1, null, 'Anna', -120::bigint)", {night_id});
        assert(apply_schema(old) == 233);
        GuildBankStore migrated(old);
        const auto rows = migrated.ledger(night_id, 0, 8);
        assert(rows.size() == 2 && rows[0].kind == "withdraw" && rows[0].delta == -120 && rows[1].kind == "deposit" && rows[1].delta == 500);
        assert(old.session().exec("select count(*) from pg_proc where proname = 'bank_adjust'").integer(0, 0) == 1);
        assert(migrated.settings().empty() && migrated.balances().at(night_id) == 380);
    }
    std::cout << "  [ok] migration 79 gives the rows of a bank in use their kind and replaces guild.bank_adjust\n";
    std::cout << "test_guild_bank_store: ok\n";
    return 0;
}
