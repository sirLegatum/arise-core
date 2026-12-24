#ifdef NDEBUG
#undef NDEBUG
#endif
// Round-trips a ground loot pile through Postgres (docs/persistence.md,
// docs/gathering-wire.md "Ground LootPile"), and a killed player's ash pile (migration 133,
// docs/player-death-ashes.md): its kind, owner name, whether the owner was corrupted, and yaw, every item whole (GUID, durability, creation state),
// the rule that follows the kind (a non-owner takes from a Player pile, not from an ordinary one), the write in a
// caller's transaction -- committed with it, taken back with it, and taken back when the COMMIT itself is refused
// after an inventory save took the item out of the bags -- and a pile row that predates 133 reading as ordinary.
//
// Runs in a database of its own (aoc::test::OwnDatabase, pg_test_schema.h), so it
// never migrates or writes into whatever the target database
// already holds. Needs AOC_DATABASE_URL and skips without one, the
// same as every other Postgres test.
#include "tests/pg_test_schema.h"
#include "items/inventory_session.h"
#include "storage/postgres/character_store.h"
#include "storage/postgres/inventory_repository.h"
#include "storage/postgres/loot_pile_store.h"
#include "storage/postgres/schema.h"

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <iostream>
#include <map>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>

using namespace aoc::storage::pg;
using aoc::items::CrateOrigin;
using aoc::items::EquipSlot;
using aoc::items::InventorySession;
using aoc::items::ItemCreationState;
using aoc::items::ItemInstance;
using aoc::items::ItemVariant;
using aoc::items::PostgresInventoryRepository;
using aoc::items::StartingEquipmentCatalog;
using aoc::items::StartingItem;

