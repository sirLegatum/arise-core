#pragma once
// ============================================================================
//  character_persistence.h — what a character keeps when it logs out.
//
//  Six things outlive a session and none of them are the character's own
//  state: the skill build, the experience earned on every clock but
//  adventuring, the player's preferences, the action bar, the Embersprings
//  it is attuned to, and the node it is mayor/citizen of -- and since the
//  crate trade, the wallet (docs/trading.md 4.3) and what its crate mules
//  carry (4.6). Each has a store of its own in Postgres, each is read once
//  at login and written whenever it changes, and the first four were members
//  of `GameServer` with their loading and saving spread through fourteen
//  thousand lines of packet handling.
//
//  They are gathered here because they answer one question together --
//  *what does this character get back?* -- and because none of them needs
//  anything else the server owns. This class talks to six stores, the
//  world's character state and the repository that holds the creation blob.
//  It sends no bunches, touches no connection and takes no lock: a character
//  can be restored without a client being anywhere near it, which is what
//  makes it testable at all.
//
//  Three pieces of state are kept here rather than only written. The action
//  bar the player is dragging around lives in memory between saves, and the
//  code that drags it needs the same copy the store was filled from --
//  `bar()` hands that out. The node roles are read far more often than they
//  change (every receive-path 751/749/441 and `!mayor`/`!plot`), on threads
//  that must not take a database round trip to answer -- `node_roles()`
//  hands out the cache `restore()` and `save_node_roles()` keep current. A
//  crate mule's cargo (docs/trading.md 4.6) belongs to the mule item, not to
//  anything in the world, so the copy the store was read into is the one
//  there is -- `mule_cargo()` hands it out, `store_mule_cargo_with_goods()` writes one
//  mule's back together with the crate's inventory change. The vehicles the
//  Caravan Master sold the character (migration 49, docs/persistence.md
//  "Stabled vehicles") are kept the same way -- `vehicles()` is the copy read
//  at login, `purchase_vehicle()` stores a new one with its price in one
//  transaction, `launch_vehicle()` takes the fee, grants the deploy item and
//  sets the vehicle's state in one -- so that a window never reads the
//  database. The crates in a vehicle's store move the way a mule's do
//  (`store_vehicle_crates_with_goods()`: the vehicle's rows are the inventory
//  save's companion) and, between a warehouse's crate tab and a stabled
//  vehicle, in a transaction of their own (`store_vehicle_crates_with_rows()`);
//  both heal what memory holds when a transaction's outcome is unknown -- and so do the launch, the placement, the reset and a GM's wagon (`launch_vehicle`, `place_vehicle`,
//  `reset_vehicles`, `add_active_vehicle`), by the same classifier: an exception that is not the server's own verdict is read again, once, and memory takes what the database holds. When the database
//  cannot be read again either, the crate and turn-in answers say `unresolved` -- not a refusal: nothing says whether the COMMIT landed -- and the character's vehicles are held as not read until they are
//  read again (the reviewer review CR4b).
//
//  The wallet is the character's own (`Character::currency`, every
//  CurrencyDef it holds), stored in develop's character_currencies
//  (decision D1 of the 2026-10-01 develop sync; migration 46 moved
//  character_wallet's rows there). Every change to it is a delta through
//  economy.adjust (migration 30) -- alone (`adjust_copper`) or in the same
//  transaction as the goods (`store_with_money`, `store_trade`) -- and the
//  character's own map adopts the stored balance after the commit
//  (`apply_adjusted`): the database is the one authority, no writer stores
//  the whole wallet. develop's copper-only `copper()` and `adjust_copper()`
//  read and move its Copper entry; nothing keeps a second copy of it.
// ============================================================================

#include "items/mule_cargo.h"
#include "items/staging_inventory_repository.h"
#include "features/caravans/data/commit_outcome.h"
#include "features/caravans/storage/stabled_vehicle_store.h"
#include "features/crafting/storage/known_recipe_store.h"
#include "features/nodes/storage/node_reputation_store.h"
#include "features/professions/storage/certification_store.h"
#include "net/character/character_preferences.h"
#include "net/world_state/character_customization_source.h"
#include "net/world_state/world_state.h"
#include "protocol/emit/actionbar_codec.h"
#include "protocol/emit/wallet_codec.h"
#include "storage/postgres/character_state_store.h"
#include "storage/postgres/character_store.h"
#include "storage/postgres/inventory_repository.h"
#include "storage/postgres/mule_cargo_store.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace aoc::net {

class CharacterPersistence {
public:
    /// Whether a failed transaction leaves NO DOUBT that nothing was committed (a rollback the server or this layer reported, or an invalid argument thrown before any statement); false for a failure that may have landed
    /// after the COMMIT (a connection that died, a pooler's answer). The one classifier: the callers that keep a copy of what they wrote (the warehouse window's session) forget it when this is false.
    static bool nothing_committed(const std::exception& failure);

    /// `database` is where the four stores live; `characters` is the world's
    /// own state, which is what a restore writes into; `repository` holds the
    /// blob the client sent at creation.
    CharacterPersistence(aoc::storage::pg::Database& database,
                         aoc::net::world_state::WorldState& characters,
                         aoc::storage::pg::CharacterStore& repository)
        : database_(database), characters_(characters), repository_(repository), skills_(database),
          leveling_(database), preferences_(database), actionbars_(database), attunements_(database),
          home_(database), wallets_(database), mule_cargo_store_(database), vehicle_store_(database), node_roles_(database),
          node_reputation_store_(database), known_recipe_store_(database), certification_store_(database) {}

    // ---- reading, once, at login -----------------------------------------

    /// Everything this character had, in the order the rest of the server
    /// needs it.
    ///
    /// The order is the one the five calls had where they stood, kept
    /// deliberately: preferences land before the customization the
    /// appearance is derived from, so a hidden helmet never reaches the
    /// client and is then taken away again, and the bar is read before the
    /// first drag can race it -- a drag against an empty bar overwrites what
    /// is stored.
    void restore(const std::string& character_id);

    // ---- writing, whenever something changes ------------------------------

    /// One writer for the whole preference row: the store replaces it, so
    /// saving one choice has to carry the others with it rather than reset
    /// them to their defaults. The current values come from the character.
    void save_preference(const std::string& character_id,
                         const std::function<void(CharacterPreferences&)>& change);

    /// The tag choice, so the next login and the next server start keep it.
    void save_gm_tag(const std::string& character_id, bool wanted) {
        save_preference(character_id, [&](CharacterPreferences& p) {
            p.gm_tag = wanted;
            p.dev_tag = false;
        });
    }

    /// The DEV tag choice, mutually exclusive with the GM tag.
    void save_dev_tag(const std::string& character_id, bool wanted) {
        save_preference(character_id, [&](CharacterPreferences& p) {
            p.dev_tag = wanted;
            p.gm_tag = false;
        });
    }

    /// The build as the character now holds it. Read back from the world
    /// rather than taken from the caller: a purchase is applied to the
    /// character first, and what is stored has to be what it ended up with.
    void save_build(const std::string& character_id);

    void save_leveling(const std::string& character_id, uint64_t leveling_type, int64_t experience);

    void save_actionbar(const std::string& character_id);

    /// The attuned set as the character now holds it, read back from the
    /// world like the build: a discovery or `!attune` changes the character
    /// first, and what is stored is what it ended up with.
    void save_attunements(const std::string& character_id);

    /// The home as the character now holds it, read back from the world like
    /// the attuned set: a 142 sets it there first.
    void save_home_attunement(const std::string& character_id);

    /// `!mayor`'s own write (node_commands.inl): the database first, the
    /// cache (`node_roles()` below) updated only once it succeeded, so a
    /// failed write leaves the cache -- and so every later read/reply --
    /// exactly as it was. False on failure, so the caller's own reply can
    /// say so, the one store here whose caller needs that rather than only
    /// the warning `guard` above already logs.
    bool save_node_roles(const std::string& character_id, const aoc::storage::pg::NodeRoles& roles) {
        try {
            node_roles_.save(character_id, roles);
        } catch (const std::exception& failure) {
            spdlog::warn("[Mayor] Cannot store the node roles of {}: {}", character_id, failure.what());
            return false;
        }
        adopt_node_roles(character_id, roles);
        return true;
    }

