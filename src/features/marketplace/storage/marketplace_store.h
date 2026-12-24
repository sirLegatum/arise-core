#pragma once
// The settlement player marketplace's rows (node.marketplace_storefronts, node.marketplace_listings and economy.marketplace_sales,
// migration 110; docs/marketplace.md "Storage", docs/persistence.md). Retail's market outlives sessions -- a backend service,
// listings that live 3 days, headers older than any listing, storefronts of players who are offline (INFERRED, strongly) -- so this
// one is stored.
//
// A listing holds its item in escrow: the instance's row is the listing's, under item.track_instances, so an escrowed item is in
// exactly one place -- never in a bag and a listing at once (23505 at COMMIT). Item columns are the inventory's own
// (add_json_item's fields, read back by read_item).
//
// Every write that moves an item or money runs in the transaction of one inventory save (run_marketplace_write):
// the static calls take the caller's open transaction. A purchase's take is guarded by the statement that makes it
// (`update ... where status = 0 and quantity >= n and expires_at > now`): two buyers of one listing can never pass its quantity,
// and the one that finds no row is refused with MarketplaceRefused (Gone), the transaction rolled back whole.
//
// Every write that changes what a node's headers or listings show bumps node.marketplace_header_versions (migration 132) in its own
// transaction; no row means version 1.
//
// Times are Unix seconds (double precision); the codec states them on the client's clock at send (GameClock::to_client).
//
// The store names no table (migration 163): it reads and writes through node.marketplace_* and economy.marketplace_sale_insert, each in the
// caller's session (and so its transaction); a new listing's item travels in item.replace_inventory's jsonb shape (add_json_item).
#include "items/inventory.h"
#include "storage/postgres/connection.h"

#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace aoc::storage::pg {

/// A marketplace write the database refused, and why. Thrown inside the caller's transaction, which then rolls back whole.
class MarketplaceRefused : public DatabaseError {
public:
    enum class Reason {
        Gone,     // the listing is no longer there as the request named it (sold out, removed, expired, another node, another seller)
    };
    MarketplaceRefused(Reason reason, const std::string& what) : DatabaseError(what), reason_(reason) {}
    Reason reason() const { return reason_; }

private:
    Reason reason_;
};

/// One listing (node.marketplace_listings).
struct MarketplaceListingRow {
    std::string id;           // MarketplaceItemGuid, 32 lowercase hex digits
    int64_t node = 0;
    std::string seller;       // the seller's character id
    std::string seller_name;  // player.characters.name, read with the row
    aoc::items::ItemInstance item;  // the escrowed instance; its quantity is what is left to sell
    std::string item_name;    // ItemName as the 181 told it
    uint64_t price = 0;       // copper per unit
    double issued_at = 0;     // unix seconds
    double expires_at = 0;
    uint8_t status = 0;       // EMarketplaceItemStatus: 0 LISTED, 3 EXPIRED
    bool operator==(const MarketplaceListingRow&) const = default;
};

/// One storefront (node.marketplace_storefronts): a character's at one node.
struct MarketplaceStorefrontRow {
    int64_t node = 0;
    std::string character;
    std::string name;  // player.characters.name, read with the row
    std::string description;
    double issued_at = 0;
    bool operator==(const MarketplaceStorefrontRow&) const = default;
};

/// One sale (economy.marketplace_sales): what retail's "Marketplace item sold at <node>" mail says, and whether it was paid.
struct MarketplaceSaleRow {
    std::string listing;
    int64_t node = 0;
    std::string seller, buyer;
    uint64_t item = 0;
    std::string item_name;
    int32_t quantity = 0;
    uint64_t price = 0;  // per unit
    uint64_t tax = 0;
    double sold_at = 0;
    bool paid = false;   // paid at the sale: paid_at = sold_at, paid_by `paid_by`
    uint8_t paid_by = 1; // 1 the purse (AOC_MARKETPLACE_PROCEEDS=wallet), 2 the sold mail stored with it (=mail)
};

/// A listing the dev command expired (MarketplaceStore::expire_now), and the expiry time the store now holds for it.
struct MarketplaceExpiredRow {
    std::string id;
    double expires_at = 0;  // unix seconds
    bool operator==(const MarketplaceExpiredRow&) const = default;
};

class MarketplaceStore {
public:
    explicit MarketplaceStore(Database& database) : database_(database) {}

