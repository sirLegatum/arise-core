// Unit and Postgres integration tests for weekly freehold upkeep
// (config/freeholds.json, FreeholdUpkeepSettings, FreeholdUpkeepStore, FreeholdUpkeep, migration 220).
#include "features/freeholds/data/freehold_estate_catalog.h"
#include "features/freeholds/data/freehold_upkeep_settings.h"
#include "features/freeholds/net/freehold_upkeep.h"
#include "features/freeholds/storage/freehold_store.h"
#include "features/freeholds/storage/freehold_upkeep_store.h"
#include "storage/postgres/money_tag.h"
#include "storage/postgres/schema.h"
#include "storage/postgres/wallet_adjust.h"
#include "tests/pg_test_schema.h"

#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

using namespace aoc::freeholds;
using namespace aoc::storage::pg;

namespace {

void check(bool cond, const std::string& msg) {
    if (!cond) throw std::runtime_error("FAILED: " + msg);
}

constexpr uint64_t kCopper = 0x5429e4107d6e0000ULL;
constexpr int64_t kSmallEstate = 0x5429e75deb170004LL;   // Miraleth_S_101
constexpr int64_t kMedEstate = 0x5429e75e12d50020LL;     // Halcyon_M_119
constexpr int64_t kLargeEstate = 0x5429e75dee860009LL;   // Miraleth_L_2
constexpr int64_t kCityNode = 0x5429e4107d6e0001LL;

FreeholdEstateCatalog make_test_catalog() {
    const std::string json = R"({
        "records": [
            {"guid": "0x5429e75deb170004", "name": "Miraleth_S_101", "replication_id": 1, "box": null, "placement": null},
            {"guid": "0x5429e75e12d50020", "name": "Halcyon_M_119", "replication_id": 2, "box": null, "placement": null},
            {"guid": "0x5429e75dee860009", "name": "Miraleth_L_2", "replication_id": 3, "box": null, "placement": null}
        ]
    })";
    return FreeholdEstateCatalog::from_json(json);
}

struct FakeUpkeepRepo final : IFreeholdUpkeepRepository {
    std::vector<FreeholdUpkeepEntry> entries;
    std::map<int64_t, FreeholdChargeResult> next_charge;
    std::map<int64_t, FreeholdEvictResult> next_evict;
    std::vector<std::tuple<int64_t, std::string, int64_t>> charge_calls;
    std::vector<std::tuple<int64_t, std::string, std::string>> evict_calls;
    std::vector<std::tuple<int64_t, int64_t, std::optional<int64_t>>> set_due_calls;
    bool list_called = false;
    bool set_due_result = true;

    std::vector<FreeholdUpkeepEntry> list() override {
        list_called = true;
        return entries;
    }

    FreeholdChargeResult charge(int64_t estate, const std::string& owner, uint64_t /*currency*/, int64_t copper,
                                int32_t /*period_seconds*/, int32_t /*grace_seconds*/) override {
        charge_calls.emplace_back(estate, owner, copper);
        const auto it = next_charge.find(estate);
        if (it == next_charge.end()) return {};
        return it->second;
    }

    FreeholdEvictResult evict(int64_t estate, const std::string& owner, const std::string& estate_name,
                              int64_t /*now_ms*/, int64_t /*expires_ms*/) override {
        evict_calls.emplace_back(estate, owner, estate_name);
        const auto it = next_evict.find(estate);
        if (it == next_evict.end()) return {};
        return it->second;
    }

    bool set_due(int64_t estate, int64_t due_epoch, std::optional<int64_t> grace_epoch) override {
        set_due_calls.emplace_back(estate, due_epoch, grace_epoch);
        return set_due_result;
    }
};

struct FakeUpkeepSink final : IFreeholdUpkeepSink {
    FreeholdEstateCatalog catalog = make_test_catalog();
    double rate = 1.0;
    uint64_t currency = kCopper;
    int64_t unix_sec = 1'780'000'000LL;
    double steady = 100.0;

    std::vector<std::tuple<std::string, uint64_t, int64_t>> balances;
    std::vector<std::tuple<std::string, std::string, std::string>> mails;
    std::vector<std::string> notified_mails;
    std::vector<std::tuple<int64_t, std::string, std::string, int32_t>> evictions;