    /// The character's node roles read from the database into the cache, and returned: the row as stored right now,
    /// for a character that is offline too (`node_roles()` below is `{0, 0}` for one nobody restored, which a writer
    /// building on it would store over its cooldown and dues). `!mayor`/`!setmayor` (NodeMayorService) take their base
    /// row from here, and re-read the mayor they displace here, so a row changed outside the server (SQL) never
    /// lingers in the cache. Nothing on failure (a warning is logged, the cache stays as it was).
    std::optional<aoc::storage::pg::NodeRoles> reload_node_roles(const std::string& character_id);

    /// A plot station's charge or refund (StationCraft, ProcessingJobs): the Copper entry moves by `delta`, as one
    /// economy.adjust (migration 30) rather than the whole wallet written back, so a second writer of the same
    /// purse cannot be overwritten. The character's Copper (`copper()` below) takes the stored balance only after
    /// the commit; the client hears of the change from WalletReplication on the heartbeat
    /// (`GameServer::replicate_wallet`). Also `!gold` and `!money`, which pass the difference to the amount they
    /// set. False, nothing changed, when the database refused it (a debit past the balance is AR001, logged by the
    /// connection) and before the stored wallet was read this session. `tag` is the money ledger's reason for the
    /// change (economy.money_ledger, migration 131), here and in every writer below.
    bool adjust_copper(const std::string& character_id, int64_t delta, const aoc::storage::pg::MoneyTag& tag) {
        if (!was_restored(character_id, kRestoredWallet)) {
            never_restored("[Wallet]", character_id, "refusing to change its wallet");
            return false;
        }
        if (!characters_.find(character_id)) return false;
        int64_t balance = 0;
        try {
            balance = wallets_.adjust(character_id, kCopper, delta, tag);
        } catch (const std::exception& failure) {
            spdlog::warn("[Wallet] Cannot change the copper of {} by {}: {}", character_id, delta, failure.what());
            return false;
        }
        apply_adjusted(character_id, kCopper, balance);
        return true;
    }

    /// `adjust_copper` for any currency of the wallet (the harbours' Node_Currency_Def, `!harbour nodecurrency`):
    /// one economy.adjust, and the character's entry takes the stored balance after the commit, which is returned.
    /// Nothing, nothing changed, when the database refused it (AR001 below zero) or the stored wallet was not read
    /// this session.
    std::optional<uint64_t> adjust_currency(const std::string& character_id, uint64_t currency, int64_t delta,
                                            const aoc::storage::pg::MoneyTag& tag) {
        if (!was_restored(character_id, kRestoredWallet)) {
            never_restored("[Wallet]", character_id, "refusing to change its wallet");
            return std::nullopt;
        }
        if (!characters_.find(character_id)) return std::nullopt;
        const auto norm = aoc::protocol::emit::WalletCodec::normalize_money_delta(currency, delta);
        int64_t balance = 0;
        try {
            balance = wallets_.adjust(character_id, norm.currency, norm.delta, tag);
        } catch (const std::exception& failure) {
            spdlog::warn("[Wallet] Cannot change currency {:#x} of {} by {}: {}", norm.currency, character_id, norm.delta,
                         failure.what());
            return std::nullopt;
        }
        return apply_adjusted(character_id, norm.currency, balance);
    }

    /// After a committed economy.adjust (`stored_balance` is what it returned): the character's `currency` takes
    /// the stored balance, which is returned. The database is the one authority for the wallet -- no writer stores
    /// the whole purse from memory any more -- so memory adopts what was committed and never computes its own.
    /// ponytail: two threads can reach a wallet (run_loop and combat_loop); client_mu_ orders them
    /// (game_server_receive.inl, game_server.h), so the adjust + adopt of one character do not interleave. They are
    /// not atomic by themselves: a writer outside that lock could adopt in the opposite order of its commit. A
    /// per-character lock around adjust + adopt if one ever does.
    uint64_t apply_adjusted(const std::string& character_id, uint64_t currency, int64_t stored_balance) {
        const auto amount = static_cast<uint64_t>(stored_balance);
        characters_.set_currency(character_id, currency, amount);
        return amount;
    }

    /// One currency change that is stored together with the goods it pays for or is paid by (a sale, a certificate
    /// or crate trade, a craft's fee, a loot box): `goods` is an inventory change that saves once
    /// (`PostgresInventoryRepository::with_companion`), and economy.adjust(`delta`) runs in that save's transaction.
    /// Both commit or neither: a debit past the stored balance (AR001), a stale inventory (AR002) or goods that
    /// do not fit throw, and nothing was stored. The character's wallet adopts the stored balance only after the
    /// commit, and the balances come back in `changes`' order. The caller refuses first against the purse in
    /// memory, so a client sees the usual message; the database's refusal is the backstop.
    struct MoneyChange {
        uint64_t currency;
        int64_t delta;
        aoc::storage::pg::MoneyTag tag;  ///< Required: a change without a reason would be booked as whichever MoneyReason is 0.
        MoneyChange(uint64_t currency, int64_t delta, aoc::storage::pg::MoneyTag tag) : currency(currency), delta(delta), tag(std::move(tag)) {}
    };
    /// `also`, when set, runs inside the same transaction after the adjusts: a row that belongs to the same event
    /// (a processing job's, StationProcessingJob store) and must stand or fall with the goods and the coin.
    std::vector<uint64_t> store_with_money(aoc::items::PostgresInventoryRepository& inventory,
                                           const std::string& character_id, const std::vector<MoneyChange>& changes,
                                           const std::function<void()>& goods,
                                           const std::function<void(aoc::storage::pg::Session&)>& also = {}) {
        std::vector<int64_t> stored(changes.size(), 0);
        std::vector<uint64_t> normalized_currencies(changes.size(), 0);
        inventory.with_companion(
            [&](aoc::storage::pg::Session& session) {
                for (size_t i = 0; i < changes.size(); ++i) {
                    const auto norm =
                        aoc::protocol::emit::WalletCodec::normalize_money_delta(changes[i].currency, changes[i].delta);
                    normalized_currencies[i] = norm.currency;
                    stored[i] = aoc::storage::pg::WalletStore::adjust(session, character_id, norm.currency,
                                                                      norm.delta, changes[i].tag);
                }
                if (also) also(session);
            },
            goods);
        std::vector<uint64_t> now;
        for (size_t i = 0; i < changes.size(); ++i)
            now.push_back(apply_adjusted(character_id, normalized_currencies[i], stored[i]));
        return now;
    }
    /// The one-currency form; returns what the character now holds.
    uint64_t store_with_money(aoc::items::PostgresInventoryRepository& inventory, const std::string& character_id,
                              uint64_t currency, int64_t delta, const aoc::storage::pg::MoneyTag& tag, const std::function<void()>& goods) {
        return store_with_money(inventory, character_id, {{currency, delta, tag}}, goods).front();
    }

    /// Runs wallet adjusts together with `also` in ONE PostgreSQL transaction when no carried-inventory save is part of
    /// the write (for example a buy-order turn-in fulfilled solely from warehouse storage, #1978). Memory adopts the
    /// stored wallet balances only after the transaction commits.
    std::vector<uint64_t> store_money_with_also(const std::string& character_id, const std::vector<MoneyChange>& changes,
                                                const std::function<void(aoc::storage::pg::Session&)>& also);