    /// One listing as the store holds it now (with its seller's name); nullopt when it is not there. Throws.
    std::optional<MarketplaceListingRow> listing(const std::string& id);
    /// One node's header version and storefronts in ONE statement (one snapshot): the storefronts with a LISTED, unexpired listing at
    /// `now`, and `requester`'s own. The version is 1 for a node nothing has written (no row in node.marketplace_header_versions);
    /// every insert, row delete, expiry and description change adds one, a partial take adds none. Oldest issue first. Throws.
    struct Headers {
        int64_t version = 1;
        std::vector<MarketplaceStorefrontRow> storefronts;
    };
    Headers headers(int64_t node, const std::string& requester, double now);
    /// `seller`'s listings at `node`, LISTED and EXPIRED, by issue. Throws.
    std::vector<MarketplaceListingRow> listings(int64_t node, const std::string& seller);
    /// The LISTED, unexpired listings at `node` at `now` (what a search reads), by issue. Throws.
    std::vector<MarketplaceListingRow> live(int64_t node, double now);
    /// Up to `limit` listings (LISTED or EXPIRED) whose time is up at `now`, oldest first (what the return sweep takes). Throws.
    std::vector<MarketplaceListingRow> due(double now, size_t limit);
    /// How many listings `seller` holds at `node`, of any status (the cap counts them all). Throws.
    int64_t count(int64_t node, const std::string& seller);
    /// LISTED listings whose time is up become EXPIRED; their ids come back, and each node they were at gets one version bump in
    /// the same transaction. Rows another transaction holds are skipped (FOR UPDATE SKIP LOCKED), so two sweeps return each id
    /// once between them. Throws.
    std::vector<std::string> expire(double now);
    /// The dev command's: `character`'s LISTED listings at `node` expire now; each id with the expiry time it now has (memory takes
    /// both, so the seller's 226 states EXPIRED with the time the store holds). Throws.
    std::vector<MarketplaceExpiredRow> expire_now(const std::string& character, int64_t node, double now);

    // ---- on the caller's transaction ----
    /// The new listing. Throws (23505: the instance or the id is held elsewhere).
    static void insert_listing(Session& session, const MarketplaceListingRow& listing);
    /// The storefront of `character` at `node`, unless it exists. Returns whether it was made.
    static bool ensure_storefront(Session& session, int64_t node, const std::string& character, const std::string& description,
                                  double issued_at);
    /// A purchase's take: `quantity` off a LISTED, unexpired listing at `node`, the row deleted when nothing is left. Returns what
    /// is left. Throws MarketplaceRefused(Gone) when the row is not there as named or holds less.
    static int32_t take(Session& session, const std::string& listing, int64_t node, int32_t quantity, double now);
    /// A removal: the seller's own listing at `node`, LISTED or EXPIRED, holding exactly `quantity`, deleted. Throws
    /// MarketplaceRefused(Gone) when it is not (a buyer took part of it meanwhile: its row holds less).
    static void remove(Session& session, const std::string& listing, int64_t node, const std::string& seller, int32_t quantity);
    /// A storefront's description, an upsert on (node, character): the text of the storefront that is there is replaced, and one that is
    /// not there is made with `issued_at` (a seller with nothing listed may describe). Bumps the node's header version either way.
    static void set_description(Session& session, int64_t node, const std::string& character, const std::string& description,
                                double issued_at);
    /// The sale row; returns its id (what the sold mail names, player.mail.marketplace_sale).
    static int64_t insert_sale(Session& session, const MarketplaceSaleRow& sale);
    /// An expired listing's return (AOC_MARKETPLACE_EXPIRED=mail): the listing, LISTED or EXPIRED and past its time at `now`,
    /// deleted and returned as it was (with its seller's name), so its item goes into the return mail under the same instance id
    /// in the same transaction. Throws MarketplaceRefused(Gone) when it is not there so (bought out, cancelled, not yet due).
    static MarketplaceListingRow take_expired(Session& session, const std::string& listing, double now);
    /// The nodes that hold a LISTED or EXPIRED listing, and how many each, by node (migration 200: what the close-out of a node's marketplace walks). Throws.
    static std::vector<std::pair<int64_t, int32_t>> listing_nodes(Session& session);
    /// Every LISTED and EXPIRED listing at `node`, by issue (`listings` is one seller's, `live` the LISTED ones). Throws.
    static std::vector<MarketplaceListingRow> listings_at(Session& session, int64_t node);
    /// A closed node's listing taken back (migration 200): the listing at `node`, LISTED or EXPIRED whatever its time, deleted and returned as it was (with its seller's
    /// name), the node's header version bumped once, so its item can go into the closing mail under the same instance id in the same transaction. Throws
    /// MarketplaceRefused(Gone), as take_expired does, when it is not there so (sold out, removed, returned, or at another node): the caller's transaction rolls back.
    static MarketplaceListingRow take_closed(Session& session, const std::string& listing, int64_t node);

private:
    Database& database_;
};

}  // namespace aoc::storage::pg