int main() {
    const char* url = std::getenv("AOC_DATABASE_URL");
    if (!url || !*url) {
        std::cout << "test_loot_pile_store: skipped (set AOC_DATABASE_URL to run it)\n";
        return 0;
    }

    const aoc::test::OwnDatabase schema(url, "aoc_test_loot_pile_store");
    Database database(schema.url());
    apply_schema(database);

    CharacterStore characters(database);
    const auto owner = "test-loot-" + std::to_string(std::random_device{}());
    CharacterRecord record;
    record.id = owner;
    record.name = "PileOwner";
    record.world_id = "na-east-live-01";
    record.class_name = "Ranger";
    record.race_name = "Kaelar";
    record.gender_name = "Male";
    characters.save(record);

    LootPileStore piles(database);
    assert(piles.load().empty());

    // The writes a take and a death make go in a transaction of the caller's (the statics of LootPileStore, which the server composes with the inventory save,
    // loot_piles.inl): each helper is one of them in a transaction of its own, committed, and a throw inside it takes it back.
    const auto in_transaction = [&](const std::function<void(Session&)>& write) {
        auto session = database.session();
        Transaction transaction(session);
        write(session);
        transaction.commit();
    };
    const auto insert_pile = [&](const std::string& id, const aoc::world::LootPile& pile, double x, double y, double z, double expiry_seconds, double yaw) {
        in_transaction([&](Session& session) { LootPileStore::insert_new(session, id, pile, x, y, z, expiry_seconds, yaw); });
    };
    const auto remove_item = [&](const std::string& id, uint32_t slot, uint32_t expected_quantity) {
        in_transaction([&](Session& session) { LootPileStore::remove_item(session, id, slot, expected_quantity); });
    };
    const auto set_item_quantity = [&](const std::string& id, uint32_t slot, uint32_t expected_quantity, uint32_t quantity) {
        in_transaction([&](Session& session) { LootPileStore::set_item_quantity(session, id, slot, expected_quantity, quantity); });
    };

    // Migration 133 puts the pile items under the instance registry (item.instances): every write below keeps it in step.
    const auto registered = [&] {
        return database.session().exec("select coalesce(string_agg(instance_id, ',' order by instance_id), '') from item.instances"
                                       " where location = 'item.loot_pile_items'").text(0, 0);
    };
    assert(registered().empty());

    // ── A 2-item round trip ────────────────────────────────────────────────
    std::map<uint32_t, aoc::world::LootPileItem> items;
    items.emplace(0, aoc::world::LootPileItem{{0x5429e50c59040156ULL, 0}, 3, 50, "inst-a"});
    items.emplace(1, aoc::world::LootPileItem{{0x5429e69540ee0138ULL, 2}, 1, 100, "inst-b"});
    aoc::world::LootPile pile(owner, items);
    piles.save("pile-1", pile, 100.5, -200.25, 30.0, 300);
    assert(registered() == "inst-a,inst-b");

    auto loaded = piles.load();
    assert(loaded.size() == 1);
    assert(loaded[0].id == "pile-1");
    assert(loaded[0].pile.owner_character_id() == owner);
    assert(loaded[0].pile.items().size() == 2);
    assert(loaded[0].x == 100.5 && loaded[0].y == -200.25 && loaded[0].z == 30.0);
    assert(loaded[0].remaining_seconds > 290 && loaded[0].remaining_seconds <= 300);
    const auto& slot0 = loaded[0].pile.items().at(0);
    assert(slot0.variant.item_id == 0x5429e50c59040156ULL && slot0.quantity == 3 &&
           slot0.quality == 50 && slot0.instance_id == "inst-a");
    const auto& slot1 = loaded[0].pile.items().at(1);
    assert(slot1.variant.item_id == 0x5429e69540ee0138ULL && slot1.variant.variation_id == 2);

    // ── set_item_quantity: a partial take, same row, same instance id ──────
    set_item_quantity("pile-1", 0, 3, 1);
    assert(registered() == "inst-a,inst-b");  // the instance stays when only its count changes
    loaded = piles.load();
    assert(loaded.size() == 1 && loaded[0].pile.items().size() == 2);
    const auto& slot0_after = loaded[0].pile.items().at(0);
    assert(slot0_after.quantity == 1 && slot0_after.instance_id == "inst-a");

    // ── remove_item: one slot, the rest stays ──────────────────────────────
    remove_item("pile-1", 0, 1);
    assert(registered() == "inst-b");
    loaded = piles.load();
    assert(loaded.size() == 1 && loaded[0].pile.items().size() == 1);
    assert(loaded[0].pile.items().count(1) == 1);

    // ── A slot that is not what the caller's memory says is refused and nothing changes (the take from a pile checks its rows) ──
    {
        const auto refused = [](const auto& call) {
            try {
                call();
            } catch (const aoc::storage::pg::LootPileRowsDiffer&) {
                return true;
            }
            return false;
        };
        // "pile-1" now holds slot 1 only: one of inst-b.
        assert(refused([&] { remove_item("pile-1", 1, 2); }));        // holds 1, not 2
        assert(refused([&] { set_item_quantity("pile-1", 1, 2, 1); }));
        assert(refused([&] { remove_item("pile-1", 0, 1); }));        // the slot is gone already: a take of it twice
        assert(refused([&] { set_item_quantity("pile-1", 0, 3, 1); }));  // a partial take of it (1 of the 3 it held) as well; leaving 1 of 1 is no take (22023, migration 164)
        loaded = piles.load();
        assert(loaded.size() == 1 && loaded[0].pile.items().size() == 1 && loaded[0].pile.items().at(1).quantity == 1);
        // In the caller's transaction a refusal is a throw that leaves the transaction to roll back: the write before it goes too.
        {
            auto session = database.session();
            Transaction transaction(session);
            LootPileStore::remove_item(session, "pile-1", 1, 1);  // a write that stands in the transaction
            assert(refused([&] { LootPileStore::remove_item(session, "pile-1", 1, 1); }));  // the slot is gone now: refused
            // no commit: rolled back
        }
        assert(piles.load().size() == 1 && piles.load()[0].pile.items().size() == 1);

        // find: the pile as it is stored, or nothing.
        const auto found = piles.find("pile-1");
        assert(found && found->id == "pile-1" && found->pile.owner_character_id() == owner && found->pile.items().size() == 1);
        assert(found->pile.items().at(1).quantity == 1 && found->pile.items().at(1).instance_id == "inst-b");
        assert(found->x == 100.5 && found->y == -200.25 && found->z == 30.0 && found->remaining_seconds > 290 && found->remaining_seconds <= 300);
        assert(!piles.find("no-such-pile"));
    }

    // ── remove: the whole pile, items included ─────────────────────────────
    piles.remove("pile-1");
    assert(piles.load().empty() && registered().empty());
    assert(!piles.find("pile-1"));
    {
        // A pile past its expiry has no row to find, though it has not been swept yet.
        piles.save("pile-old", aoc::world::LootPile(owner, {{0, aoc::world::LootPileItem{{1, 0}, 1, 1, "inst-o"}}}), 0, 0, 0, 0);
        assert(!piles.find("pile-old"));
        piles.remove("pile-old");
    }

    // ── A position keeps its fractional centimetres: what is read back is what was given, bit for bit. A treasure dig compares the row it reads
    //    back with the socket it was placed at (features/quests/treasure_map_persistence.cpp, validate_live_pile). ──
    {
        const double x = -823753.393137246, y = 579155.2239798317, z = 11843.560463974014, yaw = 1.2345678901234567;
        piles.save("pile-fraction-save", aoc::world::LootPile(owner, {{0, aoc::world::LootPileItem{{1, 0}, 1, 1, "inst-fs"}}}), x, y, z, 300);
        const auto saved = piles.find("pile-fraction-save");
        assert(saved && saved->x == x && saved->y == y && saved->z == z);
        insert_pile("pile-fraction-new", aoc::world::LootPile(owner, {{0, aoc::world::LootPileItem{{1, 0}, 1, 1, "inst-fn"}}}), x, y, z, 300, yaw);
        const auto inserted = piles.find("pile-fraction-new");
        assert(inserted && inserted->x == x && inserted->y == y && inserted->z == z && inserted->yaw == yaw);
        piles.remove("pile-fraction-save");
        piles.remove("pile-fraction-new");
        assert(piles.load().empty() && registered().empty());
    }

    // ── The same three in a caller's open transaction (a take's companion): they commit with it, and roll back with it ──
    {
        std::map<uint32_t, aoc::world::LootPileItem> two;
        two.emplace(0, aoc::world::LootPileItem{{1, 0}, 5, 1, "inst-e"});
        two.emplace(1, aoc::world::LootPileItem{{2, 0}, 1, 1, "inst-f"});
        piles.save("pile-tx", aoc::world::LootPile(owner, two), 0, 0, 0, 300);
        {
            auto session = database.session();
            Transaction transaction(session);
            LootPileStore::set_item_quantity(session, "pile-tx", 0, 5, 2);
            LootPileStore::remove_item(session, "pile-tx", 1, 1);
            transaction.commit();
        }
        loaded = piles.load();
        assert(loaded.size() == 1 && loaded[0].pile.items().size() == 1 && loaded[0].pile.items().at(0).quantity == 2);
        assert(registered() == "inst-e");
        {
            auto session = database.session();
            Transaction transaction(session);
            LootPileStore::remove(session, "pile-tx");
            // no commit: rolled back
        }
        assert(piles.load().size() == 1 && registered() == "inst-e");
        {
            auto session = database.session();
            Transaction transaction(session);
            LootPileStore::remove(session, "pile-tx");
            transaction.commit();
        }
        assert(piles.load().empty() && registered().empty());
    }

    // ── An ordinary pile reads back as one: kind Ordinary, no owner name, yaw 0, no item instance; only its owner takes ──
    {
        piles.save("pile-ordinary", aoc::world::LootPile(owner, {{0, aoc::world::LootPileItem{{1, 0}, 4, 9, "inst-o"}}}), 5, 6, 7, 300);
        const auto rows = piles.load();
        assert(rows.size() == 1 && rows[0].id == "pile-ordinary");
        assert(rows[0].pile.kind() == aoc::world::LootPileKind::Ordinary && rows[0].pile.owner_name().empty() && rows[0].yaw == 0 && !rows[0].pile.owner_corrupted());
        assert(!rows[0].pile.items().at(0).instance);
        auto read_back = rows[0].pile;
        bool refused = false;
        try { read_back.take(0, "inst-o", "someone-else", 1); } catch (const std::invalid_argument&) { refused = true; }
        assert(refused && read_back.items().at(0).quantity == 4);  // a non-owner is refused, and nothing was taken
        assert(read_back.take(0, "inst-o", owner, 1).quantity == 1);
        piles.remove("pile-ordinary");
    }

    // ── A player's ash pile (migration 136): kind, owner name, owner_corrupted, yaw and every item whole -- GUID, durability, creation state, crate origin, custom data ──
    const auto id_of = [](uint64_t n) {
        char text[40];
        std::snprintf(text, sizeof text, "%032llx", static_cast<unsigned long long>(n));
        return std::string(text);
    };
    ItemInstance blade;
    blade.id = id_of(0xA51001);
    blade.variant = {0x5429e50c59040156ULL, 0x5429e69540ee0138ULL};
    // Retail's pile item keeps its Durability 33 (captured_playerlootpile_payload_224_pkt72.meta.txt); a grant_item would have minted a fresh one.
    blade.creation = ItemCreationState{3, 33.0f, 639000000123456789ULL};
    blade.quantity = 1;
    blade.enchantment = 7;
    blade.custom_data = {{6, "58.534733"}, {7, "7.179314"}};
    blade.crate = CrateOrigin{id_of(0xC4A7E), 0x5429e5ffffffff01ULL};
    ItemInstance bow;
    bow.id = id_of(0xA51002);
    bow.variant = {0x5429e50c59040157ULL, 0};
    bow.creation = ItemCreationState{0, 0.1f, 639000000987654321ULL};  // 0.1f: a float that is no short decimal, to prove it comes back to the bit
    bow.quantity = 6;
    {
        std::map<uint32_t, aoc::world::LootPileItem> held;
        held.emplace(0, aoc::world::LootPileItem::from_instance(blade));
        held.emplace(1, aoc::world::LootPileItem::from_instance(bow));
        held.emplace(2, aoc::world::LootPileItem{{0x77, 0}, 2, 50, "inst-roll"});  // a fresh roll beside them: its item column stays NULL
        // The yaw goes as std::to_string writes it, six decimals: a heading in degrees needs no more.
        insert_pile("ash-1", aoc::world::LootPile(owner, held, aoc::world::LootPileKind::Player, "Ashen Anna", true), 100.5, -200.25, 30.0, 3600, 123.456789);

        auto rows = piles.load();
        assert(rows.size() == 1 && rows[0].id == "ash-1");
        const auto& ash = rows[0].pile;
        assert(ash.kind() == aoc::world::LootPileKind::Player && ash.owner_name() == "Ashen Anna" && ash.owner_character_id() == owner);
        assert(ash.owner_corrupted());  // bIsOwnerCorrupted outlives a restart: the owner's Corruption is off by the time the pile is read back
        assert(rows[0].yaw == 123.456789 && rows[0].x == 100.5 && rows[0].y == -200.25 && rows[0].z == 30.0);
        assert(rows[0].remaining_seconds > 3590 && rows[0].remaining_seconds <= 3600);
        assert(ash.items().size() == 3);
        const auto& first = ash.items().at(0);
        assert(first.instance && *first.instance == blade);  // the whole ItemInstance, field for field
        assert(first.instance->creation->durability == 33.0f && first.instance->creation->creation_time == 639000000123456789ULL);
        assert(first.instance_id == blade.id && first.variant == blade.variant && first.quantity == 1 && first.quality == 3);
        const auto& second = ash.items().at(1);
        assert(second.instance && *second.instance == bow && second.instance->creation->durability == 0.1f);
        assert(second.quantity == 6 && second.quality == 0);
        const auto& roll = ash.items().at(2);
        assert(!roll.instance && roll.instance_id == "inst-roll" && roll.quantity == 2 && roll.quality == 50);

        // The kind came back with the row, so the rule that follows it does: someone who is not the owner takes from the pile as it was loaded.
        auto read_back = rows[0].pile;
        const auto stolen = read_back.take(0, blade.id, "someone-else", 1);
        assert(stolen.instance && *stolen.instance == blade);
        assert(read_back.items().count(0) == 0 && read_back.items().size() == 2);

        // A partial take, written the way a take does: the count column and the count inside the stored item move together, the rest of the item does not.
        set_item_quantity("ash-1", 1, 6, 2);
        set_item_quantity("ash-1", 2, 2, 1);
        rows = piles.load();
        const auto& bow_left = rows[0].pile.items().at(1);
        assert(bow_left.quantity == 2 && bow_left.instance && bow_left.instance->quantity == 2 && bow_left.instance->id == bow.id);
        assert(bow_left.instance->creation == bow.creation && bow_left.instance->variant == bow.variant);
        // Read back as the count column (load reads that one), so the stored item's own count is looked at in the row.
        assert(database.session().exec("select item->>'quantity' from loot_pile_items where pile_id = 'ash-1' and slot = 1").text(0, 0) == "2");
        assert(database.session().exec("select item is null from loot_pile_items where pile_id = 'ash-1' and slot = 2").boolean(0, 0));
        const auto& roll_left = rows[0].pile.items().at(2);
        assert(roll_left.quantity == 1 && !roll_left.instance);
        remove_item("ash-1", 0, 1);
        assert(piles.load()[0].pile.items().size() == 2);
        piles.remove("ash-1");
        assert(piles.load().empty());
    }

    // ── insert_new writes inside the caller's transaction: a commit keeps the pile, no commit takes it back; `save` replaces a pile whole ──
    {
        const auto ash_of = [&](const ItemInstance& item) {
            return aoc::world::LootPile(owner, {{0, aoc::world::LootPileItem::from_instance(item)}}, aoc::world::LootPileKind::Player, "Ashen Anna");
        };
        {
            auto session = database.session();
            Transaction transaction(session);
            LootPileStore::insert_new(session, "ash-tx", ash_of(blade), 1, 2, 3, 3600, 45.5);
            // no commit: rolled back
        }
        assert(piles.load().empty());
        {
            auto session = database.session();
            Transaction transaction(session);
            LootPileStore::insert_new(session, "ash-tx", ash_of(blade), 1, 2, 3, 3600, 45.5);
            transaction.commit();
        }
        auto rows = piles.load();
        assert(rows.size() == 1 && rows[0].yaw == 45.5 && *rows[0].pile.items().at(0).instance == blade);
        // `save` over the same id replaces the pile whole, items included, and draws it at yaw 0 (insert_new refuses an id that has a row, below).
        piles.save("ash-tx", ash_of(bow), 1, 2, 3, 3600);
        rows = piles.load();
        assert(rows.size() == 1 && rows[0].yaw == 0 && rows[0].pile.items().size() == 1 && *rows[0].pile.items().at(0).instance == bow);
        piles.remove("ash-tx");
        assert(piles.load().empty());

        // ── A death composed as the server composes it: the pile is the companion of the inventory save that takes the item out of the bags ──
        //     postgres_inventory().with_companion([&](Session& session) { LootPileStore::insert_new(session, ...); }, [&] { bag.remove_item(...); });
        std::map<std::string, std::vector<StartingItem>> starter_records{{"Ranger", {StartingItem{EquipSlot::Chest, ItemVariant{0x1001, 0}}}}};
        StartingEquipmentCatalog catalog(starter_records);
        catalog.allow_item(ItemVariant{0x3001, 0});
        PostgresInventoryRepository inventories(database);
        const auto bag_of = [&] {
            const auto found = inventories.load(owner);
            assert(found.has_value());
            return *found;
        };
        const auto carried = [&](uint64_t n) { return ItemInstance{id_of(0xD00000 + n), {0x3001, 0}, ItemCreationState{1, 33.0f, 777}, 1}; };
        {
            InventorySession start(catalog, inventories, owner, "Ranger", 10);
            uint64_t starter = 0;
            assert(start.grant_starting_equipment([&] { return id_of(0xD10000 + ++starter); }));
        }
        const ItemInstance kept = carried(1), lost = carried(2), refused = carried(3);
        {
            InventorySession bag(catalog, inventories, owner, "Ranger", 10);
            bag.grant_item(0, kept);
            bag.grant_item(1, lost);
            bag.grant_item(2, refused);
        }
        const auto die_with = [&](const std::string& pile_id, const ItemInstance& item, const std::function<void(Session&)>& also) {
            InventorySession bag(catalog, inventories, owner, "Ranger", 10);
            inventories.with_companion(
                [&](Session& session) {
                    LootPileStore::insert_new(session, pile_id, ash_of(item), 10, 20, 30, 3600, 90);
                    if (also) also(session);
                },
                [&] { bag.remove_item(item.id); });
        };
        const auto held_ids = [&] {
            std::string ids;
            for (const auto& [slot, held] : bag_of().backpack) ids += std::to_string(slot) + "=" + held.id + " ";
            return ids;
        };
        const auto before = bag_of();
        assert(held_ids().find(lost.id) != std::string::npos && held_ids().find(refused.id) != std::string::npos);

        // A COMMIT the database refuses, after the pile was written and the item was taken out of the bags: both are taken back. The refusal is the
        // instance registry's (item.instances, migration 31, a deferred key): the companion also puts a warehouse row on the id of an item that stays in
        // the bags, which only the COMMIT judges.
        {
            std::string state;
            try {
                die_with("ash-refused", refused, [&](Session& session) {
                    session.exec("insert into item.warehouse_items (character_id, node_id, container_record, slot, instance_id, item_id, variation_id)"
                                 " values ($1, 1, 1, 0, $2, 1, 0)", {owner, kept.id});
                });
            } catch (const DatabaseError& error) {
                state = error.sqlstate();
            }
            assert(state == "23505");  // refused at the COMMIT, not at a statement
            assert(piles.load().empty());  // no pile
            assert(bag_of() == before);    // and the item is still in the bag
            assert(database.session().exec("select count(*) from item.warehouse_items where instance_id = $1", {kept.id}).integer(0, 0) == 0);
        }

        // The same death with no refusal: the pile is there with the item whole, and the bag no longer holds it.
        die_with("ash-death", lost, nullptr);
        {
            const auto rows = piles.load();
            assert(rows.size() == 1 && rows[0].id == "ash-death");
            assert(rows[0].pile.kind() == aoc::world::LootPileKind::Player && rows[0].pile.owner_name() == "Ashen Anna" && rows[0].yaw == 90);
            assert(!rows[0].pile.owner_corrupted());  // ash_of's owner was not corrupted
            assert(rows[0].x == 10 && rows[0].y == 20 && rows[0].z == 30 && rows[0].remaining_seconds > 3590);
            assert(rows[0].pile.items().size() == 1 && *rows[0].pile.items().at(0).instance == lost);
            assert(rows[0].pile.items().at(0).instance->creation->durability == 33.0f);
            const auto after = held_ids();
            assert(after.find(lost.id) == std::string::npos && after.find(kept.id) != std::string::npos && after.find(refused.id) != std::string::npos);
        }
        piles.remove("ash-death");
        assert(piles.load().empty());

        // ── insert_new, the death's own write: an id that has a row is LootPileExists and nothing is written ──
        //     (a try made over a COMMIT that landed late: `save` would replace the first pile whole while the same stacks are taken a second time)
        {
            insert_pile("ash-new", ash_of(blade), 1, 2, 3, 3600, 45.5);
            auto rows = piles.load();
            assert(rows.size() == 1 && rows[0].yaw == 45.5 && rows[0].x == 1 && rows[0].pile.items().size() == 1 && *rows[0].pile.items().at(0).instance == blade);

            // The same id again, with another pile: refused, and the first pile is whole.
            bool exists = false;
            {
                auto session = database.session();
                Transaction transaction(session);
                try {
                    LootPileStore::insert_new(session, "ash-new", ash_of(bow), 9, 9, 9, 3600, 0);
                } catch (const LootPileExists&) {
                    exists = true;
                }
            }
            assert(exists);
            rows = piles.load();
            assert(rows.size() == 1 && rows[0].yaw == 45.5 && rows[0].x == 1 && rows[0].pile.items().size() == 1 && *rows[0].pile.items().at(0).instance == blade);

            // As the companion of the inventory save that takes the item out of the bags: refused over the id that has a row, and the bag keeps the item.
            const auto bag_before = bag_of();
            bool refused_whole = false;
            try {
                InventorySession bag(catalog, inventories, owner, "Ranger", 10);
                inventories.with_companion(
                    [&](Session& session) { LootPileStore::insert_new(session, "ash-new", ash_of(refused), 10, 20, 30, 3600, 90); },
                    [&] { bag.remove_item(refused.id); });
            } catch (const LootPileExists&) {
                refused_whole = true;
            }
            assert(refused_whole);
            assert(bag_of() == bag_before);  // the item was not taken from the bags
            rows = piles.load();
            assert(rows.size() == 1 && rows[0].id == "ash-new" && *rows[0].pile.items().at(0).instance == blade);  // and the first pile was not wiped

            // Over a new id the same companion stores the pile and takes the item.
            {
                InventorySession bag(catalog, inventories, owner, "Ranger", 10);
                inventories.with_companion(
                    [&](Session& session) { LootPileStore::insert_new(session, "ash-new-2", ash_of(refused), 10, 20, 30, 3600, 90); },
                    [&] { bag.remove_item(refused.id); });
            }
            assert(piles.load().size() == 2);
            assert(held_ids().find(refused.id) == std::string::npos);
            piles.remove("ash-new");
            piles.remove("ash-new-2");
            assert(piles.load().empty());
        }
    }

    // ── Rows that existed before migration 136 are ordinary piles: migrate a database that holds one ──
    {
        const aoc::test::OwnDatabase old_schema(url, "aoc_test_loot_pile_before_136", aoc::test::OwnDatabase::Mode::Empty);
        Database old(old_schema.url());
        std::vector<Migration> before;
        for (const auto& migration : migrations())
            if (migration_module_of(migration) == "core" && migration.version < 136) before.push_back(migration);
        assert(apply_schema(old, before) == 135);
        // The table itself, not CharacterStore: this database stands at 135, before 150 made the function the store writes through.
        old.session().exec("insert into characters (id, name, world_id, class_name, race_name, gender_name) values ($1, $2, $3, $4, $5, $6)",
                           {record.id, record.name, record.world_id, record.class_name, record.race_name, record.gender_name});
        old.session().exec("insert into loot_piles (id, character_id, x, y, z, expires_at) values ('pile-old', $1, 1, 2, 3, now() + interval '5 minutes')", {owner});
        old.session().exec("insert into loot_pile_items (pile_id, slot, instance_id, item_id, variation_id, quantity, quality)"
                           " values ('pile-old', 0, 'inst-old', 7, 0, 3, 50)");
        assert(apply_schema(old) == 233);
        const auto rows = LootPileStore(old).load();
        assert(rows.size() == 1 && rows[0].id == "pile-old");
        assert(rows[0].pile.kind() == aoc::world::LootPileKind::Ordinary && rows[0].pile.owner_name().empty() && rows[0].yaw == 0 && !rows[0].pile.owner_corrupted());
        assert(rows[0].pile.items().size() == 1 && !rows[0].pile.items().at(0).instance && rows[0].pile.items().at(0).quantity == 3);
        auto read_back = rows[0].pile;
        bool refused = false;
        try { read_back.take(0, "inst-old", "someone-else", 1); } catch (const std::invalid_argument&) { refused = true; }
        assert(refused);  // still its owner's alone
    }

    // ── One pile that cannot be read is left out of `load` and the others come back (a restart is not the place to stop for it) ──
    {
        const auto ash_of = [&](const ItemInstance& item) {
            return aoc::world::LootPile(owner, {{0, aoc::world::LootPileItem::from_instance(item)}}, aoc::world::LootPileKind::Player, "Ashen Anna");
        };
        piles.save("pile-fine", aoc::world::LootPile(owner, {{0, aoc::world::LootPileItem{{1, 0}, 2, 9, "inst-fine"}}}), 1, 2, 3, 300);
        insert_pile("ash-broken", ash_of(blade), 1, 2, 3, 3600, 10);
        insert_pile("ash-fine", ash_of(bow), 4, 5, 6, 3600, 20);
        // An item of the pile that is not an item (no item_id), as a row written by hand or by another build could be.
        database.session().exec("update loot_pile_items set item = '{\"instance_id\": \"x\"}'::jsonb where pile_id = 'ash-broken'");
        auto rows = piles.load();
        std::map<std::string, size_t> by_id;
        for (const auto& row : rows) by_id[row.id] = row.pile.items().size();
        assert(rows.size() == 2 && by_id.count("pile-fine") == 1 && by_id.count("ash-fine") == 1 && by_id.count("ash-broken") == 0);
        for (const auto& row : rows)
            if (row.id == "ash-fine") assert(row.pile.items().size() == 1 && *row.pile.items().at(0).instance == bow);
        piles.remove("pile-fine");
        piles.remove("ash-broken");
        piles.remove("ash-fine");
        assert(piles.load().empty());
    }

    // ── expiry_s = 0 never comes back ──────────────────────────────────────
    aoc::world::LootPile expiring(owner, {{0, aoc::world::LootPileItem{{1, 0}, 1, 1, "inst-c"}}});
    piles.save("pile-2", expiring, 0, 0, 0, 0);
    assert(piles.load().empty()); // expired the instant it is read back
    assert(registered().empty());  // and the expiry delete took its item out of the registry

    // ── A pile take as the server stores it (loot_piles.inl): the bag save and the pile's rows in ONE transaction, under the ledger's tag ──
    // A take that empties a slot hands the bag the pile's own id; a partial take mints a new id, booked as made from the pile's.
    {
        using aoc::items::InventorySnapshot;
        using aoc::items::ItemInstance;
        using aoc::storage::pg::ItemReason;
        using aoc::storage::pg::ItemTag;
        const auto ware = [](const std::string& id, uint32_t quantity) {
            return ItemInstance{id, {0x3001, 0}, aoc::items::ItemCreationState{1, 100.0f, 777}, quantity};
        };
        const auto ledger = [&](const std::string& instance) {
            return database.session().exec("select coalesce(string_agg(reason || ':' || coalesce(from_instance, '-'), ',' order by id), 'no row')"
                                           " from item.ledger_entries where instance_id = $1", {instance}).text(0, 0);
        };
        const auto held_in = [&](const std::string& instance) {
            return database.session().exec("select coalesce(string_agg(location, ','), 'nowhere') from item.instances where instance_id = $1", {instance}).text(0, 0);
        };
        std::map<uint32_t, aoc::world::LootPileItem> two;
        two.emplace(0, aoc::world::LootPileItem{{0x3001, 0}, 4, 50, "pile-whole"});
        two.emplace(1, aoc::world::LootPileItem{{0x3001, 0}, 6, 50, "pile-split"});
        piles.save("pile-take", aoc::world::LootPile(owner, two), 0, 0, 0, 300);
        assert(held_in("pile-whole") == "item.loot_pile_items");
        aoc::items::PostgresInventoryRepository bags(database);
        InventorySnapshot bag;
        bag.owner_id = owner;
        bag.class_name = "Ranger";
        bag.backpack_capacity = 70;
        bag.starting_equipment_granted = true;
        // The slot emptied: the bag takes the pile's id, the pile row goes in the same transaction -- the registry holds the id twice only until the commit.
        bag.backpack.emplace(0, ware("pile-whole", 4));
        bags.with_companion([](aoc::storage::pg::Session& session) { LootPileStore::remove_item(session, "pile-take", 0, 4); },
                            [&] { bags.with_reason(ItemTag{ItemReason::PileTake}, [&] { bags.save(bag); }); });
        assert(held_in("pile-whole") == "item.inventory_items");
        assert(ledger("pile-whole") == "pile_take:-");
        assert(registered() == "pile-split");
        // A partial take: a new id for the part, made from the pile's; the pile keeps its own with what is left.
        bag.backpack.emplace(1, ware("bag-part", 4));
        ItemTag part{ItemReason::PileTake};
        part.from.emplace("bag-part", "pile-split");
        bags.with_companion([](aoc::storage::pg::Session& session) { LootPileStore::set_item_quantity(session, "pile-take", 1, 6, 2); },
                            [&] { bags.with_reason(part, [&] { bags.save(bag); }); });
        assert(ledger("bag-part") == "pile_take:pile-split");
        assert(held_in("pile-split") == "item.loot_pile_items" && held_in("bag-part") == "item.inventory_items");
        // A take that left the pile's id in the pile AND put it in the bag is refused at the commit.
        bool refused = false;
        bag.backpack.emplace(2, ware("pile-split", 1));
        try { bags.save(bag); } catch (const aoc::storage::pg::DatabaseError& error) { refused = error.sqlstate() == "23505"; }
        assert(refused);
        bag.backpack.erase(2);
        piles.remove("pile-take");
        assert(registered().empty());
        bags.save(bag);
    }

    // ── A new death's pile replaces the character's earlier Player piles (remove_player_piles_except) and nobody else's ──
    {
        const auto other = owner + "-other";
        CharacterRecord other_record = record;
        other_record.id = other;
        other_record.name = "OtherOwner";
        characters.save(other_record);
        const auto ash_of = [&](const std::string& character, const std::string& item) {
            return aoc::world::LootPile(character, {{0, aoc::world::LootPileItem{{1, 0}, 1, 1, item}}}, aoc::world::LootPileKind::Player, "Ashen");
        };
        insert_pile("replace-old", ash_of(owner, "inst-r1"), 0, 0, 0, 3600, 0);
        insert_pile("replace-new", ash_of(owner, "inst-r2"), 0, 0, 0, 3600, 0);
        insert_pile("replace-other", ash_of(other, "inst-r3"), 0, 0, 0, 3600, 0);
        piles.save("replace-ordinary", aoc::world::LootPile(owner, {{0, aoc::world::LootPileItem{{1, 0}, 1, 1, "inst-r4"}}}), 0, 0, 0, 300);
        assert(piles.load().size() == 4);
        piles.remove_player_piles_except(owner, "replace-new");
        std::string left;
        for (const auto& row : piles.load()) left += row.id + ",";
        assert(left == "replace-new,replace-ordinary,replace-other,");  // the older ash pile is gone; the newer one, an ordinary pile and another character's ash pile stay
        assert(!piles.find("replace-old") && registered() == "inst-r2,inst-r3,inst-r4");  // its item left the registry with it
        piles.remove_player_piles_except(owner, "replace-new");  // nothing else to remove is no error
        assert(piles.load().size() == 3);
        piles.remove("replace-new");
        piles.remove("replace-ordinary");
        piles.remove("replace-other");
        characters.remove(other);
        assert(piles.load().empty() && registered().empty());
    }

    // ── A character delete cascades to its piles ───────────────────────────
    aoc::world::LootPile third(owner, {{0, aoc::world::LootPileItem{{1, 0}, 1, 1, "inst-d"}}});
    piles.save("pile-3", third, 0, 0, 0, 300);
    assert(piles.load().size() == 1 && registered() == "inst-d");
    characters.remove(owner);
    assert(piles.load().empty() && registered().empty());  // the cascade unregisters too

    std::cout << "test_loot_pile_store: ok\n";
    return 0;
}