    /// One side of a player trade (docs/player-trade.md section 14, "The stored step"): the character, what its
    /// inventory is to become -- the record a StagingInventoryRepository kept for it (`StagingInventoryRepository::find`),
    /// nothing when its items did not change -- and the change to its Copper: minus what it gave, plus what it got.
    struct TradeSide {
        std::string character_id;
        std::optional<aoc::items::StagedInventory> inventory;
        int64_t copper = 0;
        aoc::storage::pg::Lineage from;   ///< The new id of each item the side receives -> the id it was made from (the item ledger's from_instance).
    };
    /// How a trade's store ended. Done: stored, and every wallet and every bot's half adopted (a wallet that could not be
    /// read again after a doubtful ending, below, is held as not read instead). Anything else: no wallet and no bot's
    /// half was adopted, and nothing was stored (but for a doubtful ending, below); the inventories' caches equal the
    /// database either way.
    enum class TradeStored { Done, NoFunds, Stale, Failed };
    /// The `store_with_money` rules for the sides of a trade: both inventories and both wallets in ONE transaction
    /// (`PostgresInventoryRepository::save_together`, the ledger reason player_trade), each wallet by one
    /// economy.adjust of its side's `copper` (none for 0) in the transaction's companion, the sides in character-id
    /// order like the inventories, so that no two trades can wait for each other. The inventories' caches take what
    /// was stored and each wallet adopts its stored balance (`apply_adjusted`) only after the commit; until then
    /// nothing in memory moves.
    /// A side whose session is transient -- a test bot (`login_transient`), which has no row and whose wallet is never
    /// restored (`adjust_copper` refuses it) -- is not stored: its inventory goes to `bots` (the
    /// TransientInventoryRepository that holds it) and its Copper is changed in memory, both after the commit of the
    /// others and not at all when that fails; a debit past its purse in memory is NoFunds, before anything is stored.
    /// NoFunds when a stored purse cannot pay (AR001: the caller refuses against the purse in memory first, this is the
    /// backstop). Stale when a stored inventory is not the one the staged one was derived from (AR002, another writer):
    /// the inventories' caches were read again, and the caller sends both players' inventories and wallets again.
    /// Failed, nothing stored, when a side is not in the world, is listed twice, is persistent and its stored wallet
    /// was not read this session, or holds an inventory of another owner, and when the database refuses (an instance
    /// held in another place, 23505, among the reasons). After Failed the caller sends both players' inventories and
    /// wallets again, as after Stale: a doubtful ending (below) is answered Failed too, and memory is then moved to
    /// what the database holds, which can be a trade that landed.
    /// A transaction that ended in DOUBT (the connection died around the COMMIT: an exception that is not the server's
    /// own verdict) is decided once, here, by what the database holds (`launch_vehicle`'s rule), and the inventories
    /// decide before the wallets do. A persistent side's staged inventory that is as the trade would have left it -- at
    /// the revision the save gives, the received items under new instance ids (or in the equal stack they joined), which only this
    /// transaction writes -- is the proof that the COMMIT landed; one still at the revision it was staged from is the proof that it
    /// did not; one of each is a contradiction and stays undecided. Only when no inventory is staged, or none can be
    /// told (unreadable, saved since, staged without a loaded revision), do the wallets decide: every Copper that moved
    /// at the balance the adjust gives (the purse in memory plus the side's change) is a trade that happened, every one
    /// at the purse is a trade that did not, anything else (a drifted purse, a wallet that cannot be read, some of each)
    /// is undecided. A trade that HAPPENED is Done: each wallet whose Copper moved takes its stored balance, compared
    /// with nothing (one that cannot be read is held as not read until its next login, and logged, but the trade still
    /// happened), and the bot's half is applied, as after any commit, so that nothing a player gave is destroyed and
    /// nothing a bot gave is kept. One that DID NOT, and an undecided one, are Failed: the bot's half is not applied,
    /// the inventories' caches and the wallets of the persistent sides are read again so that memory holds what the
    /// database holds, a wallet that cannot be read is held as not read until its next login, and an undecided one
    /// logs, as an error, that the bot's half may be owed.
    /// `also`, when set, runs in the transaction after the wallets' adjusts (nothing when empty; nothing in production
    /// today, as `purchase_vehicle`'s `rows`): where the tests of an unknown outcome commit the transaction themselves
    /// and lose the answer.
    TradeStored store_trade(aoc::items::PostgresInventoryRepository& inventory, aoc::items::IInventoryRepository& bots,
                            const std::vector<TradeSide>& sides,
                            const std::function<void(aoc::storage::pg::Session&)>& also = {});

    /// The character's copper (docs/player-wallet.md): the Copper entry of
    /// the wallet the world state holds, which `restore()` filled from the
    /// store, so the heartbeat never reads the database. 0 for a character
    /// nobody has restored.
    uint64_t copper(const std::string& character_id) const { return currency(character_id, kCopper); }
    /// What the character holds of any `currency` (a CurrencyDef), from the same wallet; 0 for a character nobody has restored.
    uint64_t currency(const std::string& character_id, uint64_t currency) const {
        const auto state = characters_.find(character_id);
        if (!state) return 0;
        const auto it = state->currencies.find(currency);
        return it == state->currencies.end() ? 0 : it->second;
    }

    /// Whether the stored wallet was read this session: a purchase priced
    /// against a purse that failed to load would be priced against nothing.
    bool wallet_restored(const std::string& character_id) const {
        return was_restored(character_id, kRestoredWallet);
    }

    /// A crate moves between the inventory and a mule's saddle bags: `next` is the mule's bags as they will be, and
    /// `goods` is the inventory change that goes with it (the crate off the back for a load, onto it for an unload),
    /// an EquipmentService call that saves once. The bags are written as the inventory save's companion, so both
    /// commit in ONE transaction: item.instances (migration 31) refuses an instance in inventory_items and mule_cargo
    /// at once, and a crate is in the bag or on the back, never in both or neither. The character's copy
    /// (`mule_cargo()`) takes `next` only after the commit. Refused (false, nothing changed) before the stored cargo
    /// was read this session -- empty bags saved over it would lose the crates in them. Throws, nothing changed, when
    /// either half could not be stored.
    bool store_mule_cargo_with_goods(aoc::items::PostgresInventoryRepository& inventory,
                                     const std::string& character_id, uint64_t mount_item_id,
                                     const aoc::items::MuleCargo& next, const std::function<void()>& goods) {
        if (!was_restored(character_id, kRestoredMuleCargo)) {
            spdlog::warn("[Trade] {} was never restored this session; refusing to write over its mule cargo",
                         character_id);
            return false;
        }
        inventory.with_companion(
            [&](aoc::storage::pg::Session& session) {
                aoc::storage::pg::MuleCargoStore::write(session, character_id, mount_item_id, next);
            },
            goods);
        mule_cargo(character_id, mount_item_id) = next;
        return true;
    }
    /// Crates leave a mule's saddle bags for the ground: a despawning crate mule's
    /// (crate_drop.inl `drop_mule_cargo`, world/mule_cargo_drop.h). `next` is the mule's bags as they will be, each
    /// bag as it is now or emptied -- a crate going INTO a bag comes off the back in the same transaction
    /// (`store_mule_cargo_with_goods`), never this way. The mule's rows are replaced in one transaction
    /// (MuleCargoStore::save, plain SQL on item.mule_cargo, which the server's role may write); deleting a crate's row
    /// takes its instance out of item.instances (migration 48's trigger) in the same commit. `ground_rows`, when
    /// given, runs in that same transaction (#646): the crate's row of item.ground_crates is written there, so the
    /// instance is in its bag or in its ground row at COMMIT, never both (the registry, migration 31, refuses it),
    /// never neither; a crate with no row (its owner's bags are memory only) is registered nowhere and the pick-up
    /// that puts it in an inventory registers it there. The character's copy
    /// (`mule_cargo()`) takes `next` only after the commit. Refused (false, nothing changed) before the stored cargo
    /// was read this session, or for a `next` that puts anything in a bag. Throws, nothing changed, when it could not
    /// be stored.
    bool store_mule_cargo_emptied(const std::string& character_id, uint64_t mount_item_id,
                                  const aoc::items::MuleCargo& next,
                                  const std::function<void(aoc::storage::pg::Session&)>& ground_rows = {}) {
        if (!was_restored(character_id, kRestoredMuleCargo)) {
            spdlog::warn("[Trade] {} was never restored this session; refusing to write over its mule cargo",
                         character_id);
            return false;
        }
        const auto& now = mule_cargo(character_id, mount_item_id);
        for (size_t bag = 0; bag < next.bags.size(); ++bag)
            if (next.bags[bag] && next.bags[bag] != now.bags[bag]) {
                spdlog::error("[Trade] Refusing to put {} in saddle bag {} of mule {:#x} of {} without the inventory "
                              "change that goes with it", next.bags[bag]->id, bag + 1, mount_item_id, character_id);
                return false;
            }
        mule_cargo_store_.save(character_id, mount_item_id, next, ground_rows);
        mule_cargo(character_id, mount_item_id) = next;
        return true;
    }
    /// One mule's bags as the store holds them now, read again (empty bags for a mule with no rows); nothing when they
    /// cannot be read. For a store whose outcome is unknown (crate_drop.inl drop_mule_cargo). Touches no copy in memory.
    std::optional<aoc::items::MuleCargo> stored_mule_cargo(const std::string& character_id, uint64_t mount_item_id) {
        try {
            auto hold = mule_cargo_store_.load(character_id);
            const auto it = hold.find(mount_item_id);
            return it == hold.end() ? aoc::items::MuleCargo{} : it->second;
        } catch (const std::exception& ex) {
            spdlog::warn("[Trade] The mule cargo of {} could not be read again: {}", character_id, ex.what());
            return std::nullopt;
        }
    }
    /// Whether the stored cargo was read this session: a bag shown empty
    /// because its store failed to load is not empty.
    bool mule_cargo_restored(const std::string& character_id) const {
        return was_restored(character_id, kRestoredMuleCargo);
    }

