// Migration 46 and the one wallet table (develop sync 2026-10-01, decision D1).
//
// The merged build keeps origin/develop's migrations (1-5, 8-30), playtest's
// (40-45, never renumbered: the live schema_version holds them) and adds 46,
// which copies playtest's character_wallet (40) rows into develop's
// character_currencies (16) and moves 43-45's stored Unix times onto
// develop's synchronized clock (aoc::world::GameClock, Unix less 1781000000).
// From then on one table holds the purse: playtest's WalletStore, which
// GameServer::replicate_wallet sends from, and CharacterPersistence::copper()
// reads and writes the same rows. 47 then drops character_wallet.
//
// The list itself, and the texts of the fishing migrations the playtest line's
// live database already runs (check_frozen), are checked always. The rest needs the operator's database
// (AOC_DATABASE_URL) and skips without one; it runs in a database of its own
// (aoc::test::OwnDatabase, pg_test_schema.h), so it never migrates or writes the
// target database. Every check throws rather than assert()s,
// so a failed one still leaves through OwnDatabase's destructor, which drops the
// database.
#include "tests/pg_test_schema.h"
#include "net/character/character_persistence.h"
#include "net/world_state/world_state.h"
#include "storage/postgres/character_state_store.h"
#include "storage/postgres/character_store.h"
#include "storage/postgres/schema.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <iostream>
#include <map>
#include <stdexcept>
#include <string>
#include <vector>

using namespace aoc::storage::pg;