    const FreeholdEstateCatalog& estates() override { return catalog; }
    double live_rate_factor() override { return rate; }
    uint64_t gold_currency() override { return currency; }
    int64_t now_seconds() override { return unix_sec; }
    int64_t now_ms() override { return unix_sec * 1000LL; }
    double steady_seconds() override { return steady; }

    void adopt_balance(const std::string& character_id, uint64_t cur, int64_t balance) override {
        balances.emplace_back(character_id, cur, balance);
    }

    bool send_mail(const std::string& character_id, const std::string& title, const std::string& body) override {
        mails.emplace_back(character_id, title, body);
        return true;
    }

    void notify_mail_delivered(const std::string& character_id) override {
        notified_mails.push_back(character_id);
    }

    void on_evicted(int64_t estate_id, const std::string& owner_character, const std::string& estate_name,
                    int32_t items_returned) override {
        evictions.emplace_back(estate_id, owner_character, estate_name, items_returned);
    }
};

void test_settings_and_billing() {
#ifdef AOC_TEST_CONFIG_FREEHOLDS
    const auto shipped = FreeholdUpkeepSettings::load(std::filesystem::path(AOC_TEST_CONFIG_FREEHOLDS));
    check(shipped.enabled, "shipped config/freeholds.json is enabled");
    check(shipped.period_seconds == 604800, "shipped period is 7 days");
    check(shipped.grace_seconds == 604800, "shipped grace is 7 days");
    check(shipped.check_interval_seconds == 300, "shipped check interval is 300s");
    check(shipped.gold_small == 10 && shipped.gold_medium == 15 && shipped.gold_large == 25,
          "shipped S/M/L gold bills are 10/15/25");
#endif

    FreeholdUpkeepSettings s;
    check(s.bill_copper(FreeholdVariant::Freehold01, 1.0) == 100'000, "small = 10g");
    check(s.bill_copper(FreeholdVariant::Freehold02, 1.0) == 150'000, "medium = 15g");
    check(s.bill_copper(FreeholdVariant::Freehold03, 1.0) == 250'000, "large = 25g");
    check(s.bill_copper(std::nullopt, 1.0) == 100'000, "unknown falls back to small");
    check(s.bill_copper(FreeholdVariant::Freehold03, 0.5) == 125'000, "half rate scales large to 12.5g");
    check(s.bill_copper(FreeholdVariant::Freehold03, 0.0) == 0, "rate 0 bills 0");
    check(s.bill_copper(FreeholdVariant::Freehold03, -1.0) == 0, "negative rate bills 0");
    check(s.bill_copper(FreeholdVariant::Freehold03, std::numeric_limits<double>::quiet_NaN()) == 0, "NaN rate bills 0");

    s.enabled = false;
    check(s.bill_copper(FreeholdVariant::Freehold03, 1.0) == 0, "disabled bills 0");

    check(FreeholdUpkeepSettings::format_copper(0) == "0c", "format 0c");
    check(FreeholdUpkeepSettings::format_copper(100'000) == "10g", "format 10g");
    check(FreeholdUpkeepSettings::format_copper(155'000) == "15g 50s", "format 15g 50s");
    check(FreeholdUpkeepSettings::format_copper(250'105) == "25g 1s 5c", "format 25g 1s 5c");
    check(FreeholdUpkeepSettings::format_remaining(0) == "due now", "format due now");
    check(FreeholdUpkeepSettings::format_remaining(90'000) == "1d 1h", "format 1d 1h");
    check(FreeholdUpkeepSettings::format_remaining(3'900) == "1h 5m", "format 1h 5m");

    std::string err;
    check(!FreeholdUpkeepSettings::parse("{bad json", &err).has_value() && !err.empty(), "bad JSON rejected");
    check(!FreeholdUpkeepSettings::parse(R"({"upkeep":{"period_seconds":10}})", &err).has_value(), "period < 60 rejected");
    const auto parsed = FreeholdUpkeepSettings::parse(
        R"({"upkeep":{"enabled":false,"period_seconds":120,"grace_seconds":180,"check_interval_seconds":30,"gold_small":1,"gold_medium":2,"gold_large":3}})");
    check(parsed.has_value() && !parsed->enabled && parsed->period_seconds == 120 && parsed->grace_seconds == 180 &&
              parsed->check_interval_seconds == 30 && parsed->gold_small == 1 && parsed->gold_medium == 2 &&
              parsed->gold_large == 3,
          "valid custom JSON parses cleanly");

    std::cout << "  [ok] settings & tiered billing\n";
}

void test_service_state_machine() {
    // (a) Disabled skips store completely
    {
        FreeholdUpkeepSettings s;
        s.enabled = false;
        FakeUpkeepRepo repo;
        FakeUpkeepSink sink;
        FreeholdUpkeep svc(s, repo, sink);
        const auto res = svc.tick(true);
        check(res && res->skipped_disabled && !repo.list_called, "disabled skips store");
    }

    // (b) Live rate 0 pauses upkeep completely
    {
        FreeholdUpkeepSettings s;
        FakeUpkeepRepo repo;
        FakeUpkeepSink sink;
        sink.rate = 0.0;
        FreeholdUpkeep svc(s, repo, sink);
        const auto res = svc.tick(true);
        check(res && res->skipped_rate_zero && !repo.list_called, "rate 0 skips store");
    }

    // (c) Full pass: 1 not due, 1 paid (Medium 15g), 1 overdue_started (Small 10g), 1 evict_due (Large 25g)
    {
        FreeholdUpkeepSettings s;
        s.check_interval_seconds = 300;
        FakeUpkeepRepo repo;
        FakeUpkeepSink sink;

        repo.entries = {
            FreeholdUpkeepEntry{kSmallEstate, "char_due_small", "Alice", sink.unix_sec - 10, std::nullopt, std::nullopt, 0},
            FreeholdUpkeepEntry{kMedEstate, "char_paid_med", "Bob", sink.unix_sec - 5, std::nullopt, std::nullopt, 2},
            FreeholdUpkeepEntry{kLargeEstate, "char_evict_large", "Charlie", sink.unix_sec - 700'000, sink.unix_sec - 10,
                                std::nullopt, 12},
        };
        repo.next_charge[kSmallEstate] =
            FreeholdChargeResult{FreeholdChargeOutcome::OverdueStarted, 0, sink.unix_sec - 10, sink.unix_sec + 604800};
        repo.next_charge[kMedEstate] =
            FreeholdChargeResult{FreeholdChargeOutcome::Paid, 50'000, sink.unix_sec + 604800, std::nullopt};
        repo.next_charge[kLargeEstate] =
            FreeholdChargeResult{FreeholdChargeOutcome::EvictDue, 0, sink.unix_sec - 700'000, sink.unix_sec - 10};
        repo.next_evict[kLargeEstate] = FreeholdEvictResult{true, 12, 2};

        FreeholdUpkeep svc(s, repo, sink);
        const auto first = svc.tick(false);
        check(first.has_value(), "first tick runs");
        check(first->checked == 3 && first->paid == 1 && first->overdue_started == 1 && first->evicted == 1 &&
                  first->items_returned == 12 && first->errors == 0,
              "summary counts match");
        // Verify tiered bills passed to store_.charge
        check(repo.charge_calls.size() == 3, "three estates charged");
        check(std::get<2>(repo.charge_calls[0]) == 100'000, "small billed 10g");
        check(std::get<2>(repo.charge_calls[1]) == 150'000, "medium billed 15g");
        check(std::get<2>(repo.charge_calls[2]) == 250'000, "large billed 25g");
        // Wallet adopted for paid owner
        check(sink.balances.size() == 1 && std::get<0>(sink.balances[0]) == "char_paid_med" &&
                  std::get<2>(sink.balances[0]) == 50'000,
              "paid owner balance adopted");
        // 2 direct mails sent (receipt + overdue warning), plus 1 eviction notification for eviction mails
        check(sink.mails.size() == 2, "receipt and overdue warning mails sent");
        check(std::get<0>(sink.mails[0]) == "char_due_small" &&
                  std::get<1>(sink.mails[0]).find("Overdue") != std::string::npos,
              "overdue warning sent to Alice");
        check(std::get<0>(sink.mails[1]) == "char_paid_med" &&
                  std::get<1>(sink.mails[1]).find("Paid") != std::string::npos,
              "receipt sent to Bob");
        check(sink.evictions.size() == 1 && std::get<0>(sink.evictions[0]) == kLargeEstate &&
                  std::get<3>(sink.evictions[0]) == 12,
              "eviction callback fired");
        check(sink.notified_mails.size() == 1 && sink.notified_mails[0] == "char_evict_large",
              "mail delivery notified for evicted owner");

        // Cadence gating: immediate second tick(false) is skipped
        sink.steady += 10.0;
        check(!svc.tick(false).has_value(), "cadence gates tick before check_interval_seconds");
        // Advancing past check_interval_seconds runs again
        sink.steady += 300.0;
        repo.entries.clear();
        const auto second = svc.tick(false);
        check(second.has_value() && second->checked == 0, "tick runs again after interval");

        // Status lines & set_due_hours
        repo.entries = {
            FreeholdUpkeepEntry{kSmallEstate, "char_a", "Alice", sink.unix_sec + 3600, std::nullopt, std::nullopt, 3},
        };
        const auto lines = svc.status_lines("miraleth");
        check(lines.size() == 2 && lines[1].find("Miraleth_S_101") != std::string::npos &&
                  lines[1].find("Small") != std::string::npos,
              "status_lines formats matching estate");
        const auto msg = svc.set_due_hours("Miraleth_S_101", -2.0, std::nullopt);
        check(msg.find("Miraleth_S_101") != std::string::npos && repo.set_due_calls.size() == 1 &&
                  std::get<0>(repo.set_due_calls[0]) == kSmallEstate &&
                  std::get<1>(repo.set_due_calls[0]) == sink.unix_sec - 7200 &&
                  !std::get<2>(repo.set_due_calls[0]).has_value(),
              "set_due_hours delegates to store");
    }

    std::cout << "  [ok] FreeholdUpkeep service state machine\n";
}

void test_postgres_integration(const std::string& base_url) {
    const aoc::test::OwnDatabase own(base_url, "aoc_test_freehold_upkeep", aoc::test::OwnDatabase::Mode::Empty);
    Database db(own.url());
    check(apply_schema(db) == 233, "apply_schema reaches version 233");

    // Seed account and two characters
    const std::string acct1 = "11111111-1111-1111-1111-111111111111";
    const std::string acct2 = "22222222-2222-2222-2222-222222222222";
    const std::string char1 = "00000000000000000000000000000001";
    const std::string char2 = "00000000000000000000000000000002";
    {
        auto s = db.session();
        s.exec("insert into account.accounts (id, username, password_hash, status) values ($1::uuid, 'upkeep_u1', 'x', 'active')",
               {acct1});
        s.exec("insert into account.accounts (id, username, password_hash, status) values ($1::uuid, 'upkeep_u2', 'x', 'active')",
               {acct2});
        s.exec("insert into player.characters (id, account_id, name, world_id) values ($1, $2::uuid, 'Alice', 'test')",
               {char1, acct1});
        s.exec("insert into player.characters (id, account_id, name, world_id) values ($1, $2::uuid, 'Bob', 'test')",
               {char2, acct2});
    }

    FreeholdStore fh_store(db);
    FreeholdUpkeepStore upkeep_store(db);

    // Grant Small estate to Alice, Large estate to Bob
    check(fh_store.grant(kSmallEstate, char1).outcome == aoc::storage::FreeholdWriteOutcome::Written, "grant Alice small");
    check(fh_store.grant(kLargeEstate, char2).outcome == aoc::storage::FreeholdWriteOutcome::Written, "grant Bob large");

    // Initial due time is ~7 days in the future -> not_due
    {
        const auto listed = upkeep_store.list();
        check(listed.size() == 2, "2 freeholds listed");
        const auto c = upkeep_store.charge(kSmallEstate, char1, kCopper, 100'000, 604800, 604800);
        check(c.outcome == FreeholdChargeOutcome::NotDue, "freshly granted freehold is not due yet");
    }

    // Give Alice 15g (150,000 copper), move due into the past -> Paid (10g deducted, 5g left, ledger row written)
    {
        auto s = db.session();
        adjust_wallet(s, char1, kCopper, 150'000, MoneyTag{MoneyReason::GmGive, PartyKind::System, "", char1});
    }
    const int64_t now_epoch = db.session().exec("select extract(epoch from now())::bigint").integer(0, 0);
    check(upkeep_store.set_due(kSmallEstate, now_epoch - 60, std::nullopt), "set_due moves Alice into past");
    {
        const auto c = upkeep_store.charge(kSmallEstate, char1, kCopper, 100'000, 604800, 604800);
        check(c.outcome == FreeholdChargeOutcome::Paid && c.balance == 50'000 && !c.grace_epoch.has_value() &&
                  c.due_epoch.has_value() && *c.due_epoch > now_epoch + 600'000,
              "Alice paid 10g, 5g left, due advanced ~7 days");
        const auto ledger_count =
            db.session().exec("select count(*) from economy.money_ledger where holder_kind = 'character' and holder = $1 and reason = 'freehold_upkeep' and delta = -100000",
                              {char1}).integer(0, 0);
        check(ledger_count == 1, "money_ledger recorded freehold_upkeep -100000");
        // Zero-copper bill branch (e.g. gold_small = 0) advances due date without touching wallet or failing column lookup
        check(upkeep_store.set_due(kSmallEstate, now_epoch - 30, std::nullopt), "set_due for zero-copper branch");
        const auto c0 = upkeep_store.charge(kSmallEstate, char1, kCopper, 0, 604800, 604800);
        check(c0.outcome == FreeholdChargeOutcome::Paid && c0.balance == 50'000, "zero-copper bill returns current balance and Paid");
    }

    // Move Alice due into the past again (only 5g left, bill 10g) -> OverdueStarted -> OverdueWaiting -> top up -> Paid
    check(upkeep_store.set_due(kSmallEstate, now_epoch - 60, std::nullopt), "set_due moves Alice into past again");
    {
        const auto c1 = upkeep_store.charge(kSmallEstate, char1, kCopper, 100'000, 604800, 604800);
        check(c1.outcome == FreeholdChargeOutcome::OverdueStarted && c1.grace_epoch.has_value() &&
                  *c1.grace_epoch > now_epoch + 600'000,
              "insufficient gold starts 7-day grace");
        const auto c2 = upkeep_store.charge(kSmallEstate, char1, kCopper, 100'000, 604800, 604800);
        check(c2.outcome == FreeholdChargeOutcome::OverdueWaiting, "second check during grace waits");
        {
            auto s = db.session();
            adjust_wallet(s, char1, kCopper, 200'000, MoneyTag{MoneyReason::GmGive, PartyKind::System, "", char1});
        }
        const auto c3 = upkeep_store.charge(kSmallEstate, char1, kCopper, 100'000, 604800, 604800);
        check(c3.outcome == FreeholdChargeOutcome::Paid && c3.balance == 150'000 && !c3.grace_epoch.has_value(),
              "paying during grace clears grace and succeeds");
    }

    // Eviction with 15 chest items (2 mails: 10 + 5), 1 plant, and 1 untouched city warehouse item
    {
        auto s = db.session();
        for (int i = 0; i < 15; ++i) {
            const std::string inst = "aaaa00000000000000000000000000" + std::string(i < 10 ? "0" : "") + std::to_string(i);
            s.exec("insert into item.warehouse_items (character_id, node_id, container_record, slot, instance_id, item_id, variation_id, quantity, enchantment)"
                   " values ($1, $2::numeric, 1001, $3, $4, 6133267562186350592, 0, $5, 2)",
                   {char1, std::to_string(static_cast<uint64_t>(kSmallEstate)), std::to_string(i), inst, std::to_string(i + 1)});
        }
        // Separate city warehouse item (must remain untouched)
        s.exec("insert into item.warehouse_items (character_id, node_id, container_record, slot, instance_id, item_id, variation_id, quantity)"
               " values ($1, $2::numeric, 1001, 0, 'bbbb0000000000000000000000000001', 6133267562186350592, 0, 7)",
               {char1, std::to_string(static_cast<uint64_t>(kCityNode))});
        // Plant on Alice's freehold (must cascade-delete)
        s.exec("insert into node.freehold_plants (id, estate, record, x, y, z, yaw, rarity, planted_at)"
               " values ('33333333-3333-3333-3333-333333333333'::uuid, $1::numeric, 12345, 0, 0, 0, 0, 1, now())",
               {std::to_string(static_cast<uint64_t>(kSmallEstate))});
    }
    // Check chest_items count in upkeep_list
    {
        const auto listed = upkeep_store.list();
        bool found_alice = false;
        for (const auto& e : listed) {
            if (e.estate == kSmallEstate) {
                found_alice = true;
                check(e.chest_items == 15 && e.owner_name == "Alice", "list reports 15 chest items and owner name");
            }
        }
        check(found_alice, "Alice estate present in list");
    }
    // Drain Alice's gold, expire both due and grace -> EvictDue -> evict
    {
        auto s = db.session();
        adjust_wallet(s, char1, kCopper, -150'000, MoneyTag{MoneyReason::GmSet, PartyKind::System, "", char1});
    }
    check(upkeep_store.set_due(kSmallEstate, now_epoch - 700'000, now_epoch - 60), "expire Alice due & grace");
    {
        const auto c = upkeep_store.charge(kSmallEstate, char1, kCopper, 100'000, 604800, 604800);
        check(c.outcome == FreeholdChargeOutcome::EvictDue, "expired grace with no gold returns EvictDue");

        const int64_t now_ms = now_epoch * 1000LL;
        const auto ev = upkeep_store.evict(kSmallEstate, char1, "Miraleth_S_101", now_ms, now_ms + 2'592'000'000LL);
        check(ev.evicted && ev.items_returned == 15 && ev.mails_sent == 2, "evict returned 15 items across 2 mails");

        auto s = db.session();
        check(s.exec("select count(*) from node.freehold_owners where estate = $1::numeric",
                     {std::to_string(static_cast<uint64_t>(kSmallEstate))}).integer(0, 0) == 0,
              "owner row deleted");
        check(s.exec("select count(*) from node.freehold_plants where estate = $1::numeric",
                     {std::to_string(static_cast<uint64_t>(kSmallEstate))}).integer(0, 0) == 0,
              "plants cascade-deleted");
        check(s.exec("select count(*) from item.warehouse_items where character_id = $1 and node_id = $2::numeric",
                     {char1, std::to_string(static_cast<uint64_t>(kSmallEstate))}).integer(0, 0) == 0,
              "freehold chest emptied");
        check(s.exec("select count(*) from item.warehouse_items where character_id = $1 and node_id = $2::numeric",
                     {char1, std::to_string(static_cast<uint64_t>(kCityNode))}).integer(0, 0) == 1,
              "city warehouse untouched");
        check(s.exec("select count(*) from player.mail where character_id = $1", {char1}).integer(0, 0) == 2,
              "2 eviction mails created");
        check(s.exec("select count(*) from item.mail_items mi join player.mail m on m.id = mi.mail_id where m.character_id = $1",
                     {char1}).integer(0, 0) == 15,
              "all 15 items attached to mails");
        check(s.exec("select count(*) from item.instances where instance_id like 'aaaa%' and location = 'item.mail_items'")
                      .integer(0, 0) == 15,
              "item.instances moved all 15 instances to item.mail_items");
    }

    // Eviction with 0 chest items (Bob) still sends 1 eviction notice mail
    check(upkeep_store.set_due(kLargeEstate, now_epoch - 700'000, now_epoch - 60), "expire Bob due & grace");
    {
        const auto c = upkeep_store.charge(kLargeEstate, char2, kCopper, 250'000, 604800, 604800);
        check(c.outcome == FreeholdChargeOutcome::EvictDue, "Bob EvictDue");
        const int64_t now_ms = now_epoch * 1000LL;
        const auto ev = upkeep_store.evict(kLargeEstate, char2, "Miraleth_L_2", now_ms, now_ms + 2'592'000'000LL);
        check(ev.evicted && ev.items_returned == 0 && ev.mails_sent == 1, "empty-chest eviction sends 1 notice mail");
        check(db.session().exec("select count(*) from player.mail where character_id = $1", {char2}).integer(0, 0) == 1,
              "Bob received 1 eviction notice mail");
    }

    std::cout << "  [ok] Postgres integration (charge, grace, recovery, atomic chest-to-mail eviction)\n";
}

}  // namespace

int main() {
    try {
        test_settings_and_billing();
        test_service_state_machine();
        const char* url = std::getenv("AOC_DATABASE_URL");
        if (url && *url) {
            test_postgres_integration(url);
        } else {
            std::cout << "  [skip] Postgres integration (set AOC_DATABASE_URL to run it)\n";
        }
        std::cout << "test_freehold_upkeep: ALL PASSED\n";
        return 0;
    } catch (const std::exception& ex) {
        std::cerr << "test_freehold_upkeep FAILED: " << ex.what() << "\n";
        return 1;
    }
}