    // ---- what a crate mule carries ----------------------------------------

    /// One mule's bags, by its item record, the same copy the store was
    /// read into. Empty bags for a mule nothing was ever put in.
    aoc::items::MuleCargo& mule_cargo(const std::string& character_id, uint64_t mount_item_id) {
        return mule_cargo_[character_id][mount_item_id];
    }

    // ---- the vehicles the Caravan Master sold it ---------------------------

    /// Sets the item-stat lookup used by `StabledVehicleStore` to size caravan crate grids from installed parts and quality.
    void set_caravan_part_stat_lookup(aoc::net::CaravanPartStatLookup lookup) {
        vehicle_store_.set_part_stat_lookup(std::move(lookup));
    }

    /// The character's stabled vehicles, both types, in the order they were bought: the copy `restore()` read at login and `purchase_vehicle` adds to after a
    /// commit, which the Caravan Master's list and its limit are answered from -- no window reads the database. Empty for a character nobody has restored, and
    /// for one whose read failed: `vehicles_restored` tells those from a character that keeps none.
    const std::vector<aoc::net::StabledVehicle>& vehicles(const std::string& character_id) const {
        static const std::vector<aoc::net::StabledVehicle> kNone;
        const auto it = vehicles_.find(character_id);
        return it == vehicles_.end() ? kNone : it->second;
    }
    /// Whether the stored vehicles were read this session: a list shown empty because its read failed is not empty, and a limit counted on it would be counted on nothing.
    bool vehicles_restored(const std::string& character_id) const { return was_restored(character_id, kRestoredVehicles); }
    /// Whether the character's stored vehicles are HELD as not read: the server restored the character, or a crate transaction of unknown outcome shut its gate (`hold_vehicles_as_not_read`), and `kRestoredVehicles` is not set. It is the
    /// character's and nothing clears it at a logout: a login's restore or `reread_vehicles` opens it. False for a character this process has not read at all -- an owner whose wagon has stood since the start and who has not logged in
    /// --, whose wagon's copy of its store was read with the rows; `vehicles_restored` is false for it as well, and is the question for a WRITE.
    bool vehicles_held_as_not_read(const std::string& character_id) const {
        const auto it = restored_.find(character_id);
        return it != restored_.end() && (it->second & kRestoredVehicles) == 0;
    }
    /// The character's stored vehicles READ AGAIN, once, now -- the read `restore` makes at login, for a character the server holds: the list is replaced by what the database holds and `kRestoredVehicles` is set when the read works, which opens
    /// the gate that a transaction ending in an outcome that could not be read (`unresolved`) closed until the next login. True when it worked; false when the read failed -- the list is then empty and unread, and the log says why. A turn-in
    /// whose outcome is unresolved is settled from this read (CaravanService::settle_turn_in, the reviewer review CR4b, finding D).
    bool reread_vehicles(const std::string& character_id);

    /// How a purchase ended. Anything but Done stored neither the vehicle nor the coin, and changed nothing in memory.
    enum class VehicleSale { Done, NoFunds, Failed };
    /// `vehicle` is bought for `price` of `currency`: its row, its parts and the debit in ONE transaction (StabledVehicleStore::purchase), and only after the commit
    /// does the character's wallet adopt the stored balance (`apply_adjusted`) and `vehicles()` take the vehicle -- memory follows the database, never the other way
    /// round. NoFunds when the stored purse cannot pay (AR001: the caller refuses against the purse in memory first, this is the backstop); Failed, nothing changed,
    /// when the wallet or the vehicles were not read this session, the character is not in the world, or the database refuses -- a part instance held in another place
    /// (23505) among the reasons. A transaction that ended in DOUBT (the connection died around the COMMIT: an exception that is not the server's own verdict) is healed once, here: the vehicle's row and the wallet are read again, and a
    /// row that is there is a purchase that happened -- Done, the wallet takes the stored balance and the list the row -- and one that is not is Failed with everything as it was; a database that cannot be read again holds the
    /// character's vehicles as not read (Failed). `rows` runs in the transaction after the debit (nothing when empty; nothing in production today, as `turn_in_vehicle`'s): where the tests of an unknown outcome commit the transaction
    /// themselves and lose the answer.
    VehicleSale purchase_vehicle(const std::string& character_id, const aoc::net::StabledVehicle& vehicle, uint64_t currency, int64_t price, const std::function<void(aoc::storage::pg::Session&)>& rows = {});

    /// A vehicle that stands in the world from its first moment -- a GM's `!caravan` wagon (docs/caravans.md M7.4 slice 5): Active, with its place -- is stored: its row and its parts in ONE
    /// transaction (StabledVehicleStore::add_active), and only after the commit does `vehicles()` take it -- memory follows the database. False, nothing changed, when the vehicles were not
    /// read this session (an Active row written over a list that was not read would be counted on nothing), the character is not in the world, or the database refuses (a part instance
    /// held in another place, 23505, among the reasons). The crates in its store are not stored here. A transaction that ended in DOUBT (the connection died around the COMMIT: an exception that is not the server's own
    /// verdict) is read again once: the vehicle's row is there -- the list takes it and the answer is true -- or it is not (false); a database that cannot be read again holds the character's vehicles as not read.
    bool add_active_vehicle(const std::string& character_id, const aoc::net::StabledVehicle& vehicle);

    /// How a launch ended. Anything but Done stored nothing and changed nothing in memory.
    enum class VehicleLaunch { Done, NoFunds, Failed };
    /// The launch of one of the character's Stabled vehicles (docs/caravans-master.md D.3): the fee, the deploy item and the vehicle's new state in ONE transaction.
    /// `goods` is the inventory change that grants the item (an EquipmentService::grant_item: it saves once), `deploy_item_id` the instance id it grants it under; the
    /// debit of `price` is the inventory save's companion (`store_with_money`), and so is the vehicle's row -- Stabled to WaitingDeploy with `deploy_item_id`
    /// (StabledVehicleStore::set_state), which finds no row, and so fails the whole transaction, for a vehicle that is not this character's or not Stabled at that moment.
    /// Only after the commit does the wallet adopt the stored balance (`apply_adjusted`) and `vehicles()` hold the vehicle in state WaitingDeploy with its deploy
    /// item -- memory follows the database, never the other way round. NoFunds when the stored purse cannot pay (AR001: the caller refuses against the purse in memory first,
    /// this is the backstop); Failed, nothing changed, when the wallet or the vehicles were not read this session (the gates of `purchase_vehicle`), the character is not in
    /// the world, the vehicle is not one of its Stabled ones in `vehicles()`, or the database refuses -- a stale inventory (AR002), goods that do not fit, an instance held in
    /// another place (23505) among the reasons. A transaction that ended in DOUBT (the connection died around the COMMIT: an exception that is not the server's own verdict) is healed once, here: the inventory's cache and
    /// the vehicle's row are read again, and a row that is WaitingDeploy with THIS deploy item is a launch that happened -- Done, the wallet takes the stored balance and the list the row --; anything else is Failed with
    /// the list as the database says; a database that cannot be read again holds the character's vehicles as not read (Failed). The `goods` did not run to their end in a healed Done: a caller that takes a snapshot from them
    /// reads the inventory again.
    VehicleLaunch launch_vehicle(aoc::items::PostgresInventoryRepository& inventory, const std::string& character_id, const std::string& vehicle_guid, uint64_t currency,
                                 int64_t price, const std::string& deploy_item_id, const std::function<void()>& goods);

    /// The placement of a launched vehicle's deployable (docs/caravans-master.md E "Slice 4"): the deploy item REMOVED from the backpack and the vehicle's row -- where the deployable
    /// stands, when its wagon is due, the item let go of -- in ONE transaction. `goods` is the inventory change that takes the item out (an EquipmentService::remove_item: it saves once),
    /// and the row is its companion (StabledVehicleStore::place), which finds no row, and so fails the whole transaction -- the item stays in the backpack -- for a vehicle that is not this
    /// character's, not WaitingDeploy, holding another item or placed already; and a removal that fails (the item is not in the backpack any more, a stale inventory: AR002) leaves the
    /// row as it was. Only after the commit does `vehicles()` hold the vehicle PLACED -- memory follows the database. False, nothing changed, when the vehicles were not read this session,
    /// the character is not in the world, the vehicle is not one of its waiting ones with that item in `vehicles()`, or the database refuses. A transaction that ended in DOUBT (the connection died around the COMMIT: an
    /// exception that is not the server's own verdict) is healed once, here: the inventory's cache and the vehicle's row are read again, and a row that is placed is a placement that happened -- true, the list takes the row,
    /// the item is out of the backpack and the caller's pile stands -- and one that still waits for its item is one that did not (false). The `goods` did not run to their end in a healed true: a caller that takes a snapshot
    /// from them reads the inventory again. A database that cannot be read again holds the character's vehicles as not read (false).
    bool place_vehicle(aoc::items::PostgresInventoryRepository& inventory, const std::string& character_id, const std::string& vehicle_guid, const std::string& deploy_item_id,
                       const aoc::net::DeployedAt& at, const std::function<void()>& goods);