namespace {

void check(bool condition, const std::string& what) {
    if (!condition) throw std::runtime_error(what);
}

constexpr uint64_t kCopper = 0x5429e4107d6e0000ULL;       // CurrencyDef Copper
constexpr uint64_t kNodeCurrency = 0x5429e4be54e80001ULL; // Node_Currency_Def
constexpr uint64_t kOther = 0x5429e4107d6e0002ULL;        // a currency held at 0

const char* migration_text(int version) {
    for (const auto& migration : migrations())
        if (migration_module_of(migration) == "core" && migration.version == version) return migration.statements;
    throw std::runtime_error("no migration " + std::to_string(version));
}

// The core migrations up to and including `last`, in list order.
std::vector<Migration> migrations_up_to(int last) {
    std::vector<Migration> out;
    for (const auto& migration : migrations())
        if (migration_module_of(migration) == "core" && migration.version <= last) out.push_back(migration);
    return out;
}

// The shipped list: develop's 1-5 and 8-39 (36 is the node reputation, 37 the node experience, 38 the guilds, 39 a guild's storage), playtest's 40-45, then 46, 47 and 48, then 49 (the stabled vehicles' tables), then 60 (the guild skill ranks), 61 (the guild storage in the instance registry; 40-59 belong to the crate-trade/playtest line, 49 to the Caravan Master) and 62 (the buy orders) and 63 (the treasury as an int64) and 64 (the account schema) and 65 (the accounts' email addresses) and 66 (the account profile), 67 (the site content) , 68 (the administrator flag) , 69 (the account list) , 70 (the registration switch and invite codes) and 71 (the accounts' own invite code) and 72 (a password change by mail) and 73 (the game token, a character's owning account) and 74 (a character's owner is required, a name is unique per world).
// Between 49 and 60, fishing and harbours' 51 (custom data in the caravans' vehicle parts and crate stores, 49's tables:
// fishing's because feature/caravans reached develop first), 56 (an item's custom data: the playtest line's 47 before develop
// took 47 and 48), 57 (the stabled ships, its 48), 58 (custom data in a warehouse row, its 49) and 59 (custom data in the guild
// storage and through item.replace_inventory). 50 is the caravans' follow-up's, 52-55 are free.
void check_list() {
    // An entry closes its own raw string. When a merge put 86 between 85's last statement and 85's `)SQL"},`, 85's
    // text ran on over 86's `{86, "...", R"SQL(` and its statements: 86 left the list, and the server would have sent
    // that C++ to Postgres as 85's SQL. Checked first, so it names the swallowing migration.
    for (const auto& migration : migrations()) {
        const std::string text(migration.statements);
        bool holds_entry = text.find("R\"SQL(") != std::string::npos;
        for (std::size_t at = 0; !holds_entry && at < text.size();) {
            const std::size_t end = std::min(text.find('\n', at), text.size());
            std::size_t c = text.find_first_not_of(" \t", at);
            if (c < end && text[c] == '{') {
                const std::size_t digits = ++c;
                while (c < end && text[c] >= '0' && text[c] <= '9') ++c;
                holds_entry = c > digits && text.compare(c, 3, ", \"") == 0;
            }
            at = end + 1;
        }
        check(!holds_entry, "migration " + std::to_string(migration.version) + "'s text must not hold another migration's entry");
    }
    std::vector<int> expected{1, 2, 3, 4, 5};
    for (int version = 8; version <= 39; ++version) expected.push_back(version);
    for (int version = 40; version <= 49; ++version) expected.push_back(version);
    expected.push_back(51);
    for (int version = 56; version <= 59; ++version) expected.push_back(version);
    expected.push_back(60);
    expected.push_back(61);
    expected.push_back(62);
    expected.push_back(63);
    expected.push_back(64);
    expected.push_back(65);
    expected.push_back(66);
    expected.push_back(67);
    expected.push_back(68);
    expected.push_back(69);
    expected.push_back(70);
    expected.push_back(71);
    expected.push_back(72);
    expected.push_back(73);
    expected.push_back(74);
    expected.push_back(75);
    expected.push_back(76);
    expected.push_back(77);
    expected.push_back(78);
    expected.push_back(79);
    expected.push_back(80);  // the site's FAQ and setup guide (docs/accounts.md "Site editor")
    expected.push_back(81);  // playtime sessions and the account editor (docs/accounts.md)
    expected.push_back(82);  // the quest storage's rows (docs/persistence.md "The quest storage")
    expected.push_back(83);  // where a client address is (docs/accounts.md "Where an address is")
    expected.push_back(84);  // the item ledger (docs/item-ledger.md)
    expected.push_back(85);  // a character's certification tier per profession (docs/gathering-wire.md "Promotion and demotion")
    expected.push_back(86);  // an item's enchantment level in every owned store (docs/enchanting.md)
    expected.push_back(87);  // what a plot station's processing job took (features/crafting/storage/processing_job_store.h)
    expected.push_back(88);  // account.status_of, and set_status announcing a ban with no live session (features/accounts/net/session_watch.h)
    expected.push_back(89);  // who owns which freehold estate (docs/freeholds.md)
    expected.push_back(90);  // a character's progress in the Destiny tracks (docs/destinies.md)
    expected.push_back(91);  // support tickets and the support right (docs/accounts.md "Support")
    expected.push_back(92);  // the desk sends a reset or a confirmation link to a ticket's account (docs/accounts.md "Support")
    expected.push_back(93);  // where the item givers stand and who claimed from them (src/features/item_givers)
    expected.push_back(94);  // the administrator's list and view mark accounts that shared an address (docs/accounts.md "Shared addresses")
    expected.push_back(95);  // an address is taken by its mailbox, +tag and Gmail dots aside (docs/accounts.md "One mailbox, one address")
    expected.push_back(96);  // a new account with a strong multi-account signal is held for review (docs/accounts.md "Held for review")
    expected.push_back(97);  // the support desk lists closed tickets newest first (docs/accounts.md "Support")
    expected.push_back(98);  // the support desk's spam marks and blocks hold against the old link, a ticket's limits (docs/accounts.md "Support")
    expected.push_back(99);  // the desk searches the messages, counts tickets waiting a day, drops old screenshots (docs/accounts.md "Support")
    expected.push_back(100);  // which kind a character's material tab at a node was specialized to (docs/warehouse.md "Specialization")
    expected.push_back(101);  // the plants a freehold's owner planted, with their rarity and planting time (docs/freeholds.md "Planting", "Rarity")
    expected.push_back(102);  // a node tax row can hold the slider's lowest position, 0x3dcccccc (docs/node-taxes.md "Defaults", test_node_tax_store)
    expected.push_back(103);  // Cleric adventuring XP debt survives relog and restarts (docs/cleric-fixes.md).
    expected.push_back(104);  // a commission's second objective, the fishing commissions' TurnIn (docs/crafting.md 2.4)
    expected.push_back(105);  // the site editor switches elements of the public site off, site_page slug hidden (docs/accounts.md "Site content")
    expected.push_back(106);  // the website's dev tool: a dev-tool role, a sealed TOTP authenticator, an unlock per session (docs/accounts.md "The dev tool")
    expected.push_back(107);  // the points a multi-step go-to commission's holder has reached (docs/crafting.md 2.4, "The five SAN go-tos of several steps")
    expected.push_back(108);  // GM moderation resolves accounts and protects staff
    expected.push_back(109);  // shared account powers and short-lived hosted operator assertions
    expected.push_back(110);  // the settlement player marketplace: storefronts, listings in escrow, sales (docs/marketplace.md)
    expected.push_back(111);  // in-game mail: the inbox, its attached items and the claimed copies (docs/mail.md)
    expected.push_back(112);  // a node's mayoral commissions hold the node boons their finished commissions gave (docs/mayor-commissions.md "Node boons")
    expected.push_back(113);  // GM rename checks match the per-world character name index.
    expected.push_back(114);  // a device ban: hashed machine identifiers per account, the bans on them (docs/accounts.md "Devices")
    expected.push_back(115);  // the launcher's machine id paired with the client's, a pair with another partner flagged (docs/accounts.md "Devices")
    expected.push_back(116);  // probation, and the suspect counts per account (docs/accounts.md "Probation")
    expected.push_back(118);  // an account can be deleted; a banned one leaves its ban on the address.
    expected.push_back(119);  // Corruption and Corruption_Blight are stored with the character (docs/pvp-corruption.md).
    expected.push_back(120);  // accounts registered before probation went live are not on trial (docs/accounts.md "Probation").
    expected.push_back(121);  // the TPM's endorsement key as a device kind, the TPM gate and its checks, untrusted probation (docs/accounts.md "The TPM check (migration 121)").
    expected.push_back(122);  // Reliquary state, active slots and GUID allocation.
    expected.push_back(123);  // a resend within 10 minutes of the last confirmation mail sends nothing (docs/accounts.md "Resend").
    expected.push_back(124);  // a population point's pending respawn survives a restart (docs/monster-population.md "Long respawns")
    expected.push_back(125);  // completed tutorial ids, in report order (docs/tutorials.md)
    expected.push_back(126);  // Arise Guard (docs/guard.md)
    expected.push_back(127);  // the drop log: item.drop_rolls, drop_items, drop_expected, drop_item_names, note_drops and purge_drops (docs/drop-log.md)
    expected.push_back(128);  // the live rate factors the operator changes without a restart (docs/dev-settings.md "Live rates")
    expected.push_back(129);  // the operator's per-record design overrides (docs/dev-settings.md "Design overrides")
    expected.push_back(130);  // a node's mayoral election, candidates and ballots survive a restart (docs/mayor-elections.md section 6)
    expected.push_back(131);  // the money ledger (docs/item-ledger.md "Money")
    expected.push_back(132);  // the marketplace's per-node header versions (src/features/marketplace/storage/marketplace_store.h)
    expected.push_back(133);  // the item ledger's reasons, actor and lineage; loot pile items in the registry (docs/item-ledger.md)
    expected.push_back(134);  // the game telemetry's schema, its two functions and account.erase deleting an account's records (docs/telemetry.md)
    expected.push_back(135);  // the war tokens a finished War Preparations gives its node (docs/mayor-commissions.md "War tokens")
    expected.push_back(136);  // a player's ash pile: the pile's kind, its owner's name and yaw, and the whole item (docs/player-death-ashes.md)
    expected.push_back(137);  // ordered ignored chat names survive reconnects (docs/chat-ignore.md)
    expected.push_back(138);  // a buy order's reserve and the ledger's buy_order_reserve / buy_order_refund (docs/buy-orders.md "Money")
    expected.push_back(139);  // a node's vassalship (protocol notes "Vassalship")
    expected.push_back(140);  // a guild's item chunk is one for every node (docs/guilds.md "Guild storage")
    expected.push_back(141);  // node wars and their declaration charges (docs/node-wars.md)
    expected.push_back(142);  // the friends list (docs/friends.md)
    expected.push_back(143);  // commands.dev in the SQL power expansion (docs/gm-tools.md)
    expected.push_back(144);  // restricted character names, names.manage and chat.staff (docs/gm-tools.md "Names")
    expected.push_back(148);  // the warehouse's items, unlocks and specializations through item.warehouse_* functions (docs/warehouse.md "Persistence")
    expected.push_back(149);  // the character state (position, leveling, skills, action bar, attunements, home, node roles, preferences) through functions (docs/persistence.md)
    expected.push_back(150);  // the character rows (list, create, rename, delete, progress, corruption, game master) through player.character_* functions (docs/persistence.md)
    expected.push_back(151);  // the stabled vehicles, their parts and crate stores through player.stabled_vehicle* and item.stabled_vehicle_* functions (docs/persistence.md)
    expected.push_back(152);  // the home's respawn cooldown on character_home (docs/embersprings.md "The home's respawn cooldown")
    expected.push_back(153);  // the crate mules' saddle bags and the ground loot piles through item.mule_cargo_* and item.loot_pile* functions (docs/persistence.md)
    expected.push_back(154);  // a GM's ban follows the machine (docs/anticheat.md entry 20)
    expected.push_back(156);  // a ban's source: admin_account_status, mod_account_status and mod_device_ban can name the anticheat (docs/accounts.md "A ban's source")
    expected.push_back(158);  // economy.money_ledger_by_holder_currency: a wallet's newest ledger row is an index read (docs/anticheat.md "Cases")
    expected.push_back(160);  // the guilds, ranks, members, skill ranks and cooldowns through guild.* functions (docs/persistence.md)
    expected.push_back(161);  // a guild's storage and its ledger through guild.storage_* functions (docs/persistence.md "Database functions")
    expected.push_back(162);  // in-game mail through player.mail_*, item.mail_* and economy.marketplace_sale* functions (docs/persistence.md "Database functions")
    expected.push_back(163);  // the settlement marketplace through node.marketplace_* and economy.marketplace_sale_insert functions (docs/persistence.md "Database functions")
    expected.push_back(164);  // the item and money functions refuse quantities that would mint or destroy value (docs/persistence.md "Database functions")
    expected.push_back(165);  // the stabled ships and the nodes' commodity stock through item.stabled_ship* and node.node_stock_* functions (docs/persistence.md "Database functions")
    expected.push_back(166);  // a guild's tax settings through guild.bank_settings_save (docs/persistence.md "Database functions")
    expected.push_back(167);  // the processing jobs through craft.processing_job* and craft.station_job* (docs/persistence.md "Database functions")
    expected.push_back(168);  // a node's buy orders through node.buy_order*, their reserve and its refund with them (docs/persistence.md "Database functions")
    expected.push_back(169);  // a node's plots, expansion ranks and construction contributions through node.plot* (docs/persistence.md "Database functions")
    expected.push_back(170);  // the friends list through player.friend*, befriend and unfriend (docs/persistence.md "Database functions")
    expected.push_back(171);  // a node's mayor election through node.mayor_election_save and node.mayor_election_delete (docs/persistence.md "Database functions")
    expected.push_back(172);  // the commodity turn-in counts through economy.commodity_turn_in_count and _set (docs/persistence.md "Database functions")
    expected.push_back(173);  // the freeholds through node.freehold*, a purchase with its price (docs/persistence.md "Database functions")
    expected.push_back(174);  // the commissions, story quests and quest variables through quest.* (docs/persistence.md "Database functions")
    expected.push_back(175);  // the Destiny tracks and tasks through quest.destiny_tracks_save and quest.destiny_tasks_save (docs/persistence.md "Database functions")
    expected.push_back(176);  // a node's level, taxes, message, reputation, vassal link and wars through node.* (docs/persistence.md "Database functions")
    expected.push_back(177);  // a node's experience and mayor's commissions through node.* (docs/persistence.md "Database functions")
    expected.push_back(178);  // the node relics through node.relics_save and node.relic_meta_lock (docs/persistence.md "Database functions")
    expected.push_back(179);  // bug reports, recipes, certifications, tutorials, chat ignores, restricted names and item givers through player.* and world.* (docs/persistence.md "Database functions")
    expected.push_back(180);  // a support ticket takes a gzipped log file, its thread item named after it (docs/accounts.md "Support")
    expected.push_back(182);  // economy.money_ledger_by_at: windowed audit queries index-scan ledger timestamps (docs/anticheat.md "Cases")
    expected.push_back(183);  // world.live_rates holds loot_glint (docs/dev-settings.md "Live rates")
    expected.push_back(184);  // world.design_overrides takes the creature-loot catalogs loot, curve and equation (docs/dev-settings.md "Design overrides")
    expected.push_back(185);  // world.design_overrides takes magnitude (scale only); world.live_rates holds move_player, move_mount, move_creature (docs/dev-settings.md)
    expected.push_back(186);  // world.live_rates holds gather_spacing (docs/dev-settings.md "Live rates")
    expected.push_back(187);  // world.live_rates holds hunt_share (docs/dev-settings.md "Live rates")
    expected.push_back(189);  // account.support_mentions: a desk note's @name reaches the team member's inbox (docs/accounts.md "Support")
    expected.push_back(190);  // a crate on the ground keeps its place in the world: item.ground_crates, one row a crate, under the instance registry (#646; world/dropped_crates.h)
    expected.push_back(191);  // a character's parked effects and the Scroll of Ascension marker survive a restart: player.parked_effects (features/effects_persist)
    expected.push_back(192);  // a filled buy order stays until it expires: its materials' cooldown is derived from the row (docs/buy-orders.md "Cooldowns")
    expected.push_back(193);  // world.live_rates holds gather_band_t1..t5; world.design_overrides takes a kind's band, catalog gather_band (docs/dev-settings.md)
    expected.push_back(194);  // world.live_rates holds gather_vacated_radius and gather_vacated_time (docs/gathering-wire.md "Vacated spots")
    expected.push_back(195);  // a device of an account suspended without an end holds a new account; hold reasons name no signal (docs/anticheat.md entry 20)
    expected.push_back(196);  // world.gatherable_spawn_rows has fill: a restore tells a band that changed while the server was down
    expected.push_back(197);  // telemetry.harvests has x, y, z; world.live_rates holds gather_reshuffle
    expected.push_back(199);  // account.blocked_countries, account.blocked_mail_domains, account.region_blocked (docs/accounts.md "Region block")
    expected.push_back(200);  // the marketplace closes a node's listings through node.marketplace_nodes, listings_at and take_closed (docs/persistence.md "Database functions")
    expected.push_back(201);  // a character's item chunks are one store at node 0 for every Storage Clerk: item.warehouse_merge_items (docs/warehouse.md "Persistence")
    expected.push_back(202);  // world.live_rates holds world_bosses (docs/dev-settings.md "Live rates")
    expected.push_back(203);  // a stabled ship carries the time it sank, and world.live_rates holds ship_damage (docs/boats.md 4.15)
    expected.push_back(204);  // world.live_rates holds ship_weapons (docs/boats.md 4.16)
    expected.push_back(205);  // a node pays for its standing service buildings: node.maintenance_charge, node.maintenance_latest, the live rate node_maintenance (docs/settlement-building-boons.md "Maintenance")
    expected.push_back(206);  // world.live_rates holds gather_retail_floor (docs/dev-settings.md "Live rates")
    expected.push_back(207);  // world.live_rates holds pet_pvp (docs/dev-settings.md "Live rates")
    expected.push_back(210);  // world.live_rates holds respawn_phase_out (docs/moving-a-player.md "The phase-out")
    expected.push_back(216);  // world.live_rates holds party_disparity (docs/anticheat.md section 9, issue #1838)
    expected.push_back(218);  // item.corrections and item.correction_items, an operator's revertible quality correction (docs/item-ledger.md "Corrections")
    expected.push_back(219);  // account.chat_bans and account.gm_chatban_* for account-wide in-game chat bans (docs/chat-commands.md "!chatban")
    expected.push_back(220);  // weekly freehold upkeep (node.freehold_owners upkeep columns, ledger reason + live rate freehold_upkeep, node.freehold_upkeep_*)
    expected.push_back(221);  // craft.station_job_delete answers whether it deleted the row (ECON-03)
    expected.push_back(222);  // player.character_preferences carries dev_tag for the !dev nameplate tag preference
    expected.push_back(223);  // cosmetics-only Embers shop schema, ledger, entitlements, claims, payouts, and server/shop functions
    expected.push_back(224);  // cash_shop support category and shop admin transactions, lookup, revoke and refund functions
    expected.push_back(225);  // account.player_warnings and support desk player lookup (Account <-> Character) and warning management (docs/accounts.md "Support")
    expected.push_back(226);  // supporter pledges/profiles, character-to-character gifting, atomic web/in-game rename, and race/appearance change
    expected.push_back(227);  // account.gm_permissions_save accepts chat.staff, names.manage, and commands.dev
    expected.push_back(228);  // world.live_rates holds world_boss_health and world_boss_damage and enables world_bosses
    expected.push_back(229);  // public.schema_version module namespace column and (module, version) primary key
    expected.push_back(230);  // shop supporter nameplate titles default ON (#2024)
    expected.push_back(231);  // strip non-base Money-tier currency rows (Silver/Gold)
    expected.push_back(232);  // re-epoch stored GameClock timestamps by -7200000 s (1781000000 -> 1788200000)
    expected.push_back(233);  // stored times move from the synchronized clock to Unix seconds (world/game_clock.h)
    std::vector<int> shipped;
    // The core's own list: 155, 157, 159, 181, 188, 198 and 217 are the anti-cheat module's (modules/anticheat/tests/test_migrations.cpp pins them and the merged list).
    for (const auto& migration : core_migrations()) shipped.push_back(migration.version);
    check(shipped == expected, "core_migrations() must match the shipped versions through 233, less the module's 155, 157, 159, 181, 188, 198 and 217");
    // 86 restates the seven-argument item.replace_inventory that 84 made, with the enchantment column. A later migration
    // that restates the function from an older copy, or drops it and makes a new one as 84 did, would make every save
    // after it write level 0 without an error, so each one must keep the column. One that restated the six-argument
    // copy 84 dropped would make a second function, and every six-argument call ambiguous.
    bool found_86 = false;
    for (const auto& migration : migrations()) {
        const std::string statements(migration.statements);
        if (migration_module_of(migration) != "core" || migration.version < 86 ||
            (statements.find("create or replace function item.replace_inventory(") == std::string::npos &&
             statements.find("create function item.replace_inventory(") == std::string::npos))
            continue;
        found_86 |= migration.version == 86;
        check(statements.find("enchantment") != std::string::npos,
              "a later replace_inventory must preserve enchantment: migration " + std::to_string(migration.version));
        check(statements.find("p_reason text default null") != std::string::npos,
              "a later replace_inventory must keep 84's seven arguments: migration " + std::to_string(migration.version));
    }
    check(found_86, "migration 86 must restate replace_inventory with enchantment");
    for (const auto& migration : migrations()) {
        if (migration_module_of(migration) != "core" || migration.version != 27) continue;
        for (const char* needle : {"on character_node_roles (citizen_node, join_order) where join_order > 0",
                                   "on character_node_roles (mayor_node) where mayor_node <> 0",
                                   "on loot_piles (character_id)"})
            check(std::string(migration.statements).find(needle) != std::string::npos,
                  std::string("migration 27 must hold: ") + needle);
    }
    const std::string forty_six = migration_text(46);
    for (const char* needle : {"insert into character_currencies", "from character_wallet", "amount > 0",
                               "on conflict (character_id, currency_def) do nothing",
                               "update character_processing_jobs", "update character_quests",
                               "update character_story_quests", "1781000000", "> 1000000000"})
        check(forty_six.find(needle) != std::string::npos, std::string("migration 46 must hold: ") + needle);
}

// FNV-1a 64 of a migration's text, carriage returns left out (a Windows checkout and a Linux one read the same).
uint64_t fingerprint(const char* text) {
    uint64_t hash = 14695981039346656037ULL;
    for (const char* c = text; *c; ++c) {
        if (*c == '\r') continue;
        hash ^= static_cast<unsigned char>(*c);
        hash *= 1099511628211ULL;
    }
    return hash;
}

// The fishing migrations the playtest line's live database runs, which develop does not own (docs/persistence.md
// "Custom data"): 51 and 56-59. A database that has recorded a number never runs it again, so an edit of its text is
// skipped there without a word: a change is a NEW migration (52-55 are free), never an edit. A pull that brings a changed
// text fails here; move the change into a new number, and only then, if the old text must change at all, update its
// fingerprint.
void check_frozen() {
    const std::map<int, uint64_t> frozen{
        {51, 0x1d0b14947a905019ULL},   // custom_data in the caravans' two item tables, as at develop-sync-3 24a9ab74
        {56, 0xd80a4429c3823570ULL},   // 56-59 as at develop-sync-3 4f33a8b9
        {57, 0x8296675bd5468310ULL},
        {58, 0x7d20812d01a98d45ULL},
        {59, 0x287a6db6ff2bafd4ULL},
    };
    for (const auto& [version, pinned] : frozen) {
        const uint64_t actual = fingerprint(migration_text(version));
        if (actual == pinned) continue;
        char hex[2][19];
        std::snprintf(hex[0], sizeof hex[0], "0x%016llx", static_cast<unsigned long long>(actual));
        std::snprintf(hex[1], sizeof hex[1], "0x%016llx", static_cast<unsigned long long>(pinned));
        check(false, "migration " + std::to_string(version) + "'s text changed (fingerprint " + hex[0] + ", pinned " + hex[1] +
                         "): a database that recorded " + std::to_string(version) +
                         " skips the change; put it in a new migration instead");
    }
}

int64_t rows_counted(Session& session, const std::string& sql, const Parameters& parameters = {}) {
    const auto rows = session.exec(sql, parameters);
    return rows.integer(0, 0);
}

// The two times inside jsonb that 232 did not move, as a database at 232 may hold them: a treasure pile's expiry written before
// 232 (on 1781000000) and after it (on 1788200000), and a node relic's, written before it.
void seed_unmoved_by_232(Database& database) {
    auto session = database.session();
    session.exec("insert into character_story_quests (character_id, quest_id, instance_guid, preview_guid, state, started_at,"
                 " completed_at, objectives) values"
                 " ('wm-b', 11, 'g11', 'p11', 2, 8999000, 9000000,"
                 "  '{\"objectives\": [], \"treasure\": {\"pile\": {\"expires_at\": 16200300.5}}}'),"
                 " ('wm-b', 12, 'g12', 'p12', 2, 8999000, 9000000,"
                 "  '{\"objectives\": [], \"treasure\": {\"pile\": {\"expires_at\": 9000300.5}}}'),"
                 " ('wm-b', 13, 'g13', 'p13', 1, 8999000, null, '{\"objectives\": [], \"treasure\": {\"pile\": null}}')");
    session.exec("insert into node.relic_nodes (node_guid, relics) values"
                 " (7, '[{\"relic_expiration_in_sync_time\": 16200000.5}, {\"relic_expiration_in_sync_time\": 0}]')");
}

void check_moved_by_233(Database& database) {
    auto session = database.session();
    check(rows_counted(session, "select count(*) from character_story_quests where quest_id in (11, 12) and completed_at = 1797200000"
                         " and (objectives #>> '{treasure,pile,expires_at}')::double precision = 1797200300.5") == 2,
          "a treasure pile's expiry must come out as the same Unix time from either side of 232");
    check(rows_counted(session, "select count(*) from character_story_quests where quest_id = 13 and completed_at is null"
                         " and jsonb_typeof(objectives #> '{treasure,pile}') = 'null'") == 1,
          "a treasure hunt without a pile stays as it is");
    check(rows_counted(session, "select count(*) from node.relic_nodes where node_guid = 7"
                         " and (relics->0->>'relic_expiration_in_sync_time')::double precision = 1797200000.5"
                         " and (relics->1->>'relic_expiration_in_sync_time')::double precision = 0") == 1,
          "a node relic's expiry must move to Unix seconds, and a 0 stay");
}

// What 46 must have left, with the synchronized clock's 0 at Unix time `epoch`: 1781000000 after 46, 1788200000 after 232 moved
// it, 0 after 233 made every stored time Unix again. `wallet_table` says 47 has not dropped character_wallet yet.
void check_migrated(Database& database, bool wallet_table, int64_t epoch) {
    auto session = database.session();
    const int64_t base = 1790000000 - epoch;
    const std::string b = std::to_string(base);
    const std::string b_half = b + ".5";
    const std::string b_quarter = b + ".25";
    const std::string b100_half = std::to_string(base + 100) + ".5";
    const std::string b200 = std::to_string(base + 200);
    const std::string b300 = std::to_string(base + 300);

    // The wallet: a's two non-zero rows copied, the 0 and the def past a
    // bigint's range not; b's develop row kept over the wallet's.
    // The table itself, not WalletStore: this runs on a database that stands at 46, before 149 made the function the store reads through.
    const auto purse = [&](const std::string& id) {
        const auto rows = session.exec("select currency_def, amount from character_currencies where character_id = $1", {id});
        std::map<uint64_t, uint64_t> wallet;
        for (int row = 0; row < rows.rows(); ++row) wallet[rows.identifier(row, 0)] = rows.unsigned_integer(row, 1);
        return wallet;
    };
    const std::map<uint64_t, uint64_t> a{{kCopper, 12345}, {kNodeCurrency, 29}};
    check(purse("wm-a") == a, "wm-a's non-zero wallet rows must be in character_currencies");
    check(purse("wm-b") == (std::map<uint64_t, uint64_t>{{kCopper, 777}}),
          "a character_currencies row already there must be kept");
    check(rows_counted(session, "select count(*) from character_currencies") == 3,
          "only the two non-zero storable rows may be copied");
    if (wallet_table)
        check(rows_counted(session, "select count(*) from character_wallet") == 5,
              "character_wallet stays whole until 47");

    // Processing jobs (43): the Unix start moved, the converted one left.
    check(rows_counted(session, "select count(*) from character_processing_jobs"
                         " where (craft_id = 'c1' and start_time = " + b_half + ")"
                         "    or (craft_id = 'c2' and start_time = " + b_quarter + ")") == 2,
          "processing start_time must move onto the synchronized clock once");

    // Commissions (44): accepted_at and completed_at, a null left null.
    check(rows_counted(session, "select count(*) from character_quests"
                         " where (instance_guid = 'q1' and accepted_at = " + b + " and completed_at is null)"
                         "    or (instance_guid = 'q2' and accepted_at = " + b + " and completed_at = " + b100_half + ")") == 2,
          "commission times must move onto the synchronized clock once");

    // Story quests (45): the columns, and each objective's started_at in
    // both shapes of the jsonb, with the order, the other keys, a -1 ("not
    // started"), a 0 and the variables left alone.
    check(rows_counted(session, "select count(*) from character_story_quests"
                         " where (quest_id = 1 and started_at = " + b + " and completed_at is null)"
                         "    or (quest_id = 2 and started_at = " + b + " and completed_at = " + b200 + ")"
                         "    or (quest_id = 3 and started_at = " + b + ")") == 3,
          "story quest times must move onto the synchronized clock once");
    check(rows_counted(session, "select count(*) from character_story_quests where quest_id = 1"
                         " and jsonb_typeof(objectives) = 'object'"
                         " and jsonb_array_length(objectives->'objectives') = 3"
                         " and (objectives->'objectives'->0->>'started_at')::double precision = " + b_half +
                         " and (objectives->'objectives'->0->>'count')::int = 1"
                         " and (objectives->'objectives'->1->>'started_at')::double precision = -1"
                         " and not (objectives->'objectives'->2 ? 'started_at')"
                         " and (objectives->'objectives'->2->>'count')::int = 2"
                         " and (objectives->'variables'->>'X')::int = 1") == 1,
          "an objective's started_at in {\"objectives\": [...]} must move, and nothing else");
    check(rows_counted(session, "select count(*) from character_story_quests where quest_id = 2"
                         " and jsonb_typeof(objectives) = 'array'"
                         " and jsonb_array_length(objectives) = 2"
                         " and (objectives->0->>'started_at')::double precision = " + b300 +
                         " and (objectives->1->>'started_at')::double precision = 0") == 1,
          "an objective's started_at in the bare array must move, and a 0 stay");
    check(rows_counted(session, "select count(*) from character_story_quests where quest_id = 3"
                         " and objectives = '[]'::jsonb") == 1,
          "an empty objective list must stay empty");
}

}  // namespace