    /// The placement of an EMPTY stabled caravan summoned through a Caravan Request Beacon (`Caravan_Spawn_Item_Empty`): the beacon is removed from the backpack (`goods`) and the
    /// vehicle's row goes from Stabled directly to WaitingDeploy with `at` and `deploy_due_at` (StabledVehicleStore::place_summoned_empty) in ONE transaction, refusing when the caravan
    /// holds cargo or another caravan of the character is already Active or placed. Unknown-outcome transactions heal identically to `place_vehicle`.
    bool summon_empty_vehicle(aoc::items::PostgresInventoryRepository& inventory, const std::string& character_id, const std::string& vehicle_guid, const aoc::net::DeployedAt& at,
                              const std::function<void()>& goods);

    /// Installs a caravan component onto one of `character_id`'s Stabled caravans (695 ServerInstallStabledVehicleComponent): `goods` removes the component from the backpack and
    /// `StabledVehicleStore::replace_parts` replaces `item.stabled_vehicle_parts` in ONE transaction, preserving stored crates that fit `(width, height)`. Unknown-outcome transactions
    /// resync the inventory cache and re-read the vehicle row once.
    bool install_vehicle_part(aoc::items::PostgresInventoryRepository& inventory, const std::string& character_id, const std::string& vehicle_guid,
                              const std::vector<aoc::net::StabledPart>& parts, uint16_t width, uint16_t height, const std::string& installed_item_id,
                              const std::function<void()>& goods);

    /// The wagon's BIRTH, 118 s after the placement: the vehicle's row from placed to Active at `at` (StabledVehicleStore::activate, one statement), and only after it `vehicles()` holds it
    /// Active when the character is one the server has read the vehicles of this session -- an owner who is not connected has no list, and reads the row at its next login. True when the row
    /// says Active (a birth stored by an earlier try counts); false, nothing changed, when the database refuses: the caller tries again.
    bool activate_vehicle(const std::string& character_id, const std::string& vehicle_guid, const aoc::net::ParkedAt& at);

    /// Where an Active vehicle stands, saved at every settled change of its wagon (StabledVehicleStore::park); `vehicles()` follows where it holds the vehicle. False when no Active row
    /// has that guid or the database refuses.
    bool park_vehicle(const std::string& vehicle_guid, const aoc::net::ParkedAt& at);

    /// A vehicle that stands is taken away for good -- its row, its parts and its crates (StabledVehicleStore::remove) -- and so is its place in `vehicles()`. False when no row went; `refused`, when given, says WHICH
    /// false it is (the reviewer review CR4a of the caravans, finding 4): true when the database REFUSED -- an exception, the row may still be there and the list keeps the vehicle --, left alone when no row had the guid
    /// (it is gone already, and the list lets go of the vehicle).
    bool delete_vehicle(const std::string& vehicle_guid, bool* refused = nullptr);

    /// The TURN-IN of an Active caravan (docs/caravans.md M7.6): the vehicle becomes Stabled at `node`, one compare-and-set on its row (StabledVehicleStore::turn_in) -- the character's own, in state Active, with fewer than `limit`
    /// other caravans kept at the node --, its crates and parts untouched, and only after the commit does `vehicles()` hold it Stabled at the node with its parked place cleared: memory follows the database. For the character
    /// `character_id` whether or not it is connected (an owner who is not has no list, and reads the row at its next login), as `activate_vehicle` is. `rows` runs in the transaction after the update (nothing when empty).
    /// A failure that is a DEFINITE refusal -- the store's own VehicleWriteRefused, any SQLSTATE the server itself raised except the classes that say the connection or the server went away, a std::logic_error -- leaves everything as
    /// it was; anything else is an unknown outcome, healed ONCE, here: the row is read again and the list adopts what the database holds (a vehicle gone from it leaves the list; a database that cannot be read again closes the
    /// character's vehicles gate, `kRestoredVehicles`, until its next login). Never throws for a failure of the transaction.
    aoc::net::CommitOutcome turn_in_vehicle(const std::string& character_id, const std::string& vehicle_guid, uint64_t node, uint32_t limit, const std::function<void(aoc::storage::pg::Session&)>& rows = {});

    /// Restables an offline owner's caravan at its existing home without delivery rewards; shares turn_in_vehicle's commit and recovery handling.
    aoc::net::CommitOutcome restable_vehicle_after_logout(const std::string& character_id, const std::string& vehicle_guid, uint64_t home_node);

    /// The DESTRUCTION of an Active caravan (docs/caravans-kill.md): the vehicle becomes Destroyed (state 5) and its crates leave the database in the same commit, one compare-and-set on its row
    /// (StabledVehicleStore::destroy) -- the character's own caravan, Active at this moment --, and only after the commit does `vehicles()` hold it Destroyed with no place and an empty store: memory follows the database. Keyed by
    /// `character_id` and NOTHING ELSE: no connection, no login gate and no list is asked for, because a wagon's owner may well be offline at the kill (an owner the server holds no list of is destroyed all the same, and
    /// reads the row at its next login) -- modelled on `turn_in_vehicle`, not on `store_vehicle_crates`, whose gate refuses an offline owner. `rows` runs in the transaction after the crates are deleted (nothing when empty).
    /// Never throws for a failure of the transaction. The answer is the `turn_in_vehicle`'s, and a caller that lays the crates on the ground first reads it so:
    ///   - `done`: the row is Destroyed and no crate of it is in any row (also a destroy stored by an earlier try): the crates on the ground are the only copy and stay there;
    ///   - `refused`: the STORE's definite no (VehicleWriteRefused) -- the row is not Active, not a caravan, not the character's --, nothing stored, every crate still in its row, and no try will change it;
    ///   - none of `done`, `healed`, `unresolved` and `refused`: the SERVER rolled the transaction back (a deadlock, 40P01; a full disk, 53100; a statement that failed), nothing stored, every crate still in its row -- and the
    ///     same destruction may commit the next time, so a caller does not take it for the store's no;
    ///   - `healed` and not `done`: the outcome was UNKNOWN and the row was read again, once: it is still not Destroyed and the crates are still in their rows (`why` is the failure), or the row is gone from the database
    ///     (`why` says so: its crates went with it); a retry is allowed in the first case;
    ///   - `unresolved`: UNKNOWN and the database cannot be read again: the row may be Destroyed already; `vehicles_restored` is false until `reread_vehicles` (or the next login) reads them; retrying `destroy_vehicle` is safe,
    ///     since a row that is Destroyed answers `done`.
    aoc::net::CommitOutcome destroy_vehicle(const std::string& character_id, const std::string& vehicle_guid, const std::function<void(aoc::storage::pg::Session&)>& rows = {});

    /// The Caravan Master's reset (docs/caravans.md M7.4 slice 5 part 1, AR_ResetCaravans): the character's vehicles `guids` that are caravans in state Active or WaitingDeploy are DELETED for good --
    /// their rows, and with them their parts and the crates in their stores -- in ONE transaction with `goods`, the inventory change that takes the deploy items of the ones that wait for them
    /// out of the backpack (an EquipmentService call that saves once; empty when there is none to take, the rows are then deleted alone). The rows are the inventory save's companion
    /// (StabledVehicleStore::remove_in_the_world: a compare-and-set on the character, the type and the state, so another character's, a Stabled one or a ship is never reached), so the items and the
    /// rows go together or not at all; only after the commit does `vehicles()` let go of what the database deleted. Returns the vehicles that were deleted, as the list held them; nothing
    /// (and nothing changed) when the vehicles were not read this session, the character is not in the world, or the database refuses -- a stale inventory (AR002) and goods that fail
    /// among the reasons. A transaction that ended in DOUBT (the connection died around the COMMIT: an exception that is not the server's own verdict) is healed once, here: the inventory's cache (when `goods` is given)
    /// and the character's vehicles are read again, and the named vehicles the list holds and the database no longer has are the answer -- as the list held them, and the list lets go of exactly those --; when there are none the
    /// reset did not happen (nothing). The `goods` did not run to their end in a healed answer: a caller that takes a snapshot from them reads the inventory again. A database that cannot be read again holds the character's
    /// vehicles as not read (nothing).
    std::optional<std::vector<aoc::net::StabledVehicle>> reset_vehicles(aoc::items::PostgresInventoryRepository& inventory, const std::string& character_id, const std::vector<std::string>& guids,
                                                                        const std::function<void()>& goods);

    /// Every character's vehicles that stand in the world, for the server's start (StabledVehicleStore::load_world). Throws what the store throws.
    std::vector<aoc::storage::pg::StabledVehicleStore::World> world_vehicles() { return vehicle_store_.load_world(); }

    // ---- the crates in a vehicle's store (docs/caravans-master.md C.7, docs/caravans.md "M7.4 slice 5 part 2") ----

    /// A crate moves between the inventory and a vehicle's store -- a load takes it off the back, an unload puts it on it, `goods` being the EquipmentService call that saves once -- and `next` is the vehicle's store
    /// as it will be: the vehicle's rows are written as the COMPANION of that save (`StabledVehicleStore::write_crates`, `PostgresInventoryRepository::with_companion`), so both commit in ONE transaction and the
    /// registry (item.instances) refuses the instance in the inventory and the vehicle's rows at once, 23505. The pattern of `store_mule_cargo_with_goods`, with two differences. (1) The gate: refused, nothing
    /// changed, before this session's read of the character's vehicles (`kRestoredVehicles`: store rows written over a list that was not read would lose the crates in them), for a character that is not in the world,
    /// for a vehicle that is not one of the character's and for a `next` whose grid is not the vehicle's. (2) It never throws for a failure of the transaction and never leaves memory as it was when the outcome is
    /// unknown: a refusal that leaves no doubt (AR001, AR002, 23505, the server's verdict of a statement, an item that does not fit, a vehicle that is not the character's) changes nothing; an exception that
    /// leaves the outcome open is healed ONCE, here, and the result says so (`CommitOutcome::healed`). `vehicles()` holds `next` only after the commit.
    aoc::net::CommitOutcome store_vehicle_crates_with_goods(aoc::items::PostgresInventoryRepository& inventory, const std::string& character_id, const std::string& vehicle_guid, const aoc::net::CrateStore& next,
                                                            const std::function<void()>& goods);

    /// The same for a move that touches no inventory -- a crate between a warehouse's crate tab and a stabled vehicle's store (Pack Crates): `rows` writes the other side's rows in the transaction
    /// (`WarehouseStore::write_container`) and the vehicle's rows follow, `StabledVehicleStore::save_crates`; one commit, the same gate, the same heal (the vehicle's rows -- there is no inventory to read again; the
    /// caller reads again what else it holds, the warehouse's session).
    aoc::net::CommitOutcome store_vehicle_crates_with_rows(const std::string& character_id, const std::string& vehicle_guid, const aoc::net::CrateStore& next,
                                                           const std::function<void(aoc::storage::pg::Session&)>& rows);

    /// The crate store `vehicles()` holds for the vehicle, nothing when the character holds no such vehicle: what a caller reads after a transaction that ended in doubt to see what memory adopted.
    const aoc::net::CrateStore* vehicle_crates(const std::string& character_id, const std::string& vehicle_guid) const;
    // A direct durable cargo transaction may finish while its owner is offline.
    // Update a cache entry only when one exists; this is not a full-list reload.
    void adopt_vehicle_crates(const std::string& character_id, const std::string& vehicle_guid, const aoc::net::CrateStore& after);
    void mark_vehicle_crates_unread(const std::string& character_id);


    // ---- the bar that is still being dragged ------------------------------

    /// The character's action bar as it stands, the same copy the store was
    /// read into. Empty for a character nobody has restored.
    std::vector<aoc::protocol::emit::ActionbarSlot>& bar(const std::string& character_id) {
        return bars_[character_id];
    }

    /// This character's mayor/citizen node pair (protocol notes,
    /// "The mayor gate"), cached at `restore()` and by every `save_node_roles`
    /// since: the receive-path dispatch (game_server.h) and `!mayor`/`!plot`
    /// (node_commands.inl) read this rather than the database, so a Postgres
    /// hiccup on that path is a stale cache, not an exception on the receive
    /// thread. `{0, 0}` for a character nobody has restored.
    const aoc::storage::pg::NodeRoles& node_roles(const std::string& character_id) const {
        static const aoc::storage::pg::NodeRoles kNone;
        const auto it = node_roles_cache_.find(character_id);
        return it == node_roles_cache_.end() ? kNone : it->second;
    }

    /// The character's reputation with each node it has one with (OwnerInfo NodeToPlayerReputation, protocol notes),
    /// read once at `restore()` and changed only by `adopt_node_reputation` after a grant's transaction committed: the
    /// heartbeat's replication reads this, never the database. Empty for a character nobody has restored.
    using NodeStanding = std::map<int64_t, aoc::world::NodeReputation>;
    const NodeStanding& node_reputation(const std::string& character_id) const {
        static const NodeStanding kNone;
        const auto it = node_reputation_cache_.find(character_id);
        return it == node_reputation_cache_.end() ? kNone : it->second;
    }
    void adopt_node_reputation(const std::string& character_id, int64_t node, const aoc::world::NodeReputation& value) {
        node_reputation_cache_[character_id][node] = value;
    }

    /// Every node's mayor right now, by character id and name
    /// (`NodeRoleStore::mayors()`) -- not cached like `node_roles()` above,
    /// since nothing but NodeLevelService's own load reads this, on the same
    /// retry-on-failure path `load_all()` already takes, so a node's level
    /// and its mayor start together or neither does.
    std::map<int64_t, aoc::world::NodeMayor> mayors() { return node_roles_.mayors(); }
    /// CitizenshipService's become and dues: the node row stored in the SAME transaction as the goods it goes with
    /// (the vouchers taken), so a citizen is never made without paying and never pays without becoming one. This is
    /// the companion of an inventory save (`PostgresInventoryRepository::with_companion`): after the inventory rows,
    /// in that transaction, it takes the next join_order of `join_node` from the node's counter (0: none, for dues;
    /// the counter row stays locked until the commit, so two joins of one node get two numbers and a failed join
    /// gives its number back), hands it to `build` -- which returns the row to store -- and stores the row into
    /// `stored`. Both commit or neither: a stale inventory (AR002), vouchers not held or a row the database refuses
    /// throw and nothing was stored. The cache takes the row only afterwards, `adopt_node_roles`.
    /// ponytail: `build` may read through another pooled connection (the account's levels, the citizens before); a
    /// join holds one connection and asks for a second, which the pool has because joins run one at a time under
    /// client_mu_.
    std::function<void(aoc::storage::pg::Session&)> node_roles_companion(
            const std::string& character_id, int64_t join_node,
            const std::function<aoc::storage::pg::NodeRoles(int64_t join_order)>& build,
            aoc::storage::pg::NodeRoles& stored) {
        return [&, character_id, join_node, build](aoc::storage::pg::Session& session) {
            const int64_t order = join_node ? aoc::storage::pg::NodeRoleStore::next_join_order(session, join_node) : 0;
            stored = build(order);
            // A join (a node given) may only take a character that is a citizen and a mayor of nothing in the
            // database, whatever the cache believes: one settlement at a time, enforced by the upsert itself.
            aoc::storage::pg::NodeRoleStore::save(session, character_id, stored, join_node != 0);
        };
    }

    // ---- the recipe book (restore_known_recipes below reads it at login) ----