int main() {
    try {
        check_list();
        check_frozen();
    } catch (const std::exception& error) {
        std::cout << "test_wallet_migration: FAILED: " << error.what() << "\n";
        return 1;
    }

    const char* url = std::getenv("AOC_DATABASE_URL");
    if (!url || !*url) {
        std::cout << "test_wallet_migration: list ok; the rest skipped (set AOC_DATABASE_URL to run it)\n";
        return 0;
    }

    try {
        const aoc::test::OwnDatabase schema(url, "aoc_test_wallet_migration", aoc::test::OwnDatabase::Mode::Empty);
        Database database(schema.url());

        // A database as playtest left it: everything up to 45, not 46.
        const auto before = migrations_up_to(45);
        check(before.back().version == 45, "the list before 46 must end at 45");
        check(apply_schema(database, before) == 45, "the database must stand at 45 first");
        {
            auto session = database.session();
            session.exec("insert into characters (id, name) values ('wm-a', 'Wallet A'), ('wm-b', 'Wallet B')");
            const auto wallet_row = [&](const char* id, const std::string& currency, uint64_t amount) {
                session.exec("insert into character_wallet (character_id, currency_def, amount) values ($1, $2, $3)",
                             {std::string(id), currency, std::to_string(amount)});
            };
            wallet_row("wm-a", std::to_string(kCopper), 12345);
            wallet_row("wm-a", std::to_string(kNodeCurrency), 29);
            wallet_row("wm-a", std::to_string(kOther), 0);                 // spent to nothing
            wallet_row("wm-a", "18446744073709551615", 5);                  // past a bigint's range
            wallet_row("wm-b", std::to_string(kCopper), 555);              // develop's row below wins
            session.exec("insert into character_currencies (character_id, currency_def, amount) values ($1, $2, 777)",
                         {std::string("wm-b"), std::to_string(kCopper)});

            session.exec("insert into character_processing_jobs (character_id, craft_id, transaction_id, station_key,"
                         " recipe_id, quantity, start_time, duration, status, selections, item_rolls, xp_rolls,"
                         " player_level) values"
                         " ('wm-a', 'c1', 't1', 'avens:1', 1, 1, 1790000000.5, 30, 2, '{}', '[]', '[]', 10),"
                         " ('wm-a', 'c2', 't2', 'avens:1', 1, 1, 9000000.25, 30, 2, '{}', '[]', '[]', 10)");
            session.exec("insert into character_quests (character_id, instance_guid, quest_id, objective_id,"
                         " objective_instance, preview_guid, board, node_id, progress, target, state, accepted_at,"
                         " completed_at) values"
                         " ('wm-a', 'q1', 1, 1, 'o1', 'p1', 'avens:board', 1, 0, 5, 1, 1790000000, null),"
                         " ('wm-a', 'q2', 2, 2, 'o2', 'p2', 'avens:board', 1, 5, 5, 3, 1790000000, 1790000100.5)");
            session.exec("insert into character_story_quests (character_id, quest_id, instance_guid, preview_guid,"
                         " state, started_at, completed_at, objectives) values"
                         " ('wm-a', 1, 'g1', 'p1', 1, 1790000000, null,"
                         "  '{\"objectives\": [{\"started_at\": 1790000000.5, \"count\": 1}, {\"started_at\": -1},"
                         "  {\"count\": 2}], \"variables\": {\"X\": 1}}'),"
                         " ('wm-a', 2, 'g2', 'p2', 2, 1790000000, 1790000200,"
                         "  '[{\"started_at\": 1790000300}, {\"started_at\": 0}]'),"
                         " ('wm-a', 3, 'g3', 'p3', 1, 1790000000, null, '[]')");
        }

        // The merged build's start: 46 runs, once.
        check(apply_schema(database, migrations_up_to(46)) == 46, "the list up to 46 must take the database to 46");
        check_migrated(database, true, 1781000000);

        // Safe to run again: the same rows, nothing moved twice.
        database.session().exec_script(migration_text(46));
        check_migrated(database, true, 1781000000);
        check(apply_schema(database, migrations_up_to(46)) == 46, "an up-to-date database stays at 46");
        // This row predates 86 and has no enchantment column yet.
        database.session().exec("insert into item.inventories (character_id) values ('wm-a')");
        database.session().exec("insert into item.inventory_items"
                                " (character_id, container, bag_slot, slot, instance_id, item_id, variation_id, quantity)"
                                " values ('wm-a', 0, 0, 0, 'wm-old-item', 1, 0, 1)");

        // 47 drops the old table after the copy, and the copied rows stay.
        // Seed stale Silver/Gold Money-tier rows before migration 231 to prove 231 strips them while keeping Copper/Node.
        check(apply_schema(database, migrations_up_to(230)) == 230, "migrations through 230 apply cleanly");
        {
            WalletStore pre_wallets(database);
            pre_wallets.adjust("wm-a", aoc::protocol::emit::WalletCodec::kGold, 2000, aoc::test::kSeedMoney);
            pre_wallets.adjust("wm-a", aoc::protocol::emit::WalletCodec::kSilver, 50, aoc::test::kSeedMoney);
        }
        check(apply_schema(database, migrations_up_to(232)) == 232, "the list up to 232 must take the database to 232");
        check_migrated(database, false, 1788200000);
        seed_unmoved_by_232(database);
        check(apply_schema(database) == 233, "the full list must take the database to 233");
        check_moved_by_233(database);
        database.session().exec_script(migration_text(233));  // safe to run again
        check_moved_by_233(database);
        {
            WalletStore post_wallets(database);
            const auto after_231 = post_wallets.load("wm-a");
            check(!after_231.contains(aoc::protocol::emit::WalletCodec::kGold) &&
                      !after_231.contains(aoc::protocol::emit::WalletCodec::kSilver),
                  "migration 231 strips stale Gold/Silver rows from economy.character_currencies");
        }
        check(database.session().exec("select enchantment from item.inventory_items where instance_id = 'wm-old-item'").integer(0, 0) == 0,
              "migration 86 gives an existing inventory row level zero");
        check_migrated(database, false, 0);
        {
            auto session = database.session();
            check(rows_counted(session, "select count(*) from pg_tables where tablename = 'character_wallet'") == 0,
                  "47 drops character_wallet");
            check(rows_counted(session, "select count(*) from schema_version where version in (46, 47)") == 2,
                  "46 and 47 are recorded once");
        }

        // One table (D1): a currency spent to nothing keeps its row at 0, as retail's map keeps it. Every change is
        // an economy.adjust; the store has no whole-purse write.
        WalletStore wallets(database);
        const auto held = wallets.load("wm-a");
        const int64_t node_amount = held.contains(kNodeCurrency) ? static_cast<int64_t>(held.at(kNodeCurrency)) : 0;
        wallets.adjust("wm-a", kNodeCurrency, 5, aoc::test::kSeedMoney);
        wallets.adjust("wm-a", kNodeCurrency, -(node_amount + 5), aoc::test::kSeedMoney);
        check(wallets.load("wm-a").count(kNodeCurrency) == 1 && wallets.load("wm-a").at(kNodeCurrency) == 0,
              "a currency spent to nothing keeps its row at 0, as retail's map keeps it");
        check(wallets.load("wm-b") == (std::map<uint64_t, uint64_t>{{kCopper, 777}}),
              "another character's purse is its own");

        // A def past a bigint's range, and an empty character id, are refused before a statement is sent.
        bool refused = false;
        try {
            wallets.adjust("wm-a", uint64_t{1} << 63, 1, aoc::test::kSeedMoney);
        } catch (const std::invalid_argument&) {
            refused = true;
        }
        check(refused, "a CurrencyDef past a bigint's range must be refused");
        refused = false;
        try {
            wallets.adjust("", kCopper, 1, aoc::test::kSeedMoney);
        } catch (const std::invalid_argument&) {
            refused = true;
        }
        check(refused, "a wallet needs a character id");

        // develop's copper()/adjust_copper() (a plot station's charge and
        // refund) go through the one purse: the character's own currency
        // map; the charge is a delta, economy.adjust, and leaves the rest alone.
        CharacterStore character_store(database);
        CharacterRecord record;
        record.id = "wm-c";
        record.name = "Purse";
        record.world_id = "na-east-live-01";
        record.class_name = "Fighter";
        record.race_name = "Kaelar";
        record.gender_name = "Male";
        record.archetype_id = 0x5429e69540ee0138ULL;
        record.level = 5;
        character_store.save(record);
        const std::map<uint64_t, uint64_t> purse{{kCopper, 1000}, {kNodeCurrency, 29}};
        for (const auto& [currency, amount] : purse) wallets.adjust("wm-c", currency, static_cast<int64_t>(amount), aoc::test::kSeedMoney);

        aoc::net::world_state::WorldState world(character_store);
        check(world.login("conn", "wm-c"), "wm-c must log in");
        aoc::net::CharacterPersistence stored(database, world, character_store);

        // Before this session read the stored wallet: nothing to spend, and
        // nothing written over it.
        check(!stored.wallet_restored("wm-c"), "no wallet is read before restore()");
        check(stored.copper("wm-c") == 0, "copper() is 0 before restore()");
        check(!stored.adjust_copper("wm-c", -5, aoc::test::kSeedMoney), "adjust_copper must refuse before restore()");
        check(wallets.load("wm-c") == purse, "a refused adjust must leave the stored purse whole");

        stored.restore("wm-c");
        check(stored.wallet_restored("wm-c"), "restore() reads the wallet");
        check(stored.copper("wm-c") == 1000, "copper() is the restored Copper entry");
        const auto restored = world.find("wm-c");
        check(restored && restored->currencies == purse, "restore() puts every currency on the character");

        check(stored.adjust_copper("wm-c", -600, aoc::test::kSeedMoney), "adjust_copper must store once restored");
        check(stored.copper("wm-c") == 400, "copper() follows adjust_copper");
        check((wallets.load("wm-c") == std::map<uint64_t, uint64_t>{{kCopper, 400}, {kNodeCurrency, 29}}),
              "adjust_copper moves Copper and leaves the node currency");
        const auto charged = world.find("wm-c");
        check(charged && charged->currencies.at(kCopper) == 400 && charged->currencies.at(kNodeCurrency) == 29,
              "the character's own map is what adjust_copper changed");
        check(!stored.adjust_copper("wm-c", -401, aoc::test::kSeedMoney) && stored.copper("wm-c") == 400 &&
                  wallets.load("wm-c").at(kCopper) == 400,
              "a charge past the balance is refused, in the database and on the character");
        check(stored.adjust_copper("wm-c", 600, aoc::test::kSeedMoney) && stored.copper("wm-c") == 1000 && wallets.load("wm-c").at(kCopper) == 1000,
              "a refund adds back");
        check(stored.adjust_copper("wm-c", -600, aoc::test::kSeedMoney), "charged again");

        // `!money` and `!gold` pass the difference to adjust_copper; another currency of the wallet is left alone.
        check(world.set_currency("wm-c", kNodeCurrency, 30), "set_currency on a logged-in character");
        check(stored.adjust_copper("wm-c", 100, aoc::test::kSeedMoney) && stored.copper("wm-c") == 500 &&
                  (wallets.load("wm-c") == std::map<uint64_t, uint64_t>{{kCopper, 500}, {kNodeCurrency, 29}}),
              "adjust_copper leaves the other currencies as stored");

        // The database is the one authority: a charge adopts the stored balance (apply_adjusted), whatever memory
        // held. Here memory fell below the database, and then above it.
        check(world.set_currency("wm-c", kCopper, 300), "memory falls below the database");
        check(stored.adjust_copper("wm-c", -100, aoc::test::kSeedMoney) && stored.copper("wm-c") == 400 &&
                  wallets.load("wm-c").at(kCopper) == 400,
              "a charge adopts the stored balance");
        check(world.set_currency("wm-c", kCopper, 9000), "memory rises above the database");
        check(!stored.adjust_copper("wm-c", -401, aoc::test::kSeedMoney) && wallets.load("wm-c").at(kCopper) == 400,
              "a debit past the STORED balance is refused although memory could pay it");
        check(stored.adjust_copper("wm-c", -400, aoc::test::kSeedMoney) && stored.copper("wm-c") == 0 && wallets.load("wm-c").at(kCopper) == 0,
              "a charge spends the stored balance to 0 and memory follows");

        // Money-tier Gold/Silver currency credits normalize into base Copper (never creating a separate Gold/Silver row).
        const auto after_gold = stored.adjust_currency("wm-c", aoc::protocol::emit::WalletCodec::kGold, 3, aoc::test::kSeedMoney);
        check(after_gold && *after_gold == 30000 && stored.copper("wm-c") == 30000,
              "adjust_currency normalizes Gold x10000 into Copper");
        const auto after_silver = stored.adjust_currency("wm-c", aoc::protocol::emit::WalletCodec::kSilver, 25, aoc::test::kSeedMoney);
        check(after_silver && *after_silver == 32500 && stored.copper("wm-c") == 32500,
              "adjust_currency normalizes Silver x100 into Copper");
        const auto stored_map = wallets.load("wm-c");
        check(!stored_map.contains(aoc::protocol::emit::WalletCodec::kGold) &&
                  !stored_map.contains(aoc::protocol::emit::WalletCodec::kSilver) &&
                  stored_map.at(kCopper) == 32500,
              "normalized Gold/Silver credits never create separate non-Copper Money rows");
    } catch (const std::exception& error) {
        std::cout << "test_wallet_migration: FAILED: " << error.what() << "\n";
        return 1;
    }

    std::cout << "test_wallet_migration: ok\n";
    return 0;
}