    const std::vector<uint64_t>& known_recipes(const std::string& character_id) const {
        static const std::vector<uint64_t> kNone;
        const auto it = known_recipes_.find(character_id);
        return it == known_recipes_.end() ? kNone : it->second;
    }
    bool known_recipes_restored(const std::string& character_id) const {
        return was_restored(character_id, kRestoredRecipes);
    }
    /// The row of a recipe learned, as the companion of the transaction that takes the recipe item
    /// (`GameServer::take_story_items`'s `also`): the item leaves the bags and the recipe enters the book in ONE commit.
    /// A row already there (the cache did not know it: another session of the character) throws
    /// `kRecipeAlreadyStored`, so the whole transaction rolls back and the item is kept; the caller adopts the recipe.
    static constexpr const char* kRecipeAlreadyStored = "the recipe is already in the stored book";
    static std::function<void(aoc::storage::pg::Session&)> known_recipe_companion(const std::string& character_id,
                                                                                  uint64_t recipe) {
        return [character_id, recipe](aoc::storage::pg::Session& session) {
            if (!aoc::storage::pg::KnownRecipeStore::write(session, character_id, recipe))
                throw std::runtime_error(kRecipeAlreadyStored);
        };
    }
    /// The copy takes a recipe that has committed.
    void adopt_known_recipe(const std::string& character_id, uint64_t recipe) {
        auto& book = known_recipes_[character_id];
        if (std::find(book.begin(), book.end(), recipe) == book.end()) book.push_back(recipe);
    }

    // ---- the certifications (restore_certifications below reads them at login) ----

    /// Whether the character's certifications were loaded from the database this session.
    bool certifications_restored(const std::string& character_id) const {
        return was_restored(character_id, kRestoredCertifications);
    }

    /// Retries loading certifications if the initial login restore failed transiently (#1973).
    void retry_restore_certifications(const std::string& character_id) {
        if (!certifications_restored(character_id)) restore_certifications(character_id);
    }

    /// The certification guid the character holds in the profession above the starting tier, 0 when it holds none (Novice,
    /// or the rows were not read this session).
    uint64_t certification(const std::string& character_id, uint64_t leveling_type) const {
        const auto book = certifications_.find(character_id);
        if (book == certifications_.end()) return 0;
        const auto it = book->second.find(leveling_type);
        return it == book->second.end() ? 0 : it->second;
    }
    /// The database first, the cache only once the write succeeded (like `save_node_roles`): `certification` is the guid
    /// held from now on; the starting tier (`starting`, or 0) has no row and deletes it. False, nothing changed, when the rows were not read
    /// this session or the database refused.
    bool save_certification(const std::string& character_id, uint64_t leveling_type, uint64_t certification,
                            uint64_t starting) {
        if (!was_restored(character_id, kRestoredCertifications)) return false;
        const bool row = aoc::storage::pg::CertificationStore::stores_row(certification, starting);
        try {
            if (row) certification_store_.set(character_id, leveling_type, certification);
            else certification_store_.clear(character_id, leveling_type);
        } catch (const std::exception& failure) {
            spdlog::warn("[Certification] Cannot store the certification of {}: {}", character_id, failure.what());
            return false;
        }
        if (row) certifications_[character_id][leveling_type] = certification;
        else certifications_[character_id].erase(leveling_type);
        return true;
    }

    /// The cache takes a row that has committed (a join, dues, renounce, `!mayor`); a changed citizen node tells
    /// `on_citizens_changed`'s listener, for both the node left and the node joined, and then `on_citizen_moved`'s, for
    /// the character and the node it is a citizen of now (0: none).
    void adopt_node_roles(const std::string& character_id, const aoc::storage::pg::NodeRoles& roles) {
        const auto before = node_roles(character_id).citizen;
        node_roles_cache_[character_id] = roles;
        if (before == roles.citizen) return;
        if (citizens_changed_) {
            if (before) citizens_changed_(before);
            if (roles.citizen) citizens_changed_(roles.citizen);
        }
        if (citizen_moved_) citizen_moved_(character_id, roles.citizen);
    }
    /// Who hears of a node whose citizen count a committed row moved (NodeLevelService::citizens_changed).
    void on_citizens_changed(std::function<void(int64_t node)> listener) { citizens_changed_ = std::move(listener); }
    /// Who hears of a character whose committed row moved its citizen node (MayorElections::citizenship_changed: a
    /// candidacy or a ballot goes with the citizenship).
    void on_citizen_moved(std::function<void(const std::string& character_id, int64_t citizen)> listener) {
        citizen_moved_ = std::move(listener);
    }
    /// Every node's citizen count, and one node's -- for NodeLevelService's cache (protocol notes, idx 29).
    std::map<int64_t, uint32_t> citizen_counts() { return node_roles_.citizen_counts(); }
    uint32_t citizen_count(int64_t node) { return node_roles_.citizen_count(node); }
    /// The citizen node of a stored character (0: none), read from the database -- a character that may not be restored.
    int64_t stored_citizen_node(const std::string& character_id) { return node_roles_.load(character_id).citizen; }
    /// The whole stored row (all zeros: none), read from the database and not cached -- for a character being deleted.
    aoc::storage::pg::NodeRoles stored_node_roles(const std::string& character_id) { return node_roles_.load(character_id); }
    int32_t citizens_before(int64_t node, int64_t join_order) { return node_roles_.citizens_before(node, join_order); }

    // ---- what a caller must check before trusting a store's data ----------

    /// Not just "is it safe to save this store" (the `save_*` guards
    /// above already refuse that themselves) but "is it safe to compute
    /// something *from* this store's data and save a different one with the
    /// result". `reconcile_weapon_skills` and `apply_automatic_bar_changes`
    /// (game_server.h) both do that: a level worked out from a leveling type
    /// this session never read is level 1, and reconciling against it takes
    /// back ranks the character actually holds; a bar rebuilt from an empty
    /// in-memory skill build looks like every automatic rank is missing.
    /// Either one then saves a store whose own restore succeeded, over data
    /// the failed store's absence corrupted (docs/persistence.md).
    bool leveling_restored(const std::string& character_id) const { return was_restored(character_id, kRestoredLeveling); }
    bool skills_restored(const std::string& character_id) const { return was_restored(character_id, kRestoredSkills); }
    /// Whether the character's stored bar was read this session. Before then `bar` is empty whatever the player holds, and a button placed by what the bar lacks would go over a real slot
    /// (`GameServer::drop_crate_button`).
    bool actionbar_restored(const std::string& character_id) const { return was_restored(character_id, kRestoredActionbar); }

private:
    aoc::net::CommitOutcome store_stabled_vehicle(const std::string& character_id, const std::string& vehicle_guid, uint64_t node,
                                                 const char* operation, const std::function<void()>& write);
    /// Every store call has the same shape: try it, and if the database is
    /// not there, say so and carry on. A character that cannot be saved is
    /// worth a line in the log; it is not worth taking the world down for,
    /// and it was written out seven times before this.
    template <class Body>
    void guard(const char* what, const std::string& character_id, Body&& body) {
        try {
            body();
        } catch (const std::exception& failure) {
            spdlog::warn("{} {}: {}", what, character_id, failure.what());
        }
    }

    /// What every `save_*` above says when its store was never restored this
    /// session. A `TestPlayer` bot (net/test_player.h) never restores any of
    /// the five -- it has no row to restore from -- so `!grant`/`!skill` on
    /// one hits this every time; that is expected there, not a warning
    /// (`characters_.persistent`, net/world_state/world_state.h).
    void never_restored(const char* what, const std::string& character_id, const char* why) {
        const auto level = characters_.persistent(character_id) ? spdlog::level::warn : spdlog::level::debug;
        spdlog::log(level, "{} {} was never restored this session; {}", what, character_id, why);
    }

    /// What `store_trade` finds when it reads a trade of unknown outcome again. Landed: a persistent side's inventory is
    /// as the trade would have left it or, when no inventory decides, every Copper that moved is. DidNotLand: an
    /// inventory is still as it was staged or, when no inventory decides, every Copper that moved is at its purse.
    /// Undecided: anything else (an inventory as the trade made it beside another as it was, a purse that is neither,
    /// a read that fails, some of each).
    enum class TradeReread { Landed, DidNotLand, Undecided };
    /// The reading itself, once. The inventories are read first (their caches are read again on the way, the cache's own
    /// resync, as AR002 makes it) and decide alone when one is as the trade made it or as it was; a wallet is only read,
    /// and compared with the purse in memory only when no inventory decides, so that nothing in memory moves here but
    /// those caches. When it Landed, `balance[i]` holds the stored Copper of each side `i` whose Copper moved, for the
    /// caller to adopt, or none when that wallet could not be read.
    TradeReread reread_trade(aoc::items::PostgresInventoryRepository& inventory,
                             const std::vector<const TradeSide*>& stored_sides, std::vector<std::optional<int64_t>>& balance);

    // One bit per store this class saves whole. `guard` swallows a failed
    // read and only logs it, so a dropped connection between `login` and
    // `restore` used to leave a store empty with nothing to tell the
    // difference from a character that genuinely has nothing stored. The
    // next save of that store (`reconcile_automatic_skills`, an actionbar
    // drag, a weapon-kill's leveling upsert, a preference toggle) then wrote
    // the empty in-memory copy over whatever the database still held,
    // deleting it for good (docs/persistence.md). A store's bit is set only
    // once its own restore has finished without throwing, so a save that
    // runs before that refuses instead of overwriting.
    enum : unsigned {
        kRestoredLeveling = 1u << 0,
        kRestoredSkills = 1u << 1,
        kRestoredPreferences = 1u << 2,
        kRestoredActionbar = 1u << 3,
        kRestoredAttunements = 1u << 4,
        kRestoredWallet = 1u << 5,
        kRestoredMuleCargo = 1u << 6,
        kRestoredVehicles = 1u << 7,
        kRestoredRecipes = 1u << 8,
        kRestoredCertifications = 1u << 9,
    };

    bool was_restored(const std::string& character_id, unsigned store) const {
        const auto it = restored_.find(character_id);
        return it != restored_.end() && (it->second & store) != 0;
    }

    void restore_preferences(const std::string& character_id);

    /// The customization the client sent at creation, so the appearance
    /// component can replicate it back with the visibility flags applied
    /// (docs/character-customization-wire.md).
    void restore_customization(const std::string& character_id);

    void restore_actionbar(const std::string& character_id);

    /// What a character earned on every clock but adventuring: a weapon
    /// level survives a restart the way the character level does.
    void restore_leveling(const std::string& character_id);

    /// The Embersprings the character was attuned to when it left, so a
    /// relog is offered the same shrines when it dies and its client is told
    /// the same WorldAttunements (docs/embersprings.md).
    void restore_attunements(const std::string& character_id);

    /// The Emberspring the character last set home, so a relog offers it in
    /// 147's HomeRespawn and tells the client the same HomeAttunement.
    void restore_home_attunement(const std::string& character_id);

    /// The coin the character had when it left (character_currencies,
    /// migration 16; 46 moved the rows of 40's character_wallet there), so a
    /// relog finds the same purse and its client is told the same Currencies.
    void restore_wallet(const std::string& character_id) {
        guard("[Trade] Cannot read the wallet of", character_id, [&] {
            const auto wallet = wallets_.load(character_id);
            for (const auto& [currency, amount] : wallet) {
                if (aoc::protocol::emit::WalletCodec::is_non_base_money_currency(currency)) continue;
                characters_.set_currency(character_id, currency, amount);
            }
            if (!wallet.empty())
                spdlog::info("[Trade] {} carries {} copper", character_id,
                             wallet.contains(kCopper) ? wallet.at(kCopper) : 0);
            restored_[character_id] |= kRestoredWallet;
        });
    }
    static constexpr uint64_t kCopper = 0x5429e4107d6e0000ULL;  // CurrencyDef Copper

    /// What the character's crate mules carried when it left (migration 41),
    /// so a summon after a relog brings the same crates back.
    void restore_mule_cargo(const std::string& character_id) {
        guard("[Trade] Cannot read the mule cargo of", character_id, [&] {
            auto hold = mule_cargo_store_.load(character_id);
            size_t crates = 0;
            for (const auto& [mule, cargo] : hold) crates += cargo.loaded();
            if (crates)
                spdlog::info("[Trade] {} has {} crate{} in the saddle bags of {} mule{}", character_id, crates,
                             crates == 1 ? "" : "s", hold.size(), hold.size() == 1 ? "" : "s");
            mule_cargo_[character_id] = std::move(hold);
            restored_[character_id] |= kRestoredMuleCargo;
        });
    }

    /// The recipes the character learned from recipe items (player.known_recipes, migration 77), in the order it learned
    /// them: the copy PlayerKnownRecipeIds is sent from and a Learnable recipe's craft is gated by, so no craft reads the
    /// database. Dropped first: a read that fails leaves no list and no bit.
    void restore_known_recipes(const std::string& character_id) {
        known_recipes_.erase(character_id);
        guard("[Recipes] Cannot read the recipe book of", character_id, [&] {
            known_recipes_[character_id] = known_recipe_store_.load(character_id);
            restored_[character_id] |= kRestoredRecipes;
        });
    }

    /// The tiers above Novice the character holds (player.character_certifications, migration 85): the copy every
    /// certification check and the field-5 send read, so none reads the database. Only overwrites cached certifications
    /// on a successful load so a transient DB failure does not wipe an already-loaded map (#1973).
    void restore_certifications(const std::string& character_id) {
        guard("[Certification] Cannot read the certifications of", character_id, [&] {
            auto loaded = certification_store_.load(character_id);
            certifications_[character_id] = std::move(loaded);
            restored_[character_id] |= kRestoredCertifications;
        });
    }

    /// What the Caravan Master sold the character (migration 49), so a relog finds its caravans where they were stabled. The copy is dropped first: a read that
    /// fails leaves no list at all, and no bit, rather than the list of an earlier session.
    void restore_vehicles(const std::string& character_id);

    /// The vehicle `vehicle_guid` of the character's list, nothing when the character holds no such vehicle.
    aoc::net::StabledVehicle* find_vehicle(const std::string& character_id, const std::string& vehicle_guid);

    /// The two things a transaction of the vehicles that ended in DOUBT (an exception `nothing_committed` -- the .cpp's one classifier -- does not call a rollback) does to memory once it has read the database
    /// again: it lets go of a vehicle the database no longer holds, and, when the database cannot be read again either, it holds the character's vehicles as not read this session -- no list, no `kRestoredVehicles`,
    /// so every later write is refused -- until the next login's restore reads them again.
    void let_go_of_vehicle(const std::string& character_id, const std::string& vehicle_guid);
    void hold_vehicles_as_not_read(const std::string& character_id);

    /// The one body of the two crate transactions: the gate, `run` (the transaction), memory adopting `next` after the commit and, for a failure that leaves the outcome open, the heal -- `inventory`, when the
    /// transaction held an inventory save, is the repository whose cache is read again.
    aoc::net::CommitOutcome store_vehicle_crates(const std::string& character_id, const std::string& vehicle_guid, const aoc::net::CrateStore& next, const std::function<void()>& run,
                                                 aoc::items::PostgresInventoryRepository* inventory);

    /// The mayor/citizen pair `!mayor` last stored, cached like the bar
    /// above rather than kept in the world state: nothing else about a
    /// character needs it, and a receive-path RPC (game_server.h) or a chat
    /// command (node_commands.inl) needs it without a database round trip.
    void restore_node_roles(const std::string& character_id);

    /// The character's rows of node.character_reputation (migration 36), cached like the node roles.
    void restore_node_reputation(const std::string& character_id);

    void restore_skills(const std::string& character_id);

    aoc::storage::pg::Database& database_;
    aoc::net::world_state::WorldState& characters_;
    aoc::storage::pg::CharacterStore& repository_;
    aoc::storage::pg::SkillStore skills_;
    aoc::storage::pg::LevelingStore leveling_;
    aoc::storage::pg::PreferenceStore preferences_;
    aoc::storage::pg::ActionbarStore actionbars_;
    aoc::storage::pg::AttunementStore attunements_;
    aoc::storage::pg::HomeAttunementStore home_;
    aoc::storage::pg::WalletStore wallets_;
    aoc::storage::pg::MuleCargoStore mule_cargo_store_;
    aoc::storage::pg::StabledVehicleStore vehicle_store_;
    aoc::storage::pg::NodeRoleStore node_roles_;
    aoc::storage::pg::NodeReputationStore node_reputation_store_;
    aoc::storage::pg::KnownRecipeStore known_recipe_store_;
    std::map<std::string, std::vector<uint64_t>> known_recipes_;
    aoc::storage::pg::CertificationStore certification_store_;
    std::map<std::string, std::map<uint64_t, uint64_t>> certifications_;
    std::map<std::string, unsigned> restored_;
    std::map<std::string, std::vector<aoc::protocol::emit::ActionbarSlot>> bars_;
    std::map<std::string, aoc::items::MuleCargoHold> mule_cargo_;
    std::map<std::string, std::vector<aoc::net::StabledVehicle>> vehicles_;
    std::map<std::string, aoc::storage::pg::NodeRoles> node_roles_cache_;
    std::map<std::string, NodeStanding> node_reputation_cache_;
    std::function<void(int64_t)> citizens_changed_;
    std::function<void(const std::string&, int64_t)> citizen_moved_;
};

}  // namespace aoc::net
