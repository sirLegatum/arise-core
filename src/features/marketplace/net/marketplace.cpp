#include "features/marketplace/net/marketplace.h"

#include "features/marketplace/data/marketplace_pricing.h"
#include "protocol/emit/character_guid_codec.h"
#include "protocol/emit/guid_hex.h"
#include "world/game_clock.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstddef>
#include <exception>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace aoc::net {

namespace emit = aoc::protocol::emit;
using emit::MarketplaceCodec;
using emit::MarketplaceItemStatus;
using aoc::storage::pg::MarketplaceListingRow;

namespace {

constexpr uint8_t kListed = static_cast<uint8_t>(MarketplaceItemStatus::Listed);
constexpr uint8_t kExpired = static_cast<uint8_t>(MarketplaceItemStatus::Expired);

std::string hex(const MarketplaceGuid& guid) {
    const auto text = emit::GuidHex::format(guid);
    return text.empty() ? std::string("0") : text;
}

/// A 32-hex id (a character's, an instance's, a listing's) as the FGuid the wire carries; the zero guid for one that is not.
MarketplaceGuid words_of(const std::string& id) { return emit::CharacterGuidCodec::parse(id).value_or(MarketplaceGuid{}); }

std::string lower(std::string text) {
    for (auto& c : text) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return text;
}

// Due when the interval has passed since the stamp, or the wall clock stepped back behind it (a negative difference).
bool due(double now, const std::optional<double>& served_at, double interval) {
    return !served_at || now < *served_at || now - *served_at >= interval;
}

/// What a search job hands back: the listings whose name matched (the worker filters by name), and the storefronts holding a live one.
struct SearchRead {
    std::vector<MarketplaceListingRow> matches;
    aoc::storage::pg::MarketplaceStore::Headers storefronts;
};

/// A write's prefetch also reads the character's bags when the inventory cache holds none (IMarketplaceSink::bags_cached): the plan is made
/// from the cache, never from the database, so a miss is filled here, on the worker, and not by a load on the game thread.
struct BagsRead {
    bool asked = false;
    std::optional<aoc::items::InventorySnapshot> bags;
};

}  // namespace

Marketplace::Marketplace(IMarketplaceSink& sink, aoc::storage::pg::IMarketplaceReads& reads, MarketplaceSettings settings, ClockFn clock)
    : sink_(sink), reads_(reads), settings_(settings), clock_(clock ? std::move(clock) : ClockFn([] { return Clock::now(); })) {}

void Marketplace::start_reads() {
    purchases_stopped_ = false;
    if (!settings_.return_closed) say_closing_off();
    worker_.start();
}

void Marketplace::stop_reads() {
    purchases_stopped_ = true;
    worker_.stop();
    // What was queued took its refused path and what was running has finished: their continuations run now (the server is no longer
    // ticking), each answering as a failed request does and storing nothing more.
    worker_.drain();
    auto pending = std::move(purchases_);
    purchases_.clear();
    for (const auto& purchase : pending) {
        try {
            if (connected(purchase.ticket))
                refuse_purchase(purchase.ticket.client_key, purchase.request, MarketplaceResponse::ServiceMaintenance, "the market is stopping");
        } catch (const std::exception& failure) {
            spdlog::warn("[Marketplace] A pending purchase's stop reply failed: {}", failure.what());
        }
    }
}

std::optional<MarketplaceGuid> Marketplace::market_of(uint64_t actor) const {
    const auto it = by_actor_.find(actor);
    if (it == by_actor_.end()) return std::nullopt;
    return it->second;
}

int64_t Marketplace::last_node(const std::string& client_key) const {
    const auto it = markets_.find(last_guid(client_key));
    return it == markets_.end() ? 0 : it->second.node;
}

MarketplaceGuid Marketplace::last_guid(const std::string& client_key) const {
    const auto last = last_opened_.find(client_key);
    return last == last_opened_.end() ? MarketplaceGuid{} : last->second;
}

const Marketplace::Market* Marketplace::resolve(const std::string& client_key, const MarketplaceGuid& guid) const {
    // G2 (protocol-ref): the request's guid must equal the connection's last-opened one; the zero guid, another node's and
    // one never minted are not it.
    const auto last = last_opened_.find(client_key);
    if (last == last_opened_.end() || last->second != guid) return nullptr;
    const auto it = markets_.find(guid);
    return it == markets_.end() ? nullptr : &it->second;
}

bool Marketplace::send(const std::string& client_key, uint32_t field, const emit::BunchWriter& parameters, const char* what) {
    if (sink_.send_controller_rpc(client_key, field, parameters)) return true;
    spdlog::warn("[Marketplace] The {} ({}) to {} could not be sent", what, field, sink_.player_name(client_key));
    return false;
}

uint8_t Marketplace::rarity_of(const MarketplaceListing& listing) const {
    const uint32_t quality = listing.item.creation ? listing.item.creation->quality : 0;
    const auto key = std::make_pair(listing.item.variant.item_id, quality);
    if (const auto it = rarities_.find(key); it != rarities_.end()) return it->second;
    const auto facts = sink_.item_facts(listing.item.variant.item_id, quality);
    return rarities_[key] = facts.rarity;
}

emit::MarketplaceItemDataWire Marketplace::item_data(const MarketplaceListing& listing) const {
    emit::MarketplaceItemDataWire out;
    out.node = listing.node;
    out.seller = words_of(listing.seller);
    out.seller_name = listing.seller_name;
    out.listing = words_of(listing.id);
    emit::PlainItemWireState item;
    item.instance = listing.item;
    item.quantity = listing.item.quantity;
    if (listing.item.creation) {
        item.quality = listing.item.creation->quality;
        item.durability = listing.item.creation->durability;
        item.creation_time = listing.item.creation->creation_time;
    }
    item.enchantment = listing.item.enchantment;
    for (const auto& [type, content] : listing.item.custom_data)
        if (aoc::items::is_wire_custom_data(type)) item.custom_data.push_back({type, content});
    // Every listed item is written with SyncTime 0, its NodeGuidPurchasedFrom, LockExpiration 0 (SEEN 157 of 157).
    out.item = std::move(item);
    out.item_name = listing.item_name;
    out.price = listing.price;
    out.issued = listing.issued_at;
    out.expires = listing.expires_at;
    out.status = static_cast<MarketplaceItemStatus>(listing.status);
    return out;
}

emit::MarketplaceHeaderWire Marketplace::header(const MarketplaceStorefront& front) const {
    emit::MarketplaceHeaderWire out;
    out.node = front.node;
    out.player = words_of(front.character);
    out.name = front.name;
    out.description = front.description;
    out.issued = front.issued_at;
    out.city = false;  // bIsCityNodeHeader: 0 in 3 of 3 captured headers; its meaning is UNKNOWN
    return out;
}

// ------------------------------------------------------------------------------------------------------------- the window --

void Marketplace::open(const std::string& client_key, const std::string& character, int64_t node, uint64_t actor) {
    if (const auto refusal = sink_.corrupted_refusal(client_key)) {
        sink_.send_callout(client_key, *refusal);
        spdlog::info("[Marketplace] {} refused market open at {}: Corrupted", sink_.player_name(client_key), sink_.node_name(node));
        return;
    }
    auto& guid = by_actor_[actor];
    if (guid == MarketplaceGuid{}) {
        do guid = sink_.new_guid();
        while (guid == MarketplaceGuid{} || markets_.contains(guid));
        markets_[guid] = Market{guid, node, actor};
    }
    markets_[guid].node = node;  // a Manager actor stands for one node; kept current all the same
    last_opened_[client_key] = guid;
    opened_[client_key] = ++open_counter_;  // a read still out for this connection was asked under the number it had before
    joined_.try_emplace(client_key, open_counter_);  // a write keeps its ticket through this: only forget() ends the connection's number
    std::optional<emit::NodeTaxDetails> taxes;
    if (settings_.open_tax) {
        auto rows = sink_.tax_rows(node);
        // The window shows the rate this buyer is charged (the citizen modifier, as a vendor's window does): the row the client's walk
        // finds is scaled for this connection.
        const float modifier = sink_.tax_modifier(character, node);
        if (const auto found = aoc::marketplace::window_tax_row(rows))
            for (auto& row : rows)
                if (row.tag == found->tag) row.tax_percent *= modifier;
        if (!rows.empty()) taxes = emit::NodeTaxDetails{node, std::move(rows)};
    }
    if (!send(client_key, MarketplaceCodec::kOpenField, MarketplaceCodec::open_parameters(guid, taxes), "ClientOpenMarketplaceUI"))
        return;
    std::string tax = "no tax table";
    if (taxes)
        if (const auto row = aoc::marketplace::window_tax_row(taxes->entries))
            tax = fmt::format("sales tax {:.1f}% (row {})", row->tax_percent * 100.0, row->tag);
    spdlog::info("[Marketplace] {} opens the market of {} ({:#x}), guid {}, {}", sink_.player_name(client_key), sink_.node_name(node),
                 static_cast<uint64_t>(node), hex(guid), tax);
    send_headers(client_key, character, node);
}

Marketplace::Ticket Marketplace::ticket_for(const std::string& client_key) const {
    const auto it = opened_.find(client_key);
    const auto joined = joined_.find(client_key);
    return Ticket{client_key, it == opened_.end() ? 0 : it->second, joined == joined_.end() ? 0 : joined->second};
}

bool Marketplace::connected(const Ticket& ticket) const {
    const auto it = joined_.find(ticket.client_key);
    if (it != joined_.end() && it->second == ticket.joined) return true;
    spdlog::info("[Marketplace] {}: a write's answer dropped, the connection left or relogged since it was asked", ticket.client_key);
    return false;
}

bool Marketplace::standing(const Ticket& ticket) const {
    const auto it = opened_.find(ticket.client_key);
    if (it != opened_.end() && it->second == ticket.opened) return true;
    spdlog::info("[Marketplace] {}: a read's reply dropped, the connection left, reopened or opened another market since it was asked",
                 ticket.client_key);
    return false;
}

template <class Result, class Work, class Deliver>
void Marketplace::post_dev(const std::string& name, bool is_write, Work work, Deliver deliver) {
    aoc::marketplace::MarketplaceWorker::Job job;
    job.name = name;
    job.is_write = is_write;
    // The body runs on the worker: `work`'s captured values (and, for an expiry, the sink's one store statement) and nothing of the
    // world. The continuation it returns, and the refused path's (a job that threw, a stopped worker: a default Result), run in tick().
    job.run = [work, deliver]() -> aoc::marketplace::MarketplaceWorker::Continuation {
        Result result = work();
        return [deliver, result = std::move(result)]() mutable { deliver(std::move(result)); };
    };
    job.refused = [deliver]() -> aoc::marketplace::MarketplaceWorker::Continuation {
        return [deliver]() mutable { deliver(Result{}); };
    };
    if (worker_.post(std::move(job))) return;
    spdlog::warn("[Marketplace] {}: the queue is full; it gets a default answer (an empty window for a read)", name);
    deliver(Result{});
}

template <class Result, class Work, class Deliver>
void Marketplace::post_read(const std::string& name, const std::string& client_key, Work work, Deliver deliver) {
    // A dev job whose delivery first asks whether the connection still stands: a reply for one that left, reopened or opened another
    // market is dropped. The failure path and a full queue deliver a default Result through the same check.
    post_dev<Result>(name, false, std::move(work),
                     [self = this, ticket = ticket_for(client_key), deliver = std::move(deliver)](Result result) mutable {
                         if (self->standing(ticket)) deliver(std::move(result));
                     });
}

void Marketplace::settle() {
    // A continuation can post the next job (the sweep's return jobs): go on until neither a job nor a continuation was left.
    for (bool any = true; any;) {
        any = false;
        while (worker_.step()) any = true;
        if (worker_.drain() > 0) any = true;
        if (serve_purchases()) any = true;
    }
}

bool Marketplace::settle_one() {
    const bool ran = worker_.step();
    worker_.drain();
    return serve_purchases() || ran;
}

void Marketplace::send_headers(const std::string& client_key, const std::string& character, int64_t node) {
    // K21: the storefronts at the node with a LISTED listing, and the requester's own (the menu finds it by its guid or builds an
    // empty one, protocol-ref). The store answers that in one statement with the node's version; `now` is stated here, the worker has
    // no clock.
    const double now = sink_.now_unix();
    // The read is timed (issue #666): `asked` here, the statement's two ends on the worker through the clock the job carries a copy of,
    // `delivered` in deliver_headers. The job reads `clock` and the store, never the sink.
    const auto asked = clock_();
    post_read<TimedHeaders>(
        "headers", client_key,
        [reads = &reads_, node, character, now, clock = clock_] {
            TimedHeaders timed;
            timed.started = clock();
            timed.read = reads->headers(node, character, now);
            timed.finished = clock();
            return timed;
        },
        [this, client_key, node, asked](TimedHeaders timed) { deliver_headers(client_key, node, timed, asked); });
}

void Marketplace::deliver_headers(const std::string& client_key, int64_t node, const TimedHeaders& timed, Clock::time_point asked) {
    const auto& read = timed.read;
    std::vector<emit::MarketplaceHeaderWire> headers;
    for (const auto& front : read.storefronts) headers.push_back(header(front));
    // Oldest IssueDate first across the pages (docs/marketplace-wire-browse.md:129); the store's order breaks a tie.
    std::stable_sort(headers.begin(), headers.end(), [](const auto& a, const auto& b) { return a.issued < b.issued; });
    // K7: no search, rarity 7 (any) and the node's version, so the menu takes it as the list rather than as a search result;
    // bComplete on the last of them (at most 100 headers each, as retail's pages).
    size_t at = 0;
    do {
        emit::MarketplaceHeadersWire list;
        list.node = node;
        list.version = static_cast<uint64_t>(read.version);
        list.rarity = MarketplaceCodec::kAnyRarity;
        const size_t n = std::min(kHeadersPerRpc, headers.size() - at);
        list.headers.assign(headers.begin() + static_cast<std::ptrdiff_t>(at), headers.begin() + static_cast<std::ptrdiff_t>(at + n));
        at += n;
        list.complete = at >= headers.size();
        if (!send(client_key, MarketplaceCodec::kHeadersField, MarketplaceCodec::headers_parameters(list), "header list")) return;
    } while (at < headers.size());
    // Issue #666: one line per delivered read, every moment in whole ms since `asked`, which is the zero. `read_start_ms` is the wait on the
    // worker's one queue (behind a write or the sweep), `read_end_ms - read_start_ms` the store's statement, `delivered_ms - read_end_ms`
    // the wait for the game thread's tick plus the sort and the sends. "none": the read never ran to its end (the job threw, the worker
    // stopped, the queue was full). A job that began its statement and then threw says none for both: the throw loses the whole
    // TimedHeaders, and the refused path delivers a default one.
    const auto delivered = clock_();
    const auto since_asked = [&](const std::optional<Clock::time_point>& moment) {
        return moment ? std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(*moment - asked).count())
                      : std::string("none");
    };
    spdlog::info("[Marketplace] headers read for {} at {} ({:#x}): asked_ms=0 read_start_ms={} read_end_ms={} delivered_ms={} headers={}",
                 sink_.player_name(client_key), sink_.node_name(node), static_cast<uint64_t>(node), since_asked(timed.started),
                 since_asked(timed.finished), since_asked(delivered), read.storefronts.size());
}

void Marketplace::request_data(const std::string& client_key, const std::string& character, const uint8_t* data, size_t end,
                               size_t pos) {
    const auto request = MarketplaceCodec::read_data_request(data, end, pos);
    if (!request) {
        spdlog::warn("[Marketplace] {}: 798 refused, the parameters cannot be read", sink_.player_name(client_key));
        return;
    }
    const auto* market = resolve(client_key, request->market);
    if (!read_gate(client_key, market, request->market, "798 a storefront")) return;
    if (read_waits_for_write(character)) return hold_read(data_gates_[client_key], client_key, character, *request, "798");
    // A held 798 gets no callout (issue #695): the read is served a moment later and retail's raw text looked like a bug.
    if (!admit(data_gates_[client_key], client_key, character, *request, aoc::marketplace::kStorefrontIntervalSeconds, std::nullopt))
        return;
    serve_data(client_key, character, *request, *market);
}

void Marketplace::serve_data(const std::string& client_key, const std::string& character, const emit::MarketplaceDataRequestWire& request,
                             const Market& market) {
    // K9: that player's listings at this node, ascending IssueDate (SEEN 26 of 26). Another's storefront shows its LISTED ones;
    // your own shows your EXPIRED ones too, which its Cancel button returns (INFERRED from UMarketplaceActiveListingEntry).
    // The read is the worker's; the 226 is built in the continuation.
    const auto owner = emit::GuidHex::format(request.player);
    const int64_t node = market.node;
    using Rows = std::vector<MarketplaceListingRow>;
    post_read<Rows>(
        "storefront", client_key, [reads = &reads_, node, owner] { return owner.empty() ? Rows{} : reads->listings(node, owner); },
        [this, client_key, character, request, node, owner](Rows rows) {
            const bool own = !owner.empty() && owner == character;
            const double now = sink_.now_unix();
            std::sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) {
                return a.issued_at != b.issued_at ? a.issued_at < b.issued_at : a.id < b.id;
            });
            emit::MarketplaceDataWire reply{request.player, {}};
            size_t shown_listed = 0, shown_expired = 0;
            for (const auto& listing : rows) {
                const bool listed = listing.status == kListed && listing.expires_at > now;
                if (!listed && !(own && (listing.status == kExpired || listing.status == kListed))) continue;
                auto shown = listing;
                if (!listed) shown.status = kExpired;  // its time is up, the sweep has not run yet
                (listed ? shown_listed : shown_expired)++;
                reply.items.push_back(item_data(shown));
            }
            if (send(client_key, MarketplaceCodec::kDataField, MarketplaceCodec::data_parameters(reply), "storefront"))
                spdlog::info("[Marketplace] {}: 798 storefront of {} at {}: {} listed, {} expired", sink_.player_name(client_key),
                             owner.empty() ? std::string("(nobody)") : owner, sink_.node_name(node), shown_listed, shown_expired);
        });
}

void Marketplace::request_headers(const std::string& client_key, const std::string& character, const uint8_t* data, size_t end,
                                  size_t pos) {
    const auto request = MarketplaceCodec::read_headers_request(data, end, pos);
    if (!request) {
        spdlog::warn("[Marketplace] {}: 799 refused, the parameters cannot be read", sink_.player_name(client_key));
        return;
    }
    const auto* market = resolve(client_key, request->market);
    if (!read_gate(client_key, market, request->market, "799 the headers")) return;
    // OUR CHOICE, not retail's (the user, 2026-10-30): a 799 within kHeadersIntervalSeconds of the connection's last served one gets
    // no answer at all, no callout, nothing held. The stamp is set at the request, not at the reply.
    const double now = sink_.now_unix();
    const auto stamped = headers_stamps_.find(client_key);
    if (!due(now, stamped == headers_stamps_.end() ? std::nullopt : std::optional<double>(stamped->second), kHeadersIntervalSeconds)) {
        spdlog::info("[Marketplace] {}: 799 within {:.0f} s of the last, dropped (our choice, not retail's)", sink_.player_name(client_key),
                     kHeadersIntervalSeconds);
        return;
    }
    headers_stamps_[client_key] = now;
    if (read_waits_for_write(character)) {
        headers_held_[client_key] = HeldHeaders{character, request->market};  // the latest wins; served by tick() once the write finished
        spdlog::info("[Marketplace] {}: 799 held, a write of the character is in flight", sink_.player_name(client_key));
        return;
    }
    spdlog::info("[Marketplace] {}: 799 for {}, the client holds HeaderVersion {}", sink_.player_name(client_key),
                 sink_.node_name(market->node), request->version);
    send_headers(client_key, character, market->node);  // K8: the full list at the node's version, whatever the client holds
}

void Marketplace::search(const std::string& client_key, const std::string& character, const uint8_t* data, size_t end, size_t pos) {
    const auto request = MarketplaceCodec::read_search(data, end, pos);
    if (!request) {
        spdlog::warn("[Marketplace] {}: 832 refused, the parameters cannot be read", sink_.player_name(client_key));
        return;
    }
    const auto* market = resolve(client_key, request->market);
    if (!read_gate(client_key, market, request->market, "832 a search")) return;
    if (read_waits_for_write(character)) return hold_read(search_gates_[client_key], client_key, character, *request, "832");
    if (!admit(search_gates_[client_key], client_key, character, *request, aoc::marketplace::kSearchIntervalSeconds,
               aoc::marketplace::kSearchThrottledCalloutText))
        return;
    serve_search(client_key, *request, *market);
}

void Marketplace::serve_search(const std::string& client_key, const emit::MarketplaceSearchWire& request, const Market& market) {
    // G1: an empty item search is answered 179 INVALID_SEARCH_LEN (Lance f49 -> f56), and so is one over 50 UTF-16 units; the 179
    // carries the search text (protocol-ref), which for "" keeps f56's bytes. Answered at the request, no read.
    const size_t units = request.search_units;
    if (units == 0 || units > aoc::marketplace::kSearchMaxChars) {
        spdlog::info("[Marketplace] {}: 832 search of {} wire units refused, INVALID_SEARCH_LEN", sink_.player_name(client_key), units);
        send(client_key, MarketplaceCodec::kHeaderUpdateResponseField,
             MarketplaceCodec::header_update_response_parameters(request.search, MarketplaceResponse::InvalidSearchLen),
             "search refusal");
        return;
    }
    spdlog::info("[Marketplace] {}: 832 search \"{}\" at {}", sink_.player_name(client_key), request.search, sink_.node_name(market.node));
    // K19: the storefronts at this node holding a LISTED item whose name holds the text, case-insensitively, at the rarity asked
    // (7: any). SEEN: "ruby" found the Rough Ruby storefronts, "wand" Erie's. A text under kSearchAnywhereFrom must begin a word of the
    // name (search_matches, #1845; ours). The worker reads the node's live listings and keeps the ones whose name matches; the rarity
    // filter (it asks the design data) and the encoding are the continuation's.
    const auto text = lower(request.search);
    const double now = sink_.now_unix();
    const int64_t node = market.node;
    post_read<SearchRead>(
        "search", client_key,
        [reads = &reads_, node, text, now] {
            SearchRead out;
            for (auto& listing : reads->live(node, now))
                if (aoc::marketplace::search_matches(lower(listing.item_name), text)) out.matches.push_back(std::move(listing));
            if (!out.matches.empty()) out.storefronts = reads->headers(node, std::string{}, now);
            return out;
        },
        [this, client_key, request, node](SearchRead read) {
            std::set<std::string> sellers;
            for (const auto& listing : read.matches)
                if (request.rarity == MarketplaceCodec::kAnyRarity || rarity_of(listing) == request.rarity) sellers.insert(listing.seller);
            emit::MarketplaceHeadersWire found;  // HeaderVersion left at 0, the text and rarity echoed, bComplete (SEEN f230, f1160)
            found.node = node;
            found.search = request.search;
            found.rarity = request.rarity;
            found.complete = true;
            for (const auto& front : read.storefronts.storefronts)
                if (sellers.contains(front.character)) found.headers.push_back(header(front));
            send(client_key, MarketplaceCodec::kHeadersField, MarketplaceCodec::headers_parameters(found), "search result");
        });
}

template <class Request>
void Marketplace::hold_read(ReadGate<Request>& gate, const std::string& client_key, const std::string& character, const Request& request,
                            const char* what) {
    // A read of a character with a write in flight waits for it (it must show the write's result), latest wins; tick() serves it once the
    // write has finished, and the throttle's interval is checked then.
    gate.held = typename ReadGate<Request>::Held{character, request};
    spdlog::info("[Marketplace] {}: {} held, a write of the character is in flight", sink_.player_name(client_key), what);
}

template <class Request>
bool Marketplace::admit(ReadGate<Request>& gate, const std::string& client_key, const std::string& character, const Request& request,
                        double interval, std::optional<std::string_view> callout) {
    // G4 / G5: under the interval since the last served read, the request waits (retail stores it, latest wins, and its tick re-runs it
    // once the interval has passed: protocol notes) and the player is told when `callout` is set (an 832; not a
    // 798, issue #695). Retail's "at or above" is jae.
    const double now = sink_.now_unix();
    // Due (due() counts a clock stepped back): the read is served and the stamp re-set.
    if (due(now, gate.served_at, interval)) {
        gate.served_at = now;  // we stamp it; retail's writer of PC+0x2480 / +0x2488 is NOT IN SOURCES
        gate.served = request;
        gate.held.reset();
        return true;
    }
    if (gate.served && *gate.served == request) {
        // The user's choice (2026-10-29): a repeat of the one just served is dropped, as the capture's duplicated 832 got one 227
        // (docs/marketplace-wire-browse.md:248-249).
        // It is the latest request, so an older held one no longer stands.
        gate.held.reset();
        spdlog::info("[Marketplace] {}: a repeat of the last read inside {:.2f} s, dropped", sink_.player_name(client_key), interval);
        return false;
    }
    gate.held = typename ReadGate<Request>::Held{character, request};
    if (callout) sink_.send_callout(client_key, std::string(*callout));
    spdlog::info("[Marketplace] {}: a read inside {:.2f} s of the last, held", sink_.player_name(client_key), interval);
    return false;
}

template <class Gates, class Serve>
void Marketplace::serve_held_gates(Gates& gates, double now, double interval, const char* label, Serve&& serve) {
    for (auto& [client_key, gate] : gates) {
        if (!gate.held || read_waits_for_write(gate.held->character) || !due(now, gate.served_at, interval)) continue;
        const auto held = std::move(*gate.held);
        gate.held.reset();
        const auto* market = resolve(client_key, held.request.market);
        if (!read_gate(client_key, market, held.request.market, label)) continue;
        gate.served_at = now;
        gate.served = held.request;
        // tick() runs inside the combat pass, outside handle_marketplace_rpc's catch: one connection's unwritable row must not stop the rest.
        try {
            serve(client_key, held, *market);
        } catch (const std::exception& ex) {
            spdlog::error("[Marketplace] {} from {} failed: {}", label, client_key, ex.what());
        }
    }
}

void Marketplace::serve_held() {
    const double now = sink_.now_unix();
    for (auto it = headers_held_.begin(); it != headers_held_.end();) {
        if (read_waits_for_write(it->second.character)) {
            ++it;
            continue;
        }
        const auto client_key = it->first;
        const auto held = it->second;
        it = headers_held_.erase(it);
        const auto* market = resolve(client_key, held.market);
        if (!read_gate(client_key, market, held.market, "799 a held header list")) continue;
        try {
            send_headers(client_key, held.character, market->node);
        } catch (const std::exception& ex) {
            spdlog::error("[Marketplace] 799 a held header list from {} failed: {}", client_key, ex.what());
        }
    }
    serve_held_gates(data_gates_, now, aoc::marketplace::kStorefrontIntervalSeconds, "798 a held storefront",
                     [this](const std::string& client_key, const auto& held, const Market& market) {
                         serve_data(client_key, held.character, held.request, market);
                     });
    serve_held_gates(search_gates_, now, aoc::marketplace::kSearchIntervalSeconds, "832 a held search",
                     [this](const std::string& client_key, const auto& held, const Market& market) {
                         serve_search(client_key, held.request, market);
                     });
}

// ------------------------------------------------------------------------------------------------------------- the writes --

bool Marketplace::within_reach(const std::string& client_key, const Market& market, const char* what) const {
    const auto distance = sink_.distance_to_manager(client_key, market.actor);
    if (distance && *distance <= kWriteReachCm) return true;
    spdlog::info("[Marketplace] {}: {} at {} from {}", sink_.player_name(client_key), what, sink_.node_name(market.node),
                 distance ? fmt::format("{:.0f} cm, past {:.0f}", *distance, kWriteReachCm) : std::string("an unknown distance"));
    return false;
}

bool Marketplace::read_gate(const std::string& client_key, const Market* market, const MarketplaceGuid& named, const char* what) const {
    // G2 and G3: a read that fails the access check ends with nothing sent (protocol-ref, protocol-ref).
    if (!market) {
        spdlog::info("[Marketplace] {}: {} names market {}, which is not the one this connection opened last; ignored",
                     sink_.player_name(client_key), what, hex(named));
        return false;
    }
    if (!within_reach(client_key, *market, what)) {
        spdlog::info("[Marketplace] {}: {} ignored, no answer", sink_.player_name(client_key), what);
        return false;
    }
    return true;
}

std::optional<MarketplaceResponse> Marketplace::write_gate(const std::string& client_key, const Market* market, const char* what) const {
    const auto who = sink_.player_name(client_key);
    if (!market) {
        spdlog::info("[Marketplace] {}: {} names a market that is not open here; NODE_NOT_FOUND", who, what);
        return MarketplaceResponse::NodeNotFound;
    }
    if (!within_reach(client_key, *market, what)) return MarketplaceResponse::ErrorGeneric;
    return std::nullopt;
}

void Marketplace::force_response(const std::string& client_key, uint32_t field, MarketplaceResponse response) {
    if (response == MarketplaceResponse::Success) return;  // a forced success would answer without doing the work
    forced_[{client_key, field}] = response;
}

bool Marketplace::take_forced(const std::string& client_key, uint32_t field, MarketplaceResponse& response) {
    const auto it = forced_.find({client_key, field});
    if (it == forced_.end()) return false;
    response = it->second;
    forced_.erase(it);
    spdlog::info("[Marketplace] {}: the answer on {} is forced to {} (dev)", sink_.player_name(client_key), field,
                 emit::marketplace_response_name(response));
    return true;
}

bool Marketplace::refuse_listing(const std::string& client_key, MarketplaceResponse response, const std::string& why) {
    spdlog::info("[Marketplace] {}: a listing refused, {}; {}", sink_.player_name(client_key), why, emit::marketplace_response_name(response));
    send(client_key, MarketplaceCodec::kRegistrationResponseField, MarketplaceCodec::registration_response_parameters(std::nullopt, response),
         "listing refusal");
    return false;
}

bool Marketplace::refuse_purchase(const std::string& client_key, const emit::MarketplacePurchaseWire& request,
                                  MarketplaceResponse response, const std::string& why) {
    spdlog::info("[Marketplace] {}: a purchase of {} x{} refused, {}; {}", sink_.player_name(client_key), hex(request.listing),
                 request.quantity, why, emit::marketplace_response_name(response));
    send(client_key, MarketplaceCodec::kPurchaseResponseField,
         MarketplaceCodec::purchase_response_parameters(request.listing, request.quantity, response), "purchase refusal");
    return false;
}

bool Marketplace::refuse_removal(const std::string& client_key, const MarketplaceGuid& listing, MarketplaceResponse response,
                                 const std::string& why) {
    spdlog::info("[Marketplace] {}: a removal of {} refused, {}; {}", sink_.player_name(client_key), hex(listing), why,
                 emit::marketplace_response_name(response));
    send(client_key, MarketplaceCodec::kRemovalResponseField, MarketplaceCodec::removal_response_parameters(listing, response),
         "removal refusal");
    return false;
}

void Marketplace::refuse_description(const std::string& client_key, const std::string& text, MarketplaceResponse response,
                                     const std::string& why) {
    spdlog::info("[Marketplace] {}: a description refused, {}; {}", sink_.player_name(client_key), why,
                 emit::marketplace_response_name(response));
    send(client_key, MarketplaceCodec::kHeaderUpdateResponseField, MarketplaceCodec::header_update_response_parameters(text, response),
         "description refusal");
}

// ----------------------------------------------------------------------------------------------------- the write's prefetch --

bool Marketplace::begin_write(const std::string& client_key, const std::string& character, const char* what) {
    if (writing_.insert(character).second) return true;
    // OUR CHOICE, never captured: REQUEST_ALREADY_IN_PROGRESS (3) for a second write while one of the character is in flight.
    spdlog::info("[Marketplace] {}: {} while a write of the character is in flight; REQUEST_ALREADY_IN_PROGRESS (our choice, not retail's)",
                 sink_.player_name(client_key), what);
    return false;
}

void Marketplace::finish_write(const std::string& character) {
    writing_.erase(character);
    buying_.erase(character);
}

bool Marketplace::read_waits_for_write(const std::string& character) const {
    return writing_.contains(character) || std::any_of(purchases_.begin(), purchases_.end(), [&](const auto& pending) {
        return pending.character == character;
    });
}

bool Marketplace::hold_purchase(const std::string& client_key, const std::string& character,
                                const emit::MarketplacePurchaseWire& request) {
    const auto active = buying_.find(character);
    const PendingPurchase* owner = active == buying_.end() ? nullptr : &active->second;
    const auto same_listing = [&](const PendingPurchase& other) {
        return other.request.market == request.market && other.request.listing == request.listing;
    };
    bool duplicate = owner && same_listing(*owner);
    size_t waiting = 0;  // the character's own lines waiting already; the purchase in flight (buying_) is not one
    for (const auto& pending : purchases_) {
        if (pending.character != character) continue;
        ++waiting;
        if (!owner) owner = &pending;
        duplicate = duplicate || same_listing(pending);
    }
    if (!owner && !writing_.contains(character)) return false;
    const auto ticket = ticket_for(client_key);
    if (!owner || owner->ticket.client_key != ticket.client_key || owner->ticket.joined != ticket.joined ||
        owner->request.market != request.market || duplicate) {
        refuse_purchase(client_key, request, MarketplaceResponse::RequestAlreadyInProgress,
                        "a duplicate listing, another session or another marketplace write is in flight");
        return true;
    }
    // Server policy, OUR CHOICE (the user's decision of 2026-11-12): each character has its own limit of waiting lines. The client's cart
    // size is an editable property, so its native 8 is no wire limit; and a bound shared by everybody (the worker's 512 jobs, as it was)
    // let one client use up the places of all the others.
    if (waiting >= kMaxQueuedPurchases) {
        refuse_purchase(client_key, request, MarketplaceResponse::ServiceMaintenance,
                        "the character's shopping list already has " + std::to_string(kMaxQueuedPurchases) + " lines waiting");
        return true;
    }
    purchases_.push_back({ticket, character, request});
    return true;
}

bool Marketplace::serve_purchases() {
    if (purchases_stopped_) return false;
    bool served = false;
    for (auto it = purchases_.begin(); it != purchases_.end();) {
        if (writing_.contains(it->character)) { ++it; continue; }
        auto pending = std::move(*it);
        it = purchases_.erase(it);
        served = true;
        if (connected(pending.ticket)) {
            try {
                start_purchase(pending.ticket.client_key, pending.character, pending.request);
            } catch (...) {
                finish_write(pending.character);
                throw;
            }
        }
    }
    return served;
}

template <class Result, class Work, class Deliver, class Refuse>
void Marketplace::post_write(const std::string& name, const std::string& client_key, const std::string& character, Work work,
                             Deliver deliver, Refuse refuse) {
    const Ticket ticket = ticket_for(client_key);
    aoc::marketplace::MarketplaceWorker::Job job;
    job.name = name;
    job.is_write = true;  // refused only by the total bound, not by a full read queue
    job.run = [work, deliver, ticket, character, self = this]() -> aoc::marketplace::MarketplaceWorker::Continuation {
        Result result = work();
        return [self, ticket, character, deliver, result = std::move(result)]() mutable {
            // `deliver` returns true when it posted the store job, whose continuation then owns the mark. Otherwise the mark is cleared
            // here, whatever the continuation did: a connection that left or reopened since gets no answer (nothing was stored yet),
            // and a throw is the worker's to log.
            bool posted = false;
            try {
                if (self->connected(ticket)) posted = deliver(std::move(result));
            } catch (...) {
                self->finish_write(character);
                throw;
            }
            if (!posted) self->finish_write(character);
        };
    };
    job.refused = [refuse, ticket, character, self = this]() -> aoc::marketplace::MarketplaceWorker::Continuation {
        // The prefetch threw or the worker stopped (the worker has logged it): the write is answered SERVICE_MAINTENANCE, once.
        return [self, ticket, character, refuse]() mutable {
            self->finish_write(character);
            if (self->connected(ticket)) refuse();
        };
    };
    if (worker_.post(std::move(job))) return;
    spdlog::warn("[Marketplace] {}: the queue is full; the write {} is answered SERVICE_MAINTENANCE", client_key, name);
    finish_write(character);
    refuse();
}

MarketplaceResponse Marketplace::response_of(aoc::marketplace::MarketplaceWriteOutcome outcome) {
    using Outcome = aoc::marketplace::MarketplaceWriteOutcome;
    switch (outcome) {
    case Outcome::NoFunds: return MarketplaceResponse::CurrencyNotFound;
    case Outcome::Gone: return MarketplaceResponse::ItemNotFound;
    case Outcome::Maintenance: return MarketplaceResponse::ServiceMaintenance;
    case Outcome::Done:
    case Outcome::Stale:
    case Outcome::Failed:
    case Outcome::Doubt: break;
    }
    return MarketplaceResponse::ErrorGeneric;
}

bool Marketplace::post_store(const std::string& name, const std::string& client_key, const std::string& character,
                             aoc::marketplace::MarketplacePlan plan, StoreSteps steps) {
    const Ticket ticket = ticket_for(client_key);
    aoc::marketplace::MarketplaceWorker::Job job;
    job.name = name;
    job.is_write = true;
    // The body runs on the worker: the plan's job is values, and the sink's store touches nothing of the world. The result goes back to
    // the game thread whatever happened to the connection: memory adopts by character id, only the answer needs the ticket.
    job.run = [sink = &sink_, plan, ticket, character, steps, self = this]() -> aoc::marketplace::MarketplaceWorker::Continuation {
        auto result = sink->store(plan.job);
        return [self, ticket, character, plan, steps, result = std::move(result)]() mutable {
            bool resyncing = false;
            try {
                resyncing = self->finish_store(ticket, character, plan, result, steps);
            } catch (...) {
                self->finish_write(character);
                throw;
            }
            if (!resyncing) self->finish_write(character);
        };
    };
    job.refused = [ticket, character, steps, self = this]() -> aoc::marketplace::MarketplaceWorker::Continuation {
        // The store job was queued when the worker stopped, or threw before it stored anything (no connection): nothing was stored.
        return [self, ticket, character, steps]() mutable {
            self->finish_write(character);  // first: an answer that throws must not leave the character unable to write
            if (self->connected(ticket)) steps.answer(MarketplaceResponse::ServiceMaintenance, "the store job was refused");
        };
    };
    if (worker_.post(std::move(job))) return true;
    spdlog::warn("[Marketplace] {}: the queue is full or stopping; the write {} is answered SERVICE_MAINTENANCE", client_key, name);
    finish_write(character);
    steps.answer(MarketplaceResponse::ServiceMaintenance, "the store job could not be queued");
    return false;
}

bool Marketplace::finish_store(const Ticket& ticket, const std::string& character, const aoc::marketplace::MarketplacePlan& plan,
                               const aoc::marketplace::MarketplaceWriteResult& result, const StoreSteps& steps) {
    using Outcome = aoc::marketplace::MarketplaceWriteOutcome;
    const bool reply = connected(ticket);  // a connection that left or relogged since is not answered (F on the Manager does not end a write's answer); memory still adopts
    switch (result.outcome) {
    case Outcome::Done: {
        std::vector<aoc::marketplace::MarketplaceReread> rereads;
        try {
            rereads = steps.adopt(plan, result);
        } catch (const std::exception& ex) {
            spdlog::error("[Marketplace] Adopting the stored step of {} failed: {}", character, ex.what());
        }
        for (const auto& read : rereads) post_reread(read);
        if (reply) steps.answer(MarketplaceResponse::Success, "");
        return false;
    }
    case Outcome::Stale:
    case Outcome::Doubt: {
        const bool doubt = result.outcome == Outcome::Doubt;
        if (doubt)
            spdlog::error("[Marketplace] A stored step of {} ended in DOUBT ({}): the bags and the purse are read again; the step may have "
                          "landed",
                          character, result.what);
        else
            spdlog::warn("[Marketplace] A stored step of {} found its bags changed ({}); nothing was stored, the bags are read again",
                         character, result.what);
        const std::string why = doubt ? "the commit is in doubt" : "the bags changed";
        // The answer waits for the re-read (no early answer), and so does the writing_ mark.
        if (doubt) post_doubt_rereads(plan);
        if (post_resync(character, [this, ticket, answer = steps.answer, why, character] {
                finish_write(character);  // first: an answer that throws must not leave the character unable to write
                if (connected(ticket)) answer(MarketplaceResponse::ErrorGeneric, why);
            }))
            return true;
        if (reply) steps.answer(MarketplaceResponse::ErrorGeneric, why);
        return false;
    }
    case Outcome::NoFunds:
    case Outcome::Gone:
    case Outcome::Failed:
    case Outcome::Maintenance:
        if (result.outcome == Outcome::Maintenance)
            spdlog::warn("[Marketplace] A stored step of {} met a database that does not answer ({}); nothing was stored", character, result.what);
        else if (result.outcome == Outcome::Failed)
            spdlog::warn("[Marketplace] A stored step of {} was refused by the database ({}); nothing was stored", character, result.what);
        else
            spdlog::info("[Marketplace] A stored step of {} was refused ({}); nothing was stored", character,
                         result.outcome == Outcome::NoFunds ? "the stored purse cannot pay" : "the listing is gone in the store");
        if (reply) steps.answer(response_of(result.outcome), "the store refused it");
        return false;
    }
    return false;
}

bool Marketplace::post_resync(const std::string& character, std::function<void()> then) {
    const auto purse = sink_.begin_resync(character);
    if (!purse) return false;
    aoc::marketplace::MarketplaceWorker::Job job;
    job.name = "bags and purse read again";
    job.is_write = false;
    job.run = [sink = &sink_, character, purse = *purse, then, self = this]() -> aoc::marketplace::MarketplaceWorker::Continuation {
        auto bags = sink->read_bags(character);
        const int64_t stored_purse = sink->read_wallet(purse);
        return [self, character, purse, then, bags = std::move(bags), stored_purse]() mutable {
            try {
                if (const auto next = self->sink_.adopt_resync(character, std::move(bags), purse, stored_purse)) self->post_reread(*next);
            } catch (...) {
                then();
                throw;
            }
            then();
        };
    };
    job.refused = [then]() -> aoc::marketplace::MarketplaceWorker::Continuation {
        // The read failed or the worker stopped: memory stays as it is (the next Stale reads again).
        return [then] { then(); };
    };
    if (worker_.post(std::move(job))) return true;
    spdlog::warn("[Marketplace] {}: the queue is full; the bags and the purse are not read again now", character);
    return false;
}

void Marketplace::post_doubt_rereads(const aoc::marketplace::MarketplacePlan& plan) {
    // The commit may have landed, and with it the treasury's credit and a wallet-mode seller's pay, which no adoption has seen: their
    // stored balances are read too (post_resync reads the acting character's), each applied under the generation rule of adopt_read.
    if (plan.job.credited > 0)
        if (const auto read = sink_.begin_treasury_read(plan.job.node)) post_reread(*read);
    if (plan.job.pay_seller != 0 && !plan.job.seller.empty())
        if (const auto read = sink_.begin_resync(plan.job.seller)) post_reread(*read);
}

void Marketplace::post_reread(const aoc::marketplace::MarketplaceReread& read, int attempt) {
    aoc::marketplace::MarketplaceWorker::Job job;
    job.name = "wallet read";
    job.is_write = false;
    job.run = [sink = &sink_, read, self = this]() -> aoc::marketplace::MarketplaceWorker::Continuation {
        const int64_t stored = sink->read_wallet(read);
        return [self, read, stored] {
            if (const auto next = self->sink_.adopt_wallet_read(read, stored)) self->post_reread(*next);
        };
    };
    // A read that failed (the job threw, the worker stopped) leaves memory as it is until a later tick asks again; the database is
    // authoritative, and the character's writes are not held by it.
    job.refused = [read, attempt, self = this]() -> aoc::marketplace::MarketplaceWorker::Continuation {
        return [self, read, attempt] { self->retry_reread(read, attempt + 1); };
    };
    if (!worker_.post(std::move(job))) {
        spdlog::warn("[Marketplace] The queue is full; a wallet is not read again now");
        retry_reread(read, attempt + 1);
    }
}

void Marketplace::retry_reread(const aoc::marketplace::MarketplaceReread& read, int attempt) {
    if (attempt > kRereadAttempts) {
        spdlog::warn("[Marketplace] A wallet could not be read again after {} tries; memory keeps its value until the next read of it",
                     kRereadAttempts);
        return;
    }
    reread_retries_.push_back({read, attempt, sink_.now_unix() + kRereadRetrySeconds});
}

// 802 (K13-K15): the item leaves the bags into escrow, the fee leaves the purse, the listing is stored; then 236 Remove, 266, 181.
void Marketplace::register_item(const std::string& client_key, const std::string& character, const uint8_t* data, size_t end,
                                size_t pos) {
    const auto request = MarketplaceCodec::read_registration(data, end, pos);
    if (!request) { refuse_listing(client_key, MarketplaceResponse::ErrorGeneric, "the 802 cannot be read"); return; }
    if (MarketplaceResponse forced; take_forced(client_key, MarketplaceCodec::kRegistrationResponseField, forced))
        { refuse_listing(client_key, forced, "forced"); return; }
    const auto* market = resolve(client_key, request->market);
    if (const auto gate = write_gate(client_key, market, "802 a listing")) { refuse_listing(client_key, *gate, "the gate"); return; }
    if (!begin_write(client_key, character, "802 a listing"))
        { refuse_listing(client_key, MarketplaceResponse::RequestAlreadyInProgress, "a write of this character is in flight"); return; }
    // The prefetch: how many listings the seller holds at this node (the cap counts them all) and, when the cache holds none, the bags;
    // the checks follow in finish_listing.
    const int64_t node = market->node;
    struct Prefetched {
        int64_t held_listings = 0;
        BagsRead bags;
    };
    const bool need_bags = !sink_.bags_cached(character);
    post_write<Prefetched>(
        "listing prefetch", client_key, character,
        [reads = &reads_, sink = &sink_, node, character, need_bags] {
            Prefetched out;
            out.held_listings = reads->count(node, character);
            if (need_bags) {
                out.bags.asked = true;
                out.bags.bags = sink->read_bags(character);
            }
            return out;
        },
        [this, client_key, character, wire = *request, node](Prefetched prefetched) {
            if (prefetched.bags.asked) sink_.adopt_prefetched_bags(character, std::move(prefetched.bags.bags));
            return finish_listing(client_key, character, wire, node, prefetched.held_listings);
        },
        [this, client_key] { refuse_listing(client_key, MarketplaceResponse::ServiceMaintenance, "the prefetch failed"); });
}

bool Marketplace::finish_listing(const std::string& client_key, const std::string& character,
                                 const emit::MarketplaceRegistrationWire& wire, int64_t node, int64_t held_listings) {
    const auto* request = &wire;
    const auto who = sink_.character(client_key);
    if (!who || who->id != character) return refuse_listing(client_key, MarketplaceResponse::InvalidPlayer, "the character is not in the world");
    if (!who->alive) return refuse_listing(client_key, MarketplaceResponse::ErrorGeneric, "the character is dead");
    if (who->level < aoc::marketplace::kListingLevel)
        return refuse_listing(client_key, MarketplaceResponse::InvalidPlayerLevel, fmt::format("level {} is under 10", who->level));
    if (!request->item) return refuse_listing(client_key, MarketplaceResponse::ItemNotFound, "the 802 names no item");
    const auto& asked = *request->item;
    const auto held = sink_.held(client_key, asked.instance.id);
    if (!held) return refuse_listing(client_key, MarketplaceResponse::ItemNotFound, fmt::format("instance {} is not held", asked.instance.id));
    const auto& item = held->item;
    if (!item.creation || item.variant.item_id != asked.instance.variant.item_id || item.creation->quality != asked.quality ||
        item.creation->creation_time != asked.creation_time)
        return refuse_listing(client_key, MarketplaceResponse::ItemNotFound,
                              fmt::format("instance {} is not the item the 802 describes", asked.instance.id));
    if (held->where == MarketplaceHeld::Where::Worn || held->in_use)
        return refuse_listing(client_key, MarketplaceResponse::ItemInUse, held->in_use ? "the mount is currently summoned" : "the item is worn");
    if (held->where == MarketplaceHeld::Where::Quest || held->quest_item || held->crate)
        return refuse_listing(client_key, MarketplaceResponse::ItemUntradable, "a quest item or a crate");
    // The record is not Tradeable (design/untradeable-items.json, MarketplaceHeld::untradeable), after the quest item and the crate as the player trade's settle checks it. NO SOURCE
    // for the code: which code retail sends for an untradeable listing is in no dump or capture. ItemUntradable (6) is our choice, inferred from the name ITEM_UNTRADABLE.
    if (held->untradeable) return refuse_listing(client_key, MarketplaceResponse::ItemUntradable, "the item's record is not Tradeable");
    // Locked: a dead mount's item, or an item in the offer of the character's open trade (docs/player-trade.md:3275-3294). Refusing the
    // offered one with ITEM_IS_LOCKED is a choice (decided 2026-10-24): what retail's market answers for it is not in the sources.
    if (sink_.locked(client_key, item.id)) return refuse_listing(client_key, MarketplaceResponse::ItemIsLocked, "the item is locked");
    const int32_t quantity = request->quantity;
    if (quantity < 1 || static_cast<uint32_t>(quantity) > item.quantity || static_cast<uint32_t>(quantity) != asked.quantity)
        return refuse_listing(client_key, MarketplaceResponse::InvalidQuantity,
                              fmt::format("{} of a stack of {} (the item says {})", quantity, item.quantity, asked.quantity));
    if (request->price.size() != 1 || request->price[0].tier != MarketplaceCodec::kMoneyTier ||
        request->price[0].type_id != MarketplaceCodec::kCurrencyTierDefTypeId || request->price[0].value == 0)
        return refuse_listing(client_key, MarketplaceResponse::CurrencyNotFound, "the price is not one Money-tier amount above 0");
    const uint64_t price = request->price[0].value;
    if (price > aoc::marketplace::kMaxListingCopper / static_cast<uint64_t>(quantity))
        return refuse_listing(client_key, MarketplaceResponse::ErrorGeneric, fmt::format("{} x {} copper is past the guard", quantity, price));
    if (held_listings >= static_cast<int64_t>(aoc::marketplace::kListingCap))
        return refuse_listing(client_key, MarketplaceResponse::ErrorGeneric, fmt::format("{} listings at this node already", held_listings));
    const auto facts = sink_.item_facts(item.variant.item_id, item.creation->quality);
    if (!facts.known) return refuse_listing(client_key, MarketplaceResponse::ItemNotFound, "the item is not in the design data");
    const uint64_t fee = aoc::marketplace::listing_fee(facts.rarity, facts.level, price, quantity);
    if (!who->wallet_read) return refuse_listing(client_key, MarketplaceResponse::ErrorGeneric, "the stored wallet was not read");
    if (who->copper < fee)
        return refuse_listing(client_key, MarketplaceResponse::CurrencyNotFound, fmt::format("the fee {} is more than the purse {}", fee, who->copper));
    if (const auto refusal = sink_.corrupted_refusal(client_key)) {
        sink_.send_callout(client_key, *refusal);
        return refuse_listing(client_key, MarketplaceResponse::InvalidPlayer, "the character is Corrupted");
    }
    // Probation (docs/accounts.md "Probation"), after every other refusal: the client has no answer for it, so it is refused with the level answer (InvalidPlayerLevel, 10)
    // and the callout says why.
    if (const auto probation = sink_.probation(client_key)) {
        sink_.send_callout(client_key, *probation);
        return refuse_listing(client_key, MarketplaceResponse::InvalidPlayerLevel, "the account is on probation");
    }

    // K14: a whole stack moves into escrow under its own instance id; part of one gets a new id and a new creation time.
    MarketplaceListingOrder order;
    order.client_key = client_key;
    order.character = character;
    order.taken = item.id;
    order.quantity = static_cast<uint32_t>(quantity);
    order.fee = fee;
    order.storefront_description = who->name + "'s Storefront";
    auto& listing = order.listing;
    listing.id = emit::GuidHex::format(sink_.new_guid());
    listing.node = node;
    listing.seller = character;
    listing.seller_name = who->name;
    listing.item = item;
    listing.item.quantity = static_cast<uint32_t>(quantity);
    if (static_cast<uint32_t>(quantity) < item.quantity) {
        listing.item.id = sink_.new_item_id();
        listing.item.creation->creation_time = sink_.now_ticks();
    }
    listing.item_name = facts.name;
    listing.price = price;
    listing.issued_at = sink_.now_unix();
    listing.expires_at = listing.issued_at + aoc::marketplace::kListingSeconds;
    listing.status = kListed;
    // PLAN on the game thread, from the bags in memory; the store job follows, and its continuation adopts and answers.
    auto plan = sink_.plan_listing(order);
    if (plan.status != aoc::marketplace::MarketplacePlanStatus::Planned)
        return refuse_listing(client_key, MarketplaceResponse::ErrorGeneric, "the step cannot be planned: " + plan.what);
    StoreSteps steps;
    steps.adopt = [this, order, name = who->name, quantity, price, fee, node](const aoc::marketplace::MarketplacePlan& planned,
                                                                              const aoc::marketplace::MarketplaceWriteResult& result) {
        auto rereads = sink_.adopt_listing(order, planned, result);
        spdlog::info("[Marketplace] {} lists {} x{} at {} copper each at {}, fee {}, listing {}", name, order.listing.item_name, quantity,
                     price, sink_.node_name(node), fee, order.listing.id);
        return rereads;
    };
    steps.answer = [this, client_key, listing = order.listing](MarketplaceResponse response, const std::string& why) {
        if (response != MarketplaceResponse::Success) {
            refuse_listing(client_key, response, why);
            return;
        }
        // The 181 with the new listing, SUCCESS left out (SEEN 8 of 8); no 226 follows.
        send(client_key, MarketplaceCodec::kRegistrationResponseField,
             MarketplaceCodec::registration_response_parameters(item_data(listing), MarketplaceResponse::Success), "listing");
    };
    return post_store("listing store", client_key, character, std::move(plan), std::move(steps));
}

// 801 (K16): the buyer pays subtotal + the window's tax and gets the item under a new id; the seller is paid; 266, 240 Add, 180.
void Marketplace::purchase(const std::string& client_key, const std::string& character, const uint8_t* data, size_t end, size_t pos) {
    const auto request = MarketplaceCodec::read_purchase(data, end, pos);
    if (!request) {
        spdlog::warn("[Marketplace] {}: 801 refused, the parameters cannot be read", sink_.player_name(client_key));
        return;  // nothing names the listing a 180 would answer
    }
    if (MarketplaceResponse forced; take_forced(client_key, MarketplaceCodec::kPurchaseResponseField, forced))
        { refuse_purchase(client_key, *request, forced, "forced"); return; }
    const auto* market = resolve(client_key, request->market);
    if (const auto gate = write_gate(client_key, market, "801 a purchase")) { refuse_purchase(client_key, *request, *gate, "the gate"); return; }
    if (purchases_stopped_) { refuse_purchase(client_key, *request, MarketplaceResponse::ServiceMaintenance, "the market is stopping"); return; }
    if (hold_purchase(client_key, character, *request)) return;
    start_purchase(client_key, character, *request);
}

void Marketplace::start_purchase(const std::string& client_key, const std::string& character, const emit::MarketplacePurchaseWire& wire) {
    const auto* request = &wire;
    const auto* market = resolve(client_key, request->market);
    if (const auto gate = write_gate(client_key, market, "801 a purchase")) { refuse_purchase(client_key, *request, *gate, "the gate"); return; }
    if (!begin_write(client_key, character, "801 a purchase"))
        { refuse_purchase(client_key, *request, MarketplaceResponse::RequestAlreadyInProgress, "a write of this character is in flight"); return; }
    buying_.insert_or_assign(character, PendingPurchase{ticket_for(client_key), character, *request});
    // The prefetch: the listing as the store holds it now; the checks follow in finish_purchase.
    const int64_t node = market->node;
    const auto id = emit::GuidHex::format(request->listing);
    // The seller's account is read here, on the worker, when the seller is not online: GameServer::account_of_character reads the
    // database for it, and finish_purchase runs on the game thread.
    struct Prefetched {
        std::optional<MarketplaceListing> listing;
        std::string seller_account;
        BagsRead bags;
    };
    const bool need_bags = !sink_.bags_cached(character);
    post_write<Prefetched>(
        "purchase prefetch", client_key, character,
        [reads = &reads_, sink = &sink_, id, character, need_bags] {
            Prefetched out;
            out.listing = reads->listing(id);
            if (out.listing) out.seller_account = sink->seller_account_in_store(out.listing->seller);
            if (need_bags) {
                out.bags.asked = true;
                out.bags.bags = sink->read_bags(character);
            }
            return out;
        },
        [this, client_key, character, wire = *request, node](Prefetched prefetched) {
            if (prefetched.bags.asked) sink_.adopt_prefetched_bags(character, std::move(prefetched.bags.bags));
            return finish_purchase(client_key, character, wire, node, prefetched.listing, prefetched.seller_account);
        },
        [this, client_key, wire = *request] { refuse_purchase(client_key, wire, MarketplaceResponse::ServiceMaintenance, "the prefetch failed"); });
}

bool Marketplace::finish_purchase(const std::string& client_key, const std::string& character, const emit::MarketplacePurchaseWire& wire,
                                  int64_t node, const std::optional<MarketplaceListing>& stored_listing, const std::string& seller_account) {
    const auto* request = &wire;
    const double now = sink_.now_unix();
    if (!stored_listing || stored_listing->node != node || stored_listing->status != kListed || stored_listing->expires_at <= now)
        return refuse_purchase(client_key, *request, MarketplaceResponse::ItemNotFound, "the listing is not for sale here");
    const auto& listing = *stored_listing;
    if (request->quantity < 1 || static_cast<uint32_t>(request->quantity) > listing.item.quantity)
        return refuse_purchase(client_key, *request, MarketplaceResponse::InvalidQuantity,
                               fmt::format("{} of {}", request->quantity, listing.item.quantity));
    const auto who = sink_.character(client_key);
    if (!who || who->id != character) return refuse_purchase(client_key, *request, MarketplaceResponse::InvalidPlayer, "not in the world");
    if (!who->alive) return refuse_purchase(client_key, *request, MarketplaceResponse::ErrorGeneric, "the character is dead");
    if (listing.seller == character)
        return refuse_purchase(client_key, *request, MarketplaceResponse::InvalidPlayer, "a seller does not buy their own listing");
    const uint64_t subtotal = listing.price * static_cast<uint64_t>(request->quantity);
    uint64_t tax = 0;
    float modifier = 1.0f;
    if (settings_.open_tax)
        if (const auto row = aoc::marketplace::window_tax_row(sink_.tax_rows(node))) {
            // The buyer's citizen modifier scales the rate, as at vendors and stations (docs/marketplace.md, "Money").
            modifier = sink_.tax_modifier(character, node);
            tax = aoc::marketplace::buyer_tax(subtotal, row->tax_percent * modifier, row->flat);
        }
    if (!who->wallet_read) return refuse_purchase(client_key, *request, MarketplaceResponse::ErrorGeneric, "the stored wallet was not read");
    if (who->copper < subtotal + tax)
        return refuse_purchase(client_key, *request, MarketplaceResponse::CurrencyNotFound,
                               fmt::format("{} + {} tax is more than the purse {}", subtotal, tax, who->copper));
    if (const auto refusal = sink_.corrupted_refusal(client_key)) {
        sink_.send_callout(client_key, *refusal);
        return refuse_purchase(client_key, *request, MarketplaceResponse::InvalidPlayer, "the character is Corrupted");
    }
    if (const auto refusal = sink_.corrupted_drop_return_refusal(client_key, listing.item)) {
        sink_.send_callout(client_key, *refusal);
        return refuse_purchase(client_key, *request, MarketplaceResponse::InvalidPlayer, "the item was dropped by this account while Corrupted");
    }
    // Probation (docs/accounts.md "Probation"), after every other refusal: the buyer's own is refused with the level answer, as a listing is, and the callout says why.
    if (const auto probation = sink_.probation(client_key)) {
        sink_.send_callout(client_key, *probation);
        return refuse_purchase(client_key, *request, MarketplaceResponse::InvalidPlayerLevel, "the account is on probation");
    }
    // A seller who has been put on probation (linked to a ban, held) since it listed does not sell: the buyer is told the listing is not for sale now.
    if (sink_.seller_on_probation(listing.seller, seller_account)) {
        sink_.send_callout(client_key, std::string(aoc::marketplace::kSellerOnProbationCalloutText));
        return refuse_purchase(client_key, *request, MarketplaceResponse::ErrorGeneric, "the seller's account is on probation");
    }
    MarketplacePurchaseOrder order;
    order.client_key = client_key;
    order.buyer = character;
    order.buyer_name = who->name;
    order.listing = listing;
    order.quantity = request->quantity;
    order.subtotal = subtotal;
    order.tax = tax;
    order.granted = listing.item;
    order.granted.id = sink_.new_item_id();
    order.granted.quantity = static_cast<uint32_t>(request->quantity);
    order.proceeds = settings_.proceeds;
    order.node_name = sink_.node_name(node);
    order.now = now;
    // PLAN on the game thread, from the bags in memory; the store job follows, and its continuation adopts and answers.
    auto plan = sink_.plan_purchase(order);
    if (plan.status == aoc::marketplace::MarketplacePlanStatus::NoRoom)
        return refuse_purchase(client_key, *request, MarketplaceResponse::InventoryFull, "no room in the bags");
    if (plan.status != aoc::marketplace::MarketplacePlanStatus::Planned)
        return refuse_purchase(client_key, *request, MarketplaceResponse::ErrorGeneric, "the step cannot be planned: " + plan.what);
    StoreSteps steps;
    steps.adopt = [this, order, name = who->name, subtotal, tax, modifier, quantity = request->quantity](
                      const aoc::marketplace::MarketplacePlan& planned, const aoc::marketplace::MarketplaceWriteResult& result) {
        auto rereads = sink_.adopt_purchase(order, planned, result);
        spdlog::info("[Marketplace] {} buys {} x{} from {} at {} for {} + {} tax (citizen modifier {})", name, order.listing.item_name,
                     quantity, order.listing.seller_name, order.node_name, subtotal, tax, modifier);
        return rereads;
    };
    steps.answer = [this, client_key, wire = *request](MarketplaceResponse response, const std::string& why) {
        if (response != MarketplaceResponse::Success) {
            // The store decides (Gone is also "holds less" or "expired"); the client re-asks its 798.
            refuse_purchase(client_key, wire, response, why);
            return;
        }
        // The 180, SUCCESS left out (SEEN 17 of 17). The client asks for the storefront again by itself.
        send(client_key, MarketplaceCodec::kPurchaseResponseField,
             MarketplaceCodec::purchase_response_parameters(wire.listing, wire.quantity, MarketplaceResponse::Success), "purchase");
    };
    return post_store("purchase store", client_key, character, std::move(plan), std::move(steps));
}

// 803 (K17): the seller's own listing, LISTED or EXPIRED, comes back to the bags under a new id; 240 Add, 182. No refund.
void Marketplace::remove(const std::string& client_key, const std::string& character, const uint8_t* data, size_t end, size_t pos) {
    const auto request = MarketplaceCodec::read_removal(data, end, pos);
    if (!request) {
        spdlog::warn("[Marketplace] {}: 803 refused, the parameters cannot be read", sink_.player_name(client_key));
        return;
    }
    if (MarketplaceResponse forced; take_forced(client_key, MarketplaceCodec::kRemovalResponseField, forced))
        { refuse_removal(client_key, request->listing, forced, "forced"); return; }
    const auto* market = resolve(client_key, request->market);
    if (const auto gate = write_gate(client_key, market, "803 a removal")) { refuse_removal(client_key, request->listing, *gate, "the gate"); return; }
    if (!begin_write(client_key, character, "803 a removal"))
        { refuse_removal(client_key, request->listing, MarketplaceResponse::RequestAlreadyInProgress, "a write of this character is in flight"); return; }
    // The prefetch: the listing as the store holds it now; the checks follow in finish_removal.
    const int64_t node = market->node;
    const auto id = emit::GuidHex::format(request->listing);
    struct Prefetched {
        std::optional<MarketplaceListing> listing;
        BagsRead bags;
    };
    const bool need_bags = !sink_.bags_cached(character);
    post_write<Prefetched>(
        "removal prefetch", client_key, character,
        [reads = &reads_, sink = &sink_, id, character, need_bags] {
            Prefetched out;
            out.listing = reads->listing(id);
            if (need_bags) {
                out.bags.asked = true;
                out.bags.bags = sink->read_bags(character);
            }
            return out;
        },
        [this, client_key, character, wire = *request, node](Prefetched prefetched) {
            if (prefetched.bags.asked) sink_.adopt_prefetched_bags(character, std::move(prefetched.bags.bags));
            return finish_removal(client_key, character, wire, node, prefetched.listing);
        },
        [this, client_key, wire = *request] {
            refuse_removal(client_key, wire.listing, MarketplaceResponse::ServiceMaintenance, "the prefetch failed");
        });
}

bool Marketplace::finish_removal(const std::string& client_key, const std::string& character, const emit::MarketplaceRemovalWire& wire,
                                 int64_t node, const std::optional<MarketplaceListing>& stored_listing) {
    const auto* request = &wire;
    const auto id = emit::GuidHex::format(request->listing);
    if (!stored_listing || stored_listing->node != node)
        return refuse_removal(client_key, request->listing, MarketplaceResponse::ItemNotFound, "no such listing here");
    if (stored_listing->seller != character)
        return refuse_removal(client_key, request->listing, MarketplaceResponse::InvalidPlayer, "the listing is someone else's");
    const auto& listing = *stored_listing;
    MarketplaceRemovalOrder order;
    order.client_key = client_key;
    order.character = character;
    order.listing = listing;
    order.returned = listing.item;
    order.returned.id = sink_.new_item_id();
    // PLAN on the game thread, from the bags in memory; the store job follows, and its continuation adopts and answers.
    auto plan = sink_.plan_removal(order);
    if (plan.status == aoc::marketplace::MarketplacePlanStatus::NoRoom)
        return refuse_removal(client_key, request->listing, MarketplaceResponse::InventoryFull, "no room in the bags");
    if (plan.status != aoc::marketplace::MarketplacePlanStatus::Planned)
        return refuse_removal(client_key, request->listing, MarketplaceResponse::ErrorGeneric, "the step cannot be planned: " + plan.what);
    StoreSteps steps;
    steps.adopt = [this, order, client_key, node, id](const aoc::marketplace::MarketplacePlan& planned,
                                                      const aoc::marketplace::MarketplaceWriteResult& result) {
        auto rereads = sink_.adopt_removal(order, planned, result);
        const auto& taken = order.listing;
        spdlog::info("[Marketplace] {} takes {} x{} back from the market of {} (listing {}, {}; the fee is not refunded)",
                     sink_.player_name(client_key), taken.item_name, taken.item.quantity, sink_.node_name(node), id,
                     taken.status == kExpired ? "expired" : "listed");
        return rereads;
    };
    steps.answer = [this, client_key, guid = request->listing](MarketplaceResponse response, const std::string& why) {
        if (response != MarketplaceResponse::Success) {
            refuse_removal(client_key, guid, response, why);
            return;
        }
        send(client_key, MarketplaceCodec::kRemovalResponseField,
             MarketplaceCodec::removal_response_parameters(guid, MarketplaceResponse::Success), "removal");
    };
    return post_store("removal store", client_key, character, std::move(plan), std::move(steps));
}

// 800 (K20): 1..50 wire units (kDescriptionMaxChars) and no control character; 179 with the text. Nothing LISTED here is no reason to refuse (our choice,
// docs/marketplace.md "Not known"): the store makes the storefront when the seller has none.
void Marketplace::update_header(const std::string& client_key, const std::string& character, const uint8_t* data, size_t end,
                                size_t pos) {
    const auto request = MarketplaceCodec::read_header_update(data, end, pos);
    if (!request) { refuse_description(client_key, "", MarketplaceResponse::ErrorGeneric, "the 800 cannot be read"); return; }
    if (MarketplaceResponse forced; take_forced(client_key, MarketplaceCodec::kHeaderUpdateResponseField, forced))
        { refuse_description(client_key, request->description, forced, "forced"); return; }
    const auto* market = resolve(client_key, request->market);
    if (const auto gate = write_gate(client_key, market, "800 a description"))
        { refuse_description(client_key, request->description, *gate, "the gate"); return; }
    // The text is checked before the write slot is taken, so a bad one gets its own refusal whether or not a write of the character is in
    // flight (REQUEST_ALREADY_IN_PROGRESS is for an 800 that would otherwise be stored).
    const auto& text = request->description;
    // The count is the wire's own, as the 832 search's is (serve_search): the client cuts its box at 50 units of its 2-byte string, so
    // 50 accented letters are 50 units and 100 bytes of UTF-8.
    const size_t units = request->description_units;
    if (text.empty() || units > aoc::marketplace::kDescriptionMaxChars)
        { refuse_description(client_key, text, MarketplaceResponse::InvalidDescriptionLen, fmt::format("{} wire units", units)); return; }
    if (std::any_of(text.begin(), text.end(), [](char c) { return static_cast<unsigned char>(c) < 0x20 || c == 0x7f; }))
        { refuse_description(client_key, text, MarketplaceResponse::InvalidDescription, "a control character"); return; }
    // No prefetch: the checks need nothing stored, so the store job follows the gates at once. No bags, no coin: the plan is the job
    // itself, and its time is the storefront's issued_at if the description makes the storefront.
    const int64_t node = market->node;
    aoc::marketplace::MarketplacePlan plan;
    plan.status = aoc::marketplace::MarketplacePlanStatus::Planned;
    plan.job = aoc::marketplace::plan_description(node, character, text, sink_.now_unix());
    plan.stamps.client_key = client_key;
    StoreSteps steps;
    steps.adopt = [this, client_key, node, text](const aoc::marketplace::MarketplacePlan&, const aoc::marketplace::MarketplaceWriteResult&) {
        spdlog::info("[Marketplace] {} describes the storefront at {}: \"{}\"", sink_.player_name(client_key), sink_.node_name(node), text);
        return std::vector<aoc::marketplace::MarketplaceReread>{};
    };
    steps.answer = [this, client_key, text](MarketplaceResponse response, const std::string& why) {
        if (response != MarketplaceResponse::Success) {
            refuse_description(client_key, text, response, why);
            return;
        }
        send(client_key, MarketplaceCodec::kHeaderUpdateResponseField,
             MarketplaceCodec::header_update_response_parameters(text, MarketplaceResponse::Success), "description");
    };
    // The slot is taken last, with nothing between it and post_store: post_store and its continuation clear the writing_ mark on every
    // path of their own; only an allocation or mutex failure between begin_write and worker_.post's return could leave it set.
    if (!begin_write(client_key, character, "800 a description"))
        { refuse_description(client_key, text, MarketplaceResponse::RequestAlreadyInProgress, "a write of this character is in flight"); return; }
    post_store("description store", client_key, character, std::move(plan), std::move(steps));
}

// ------------------------------------------------------------------------------------------------------------- expiry --

void Marketplace::tick() {
    // Drain, serve_held, sweep. A continuation that throws is logged by the worker and the rest still run.
    worker_.drain();
    serve_purchases();
    release_after_writes();
    if (!reread_retries_.empty()) {
        const double at = sink_.now_unix();
        std::vector<RereadRetry> due;
        for (auto it = reread_retries_.begin(); it != reread_retries_.end();) {
            if (it->due > at) { ++it; continue; }
            due.push_back(*it);
            it = reread_retries_.erase(it);
        }
        for (const auto& retry : due) post_reread(retry.read, retry.attempt);
    }
    serve_held();
    const double now = sink_.now_unix();
    if (sweep_running_) return;
    // A closure pass that is asked for or owed goes first; the sweep follows at a later tick once its chain has ended.
    if (closure_due(now)) {
        start_closure(now);
        if (sweep_running_) return;
    }
    if (now < next_sweep_) return;
    start_sweep(now);
}

void Marketplace::start_sweep(double now) {
    if (sweep_running_) return;
    next_sweep_ = now + kSweepSeconds;
    sweep_running_ = true;
    // What the worker brings back: the ids the store expired and, with return_expired, the listings that expired at or before the
    // cutoff. The setting and the grace are latched here, on the game thread.
    struct Swept {
        std::vector<std::string> expired;
        std::vector<MarketplaceListing> due;
    };
    const bool returning = settings_.return_expired;
    // A listing is mailed back once it has been EXPIRED for the grace: expired at or before now minus the grace.
    const double cutoff = now - settings_.expired_grace_seconds;
    aoc::marketplace::MarketplaceWorker::Job job;
    job.name = "expiry sweep";
    job.is_write = true;  // it changes rows: refused only by the total bound
    // The body runs on the worker. It touches the sink's expire (a store statement, IMarketplaceSink says so) and the reads, nothing of the
    // world; the continuation it returns runs on the game thread.
    job.run = [sink = &sink_, reads = &reads_, now, cutoff, returning, self = this]() -> aoc::marketplace::MarketplaceWorker::Continuation {
        Swept swept;
        swept.expired = sink->expire(now);
        if (returning) swept.due = reads->due(cutoff, kReturnsPerSweep);
        return [self, cutoff, swept = std::move(swept)]() mutable {
            if (!swept.expired.empty())
                spdlog::info("[Marketplace] {} listings expired; {}", swept.expired.size(),
                             self->settings_.return_expired ? "they come back to their sellers by mail once they have been expired for the grace"
                                                            : "they wait in escrow for their sellers' Cancel");
            for (auto& listing : swept.due) self->to_return_.push_back(Return{std::move(listing), cutoff});
            self->post_next_return();
        };
    };
    job.refused = [self = this]() -> aoc::marketplace::MarketplaceWorker::Continuation {
        return [self] {
            spdlog::warn("[Marketplace] The expiry sweep failed or was refused; it runs again in {} s", kSweepSeconds);
            self->end_sweep();
        };
    };
    if (worker_.post(std::move(job))) return;
    spdlog::warn("[Marketplace] The expiry sweep could not be queued; it runs again in {} s", kSweepSeconds);
    end_sweep();
}

void Marketplace::end_sweep() {
    to_return_.clear();
    sweep_running_ = false;
    // A node_changed that came while this chain ran is taken up now, not at the next minute. closure_asked_ is cleared by the pass that
    // starts, so a pass that cannot post ends here once and does not ask itself again.
    if (closure_asked_) start_closure(sink_.now_unix());
}

void Marketplace::post_next_return() {
    if (to_return_.empty()) return end_sweep();
    // At most kReturnsPerJob listings a job, in the queue's order (the dev verb's rows, then the sweep's, the oldest expiry first as
    // the store has them): each is its own transaction, and a stop waits only for the running job. The node's name is resolved here,
    // the worker touches no catalog.
    std::vector<std::pair<Return, std::string>> chunk;
    while (!to_return_.empty() && chunk.size() < kReturnsPerJob) {
        auto next = std::move(to_return_.front());
        to_return_.pop_front();
        auto node = sink_.node_name(next.listing.node);
        chunk.emplace_back(std::move(next), std::move(node));
    }
    std::map<std::string, std::optional<uint64_t>> mail_stamps;  // per seller, read here on the game thread
    for (const auto& entry : chunk) mail_stamps.emplace(entry.first.listing.seller, sink_.mail_generation(entry.first.listing.seller));
    struct Outcome {
        MarketplaceListing listing;
        bool closed = false;  // its market closed (return_closed), else it expired (return_expired)
        std::string node_name;
        MarketplaceStored stored = MarketplaceStored::Failed;
        std::optional<int32_t> unread;  // the seller's unread count, read on the worker after the commit
        std::optional<uint64_t> mail_stamp;  // Mail::generation of the seller when this job was posted
    };
    aoc::marketplace::MarketplaceWorker::Job job;
    job.name = "listings back by mail";
    job.is_write = true;
    job.run = [sink = &sink_, chunk = std::move(chunk), mail_stamps = std::move(mail_stamps), self = this]() -> aoc::marketplace::MarketplaceWorker::Continuation {
        std::vector<Outcome> outcomes;
        for (const auto& [waiting, node] : chunk) {
            const auto& listing = waiting.listing;
            Outcome outcome;
            outcome.listing = listing;
            outcome.closed = waiting.closed;
            outcome.node_name = node;
            outcome.mail_stamp = mail_stamps.at(listing.seller);
            try {
                // Each row goes through its own call: a closed market's whatever its time, an expired one with the cutoff it carries.
                outcome.stored = waiting.closed ? sink->return_closed(listing, node) : sink->return_expired(listing, node, waiting.cutoff);
                if (outcome.stored == MarketplaceStored::Done) outcome.unread = sink->unread_of(listing.seller);
            } catch (const std::exception& ex) {
                spdlog::warn("[Marketplace] The return of {} listing {} at {} failed: {}", waiting.closed ? "closed-market" : "expired", listing.id,
                             node, ex.what());
            }
            outcomes.push_back(std::move(outcome));
        }
        return [self, outcomes = std::move(outcomes)]() mutable {
            size_t returned = 0;
            std::map<int64_t, std::pair<std::string, size_t>> closed_back;  // node -> its name and how many came back because its market closed
            for (const auto& outcome : outcomes) {
                const auto& listing = outcome.listing;
                if (outcome.stored == MarketplaceStored::Done) {
                    if (outcome.closed) {
                        auto& [name, count] = closed_back[listing.node];
                        name = outcome.node_name;
                        ++count;
                    } else {
                        ++returned;
                    }
                    try {
                        // The seller's pip; an older count than a mailbox request since is read again through the worker.
                        if (const auto read = self->sink_.announce_unread(listing.seller, outcome.mail_stamp, outcome.unread)) self->post_reread(*read);
                    } catch (const std::exception& ex) {
                        // The listing is back by mail whatever its pip does; a throw must not stop the sweep (sweep_running_ would stay set).
                        spdlog::warn("[Marketplace] The pip for the returned listing {} failed: {}", listing.id, ex.what());
                    }
                }
                // Gone: a Cancel or a last purchase took it first, or a doubtful return that landed. Failed: an expired listing stays
                // EXPIRED in escrow and the next sweep tries again; a closed market's node is still owed (closing_) and the next pass reads it.
            }
            if (returned) spdlog::info("[Marketplace] {} expired listing(s) came back to their sellers by mail", returned);
            for (const auto& [node, back] : closed_back)
                spdlog::info("[Marketplace] {} listing(s) came back to their sellers by mail: the market at {} ({}) has closed", back.second,
                             back.first.empty() ? std::string("an unknown node") : back.first, node);
            self->post_next_return();
        };
    };
    job.refused = [self = this]() -> aoc::marketplace::MarketplaceWorker::Continuation {
        return [self] {
            spdlog::warn("[Marketplace] The return of listings by mail was refused; the next sweep tries again, and a closed market's node is still owed");
            self->end_sweep();
        };
    };
    if (worker_.post(std::move(job))) return;
    spdlog::warn("[Marketplace] The return of listings by mail could not be queued; the next sweep tries again, and a closed market's node is still owed");
    end_sweep();
}

// ------------------------------------------------------------------------------------------------------------- closure --

void Marketplace::say_closing_off() {
    if (std::exchange(said_closing_off_, true)) return;
    spdlog::info("[Marketplace] Closing a market by mail is off (no mail service): the listings of a node that has no Manager stay where they are");
}

void Marketplace::node_changed(int64_t node) {
    if (!settings_.return_closed) return say_closing_off();
    closing_.insert(node);
    closure_asked_ = true;
}

bool Marketplace::closure_due(double now) const {
    if (!settings_.return_closed) return false;
    return closure_asked_ || ((start_check_owed_ || !closing_.empty()) && now >= next_closure_);
}

Marketplace::Closing Marketplace::closing_of(int64_t node) {
    const auto level = sink_.node_level(node);
    const auto manager = sink_.manager_stands(node);
    if (!level || !manager) return Closing::NotKnown;  // the levels may not be loaded yet: that is not Wilderness
    // No Manager at any level is Closed: a node at Wilderness too has its listings mailed back (the owner's decision; not left at the ruins).
    return *manager ? Closing::Open : Closing::Closed;
}

void Marketplace::start_closure(double now) {
    closure_asked_ = false;
    if (sweep_running_ || !settings_.return_closed) return;  // off: the guard is not asked either
    // The guard, before any read is posted: no Manager has ever been seen standing is the design data missing one, not every market
    // closed. A true is remembered (manager_seen_) and the sink is not asked again, so the only market's node falling still mails; until
    // then false or not known moves nothing, what is owed stays owed, and the guard is asked again at the cadence and not before.
    if (!manager_seen_) {
        if (now < next_closure_) return;
        next_closure_ = now + kSweepSeconds;
        const auto anywhere = sink_.any_manager_stands();
        if (anywhere && *anywhere) {
            manager_seen_ = true;
        } else {
            if (anywhere && !std::exchange(said_no_manager_, true))
                spdlog::warn("[Marketplace] No Marketplace Manager stands anywhere in this world; listings stay where they are until one has been seen standing (the design data has none?)");
            return;
        }
    }
    next_closure_ = now + kSweepSeconds;
    sweep_running_ = true;
    post_closure_nodes();
}

void Marketplace::post_closure_nodes() {
    aoc::marketplace::MarketplaceWorker::Job job;
    job.name = "closed markets";
    job.is_write = true;  // like the sweep it leads to a write: refused only by the total bound, not by a flood of window reads
    // The body runs on the worker: the sink's listing_nodes is one store statement, nothing of the world. A throw takes the refused path.
    job.run = [sink = &sink_, self = this]() -> aoc::marketplace::MarketplaceWorker::Continuation {
        auto nodes = sink->listing_nodes();
        return [self, nodes = std::move(nodes)]() mutable { self->closure_nodes_read(std::move(nodes)); };
    };
    job.refused = [self = this]() -> aoc::marketplace::MarketplaceWorker::Continuation {
        return [self] {
            spdlog::warn("[Marketplace] The closed markets' pass failed or was refused; it runs again in {} s", kSweepSeconds);
            self->end_sweep();
        };
    };
    if (worker_.post(std::move(job))) return;
    spdlog::warn("[Marketplace] The closed markets' pass could not be queued; it runs again in {} s", kSweepSeconds);
    end_sweep();
}

void Marketplace::closure_nodes_read(std::vector<std::pair<int64_t, int32_t>> nodes) {
    std::map<int64_t, int32_t> holding;
    for (const auto& [node, count] : nodes)
        if (count > 0) holding[node] += count;
    // A node that holds no listing is owed nothing: what was owed there has gone home or was cancelled.
    std::erase_if(closing_, [&](int64_t node) { return !holding.contains(node); });
    std::set<int64_t> asked = closing_;
    if (start_check_owed_)
        for (const auto& entry : holding) asked.insert(entry.first);
    bool not_known = false;
    std::vector<ClosedRows> closed;
    for (const auto node : asked) {
        switch (closing_of(node)) {
        case Closing::NotKnown:
            not_known = true;
            closing_.insert(node);  // owed: a later pass asks again
            break;
        case Closing::Open:
            closing_.erase(node);
            break;
        case Closing::Closed:
            closing_.insert(node);  // owed until the store holds no listing there
            closed.push_back(ClosedRows{node, false, {}});
            break;
        }
    }
    if (start_check_owed_ && !not_known) {
        start_check_owed_ = false;
        spdlog::info("[Marketplace] The start check found {} node(s) with listings, {} of them without a Manager", holding.size(), closed.size());
    }
    if (closed.empty()) return post_next_return();
    post_closure_reads(std::move(closed));
}

void Marketplace::post_closure_reads(std::vector<ClosedRows> nodes) {
    aoc::marketplace::MarketplaceWorker::Job job;
    job.name = "closed markets' listings";
    job.is_write = true;
    // The body runs on the worker: one store read a node (listings_at), nothing of the world. A node whose read throws stays owed.
    job.run = [sink = &sink_, nodes = std::move(nodes), self = this]() -> aoc::marketplace::MarketplaceWorker::Continuation {
        std::vector<ClosedRows> read;
        for (const auto& asked : nodes) {
            ClosedRows entry;
            entry.node = asked.node;
            try {
                entry.rows = sink->listings_at(asked.node);
                entry.read = true;
            } catch (const std::exception& ex) {
                spdlog::warn("[Marketplace] The listings at node {} could not be read for its closure: {}", asked.node, ex.what());
            }
            read.push_back(std::move(entry));
        }
        return [self, read = std::move(read)]() mutable { self->closure_rows_read(std::move(read)); };
    };
    job.refused = [self = this]() -> aoc::marketplace::MarketplaceWorker::Continuation {
        return [self] {
            spdlog::warn("[Marketplace] The read of the closed markets' listings was refused; the nodes are still owed, the pass runs again in {} s",
                         kSweepSeconds);
            self->end_sweep();
        };
    };
    if (worker_.post(std::move(job))) return;
    spdlog::warn("[Marketplace] The read of the closed markets' listings could not be queued; the nodes are still owed, the pass runs again in {} s",
                 kSweepSeconds);
    end_sweep();
}

void Marketplace::closure_rows_read(std::vector<ClosedRows> read) {
    for (auto& entry : read) {
        if (!entry.read) continue;  // the read failed: the node stays owed
        if (entry.rows.empty()) {
            closing_.erase(entry.node);  // the store holds nothing there any more
            continue;
        }
        size_t queued = 0;
        for (auto& listing : entry.rows) {
            if (queued == kReturnsPerSweep) break;  // the rest follow in a later pass
            // A listing that already waits in to_return_ (the dev verb's, the sweep's or an earlier pass's) keeps its place and is not sent twice.
            if (std::any_of(to_return_.begin(), to_return_.end(), [&](const Return& queued_row) { return queued_row.listing.id == listing.id; })) continue;
            to_return_.push_back(Return{std::move(listing), 0, true});
            ++queued;
        }
        if (queued)
            spdlog::info("[Marketplace] {} ({}) has no Manager: {} of its listing(s) go back to their sellers by mail", sink_.node_name(entry.node), entry.node,
                         queued);
    }
    post_next_return();
}

void Marketplace::dev_market(const std::string& character, int64_t node, std::function<void(DevMarket)> reply) {
    const double now = sink_.now_unix();
    post_dev<DevMarket>(
        "dev market", false,
        [reads = &reads_, node, character, now] {
            DevMarket out;
            const auto headers = reads->headers(node, character, now);
            out.version = static_cast<uint64_t>(headers.version);
            for (const auto& front : headers.storefronts) {
                DevStorefront shown{front, 0, 0};
                for (const auto& listing : reads->listings(node, front.character)) (listing.status == kListed ? shown.listed : shown.expired) += 1;
                out.storefronts.push_back(std::move(shown));
            }
            out.read = true;
            return out;
        },
        [reply = std::move(reply)](DevMarket market) { reply(std::move(market)); });
}

void Marketplace::dev_after_jobs(std::function<void()> then, const std::string& character) {
    struct Barrier {};
    // The barrier's continuation runs before the store's (prefetch, barrier, store): a character still writing holds `then` until
    // writing_ is clear, whichever way the write ended (every path erases the mark); tick() releases it.
    post_dev<Barrier>("dev barrier", false, [] { return Barrier{}; },
                      [this, then = std::move(then), character](Barrier) mutable {
                          if (!character.empty() && read_waits_for_write(character)) after_writes_.emplace_back(character, std::move(then));
                          else then();
                      });
}

void Marketplace::release_after_writes() {
    std::vector<std::function<void()>> ready;
    for (auto it = after_writes_.begin(); it != after_writes_.end();) {
        if (read_waits_for_write(it->first)) { ++it; continue; }
        ready.push_back(std::move(it->second));
        it = after_writes_.erase(it);
    }
    for (auto& then : ready) then();
}

void Marketplace::dev_listings(int64_t node, const std::string& seller, std::function<void(DevListings)> reply) {
    // The barrier first: a write posted before this call stores in its job and adopts in its continuation, which runs before the
    // barrier's, and only then is the read posted.
    dev_after_jobs([this, node, seller, reply = std::move(reply)] {
        post_dev<DevListings>(
            "dev listings", false,
            [reads = &reads_, node, seller] {
                DevListings out;
                out.rows = reads->listings(node, seller);
                out.read = true;
                return out;
            },
            [reply](DevListings listings) { reply(std::move(listings)); });
    });
}

void Marketplace::dev_expire(const std::string& seller, int64_t node, std::function<void(DevExpiry)> reply) {
    const double now = sink_.now_unix();
    // What the worker brings back: the expiry and, with return_expired, the sender's EXPIRED rows at the node. The setting is latched
    // here, on the game thread, as the sweep's is.
    struct Expired {
        DevExpiry expiry;
        std::vector<MarketplaceListing> rows;
    };
    const bool returning = settings_.return_expired;
    post_dev<Expired>(
        "dev expire", true,
        [sink = &sink_, reads = &reads_, seller, node, now, returning] {
            Expired out;
            out.expiry.count = sink->expire_now(seller, node, now).size();
            out.expiry.done = true;
            // Read after the expiry, the rows hold what it just expired and what was EXPIRED before: the sender's at this node, no one else's.
            if (returning)
                for (auto& listing : reads->listings(node, seller))
                    if (listing.status == kExpired) out.rows.push_back(std::move(listing));
            return out;
        },
        [this, now, returning, reply = std::move(reply)](Expired expired) {
            auto expiry = std::move(expired.expiry);
            if (expiry.done && returning) {
                expiry.by_mail = true;
                expiry.back = expired.rows.size();
                // Ahead of whatever the sweep has queued, in their order, each with the clock of this call as its cutoff; one that
                // already waits (the sweep's own read found it due) keeps its place.
                std::vector<Return> fresh;
                for (auto& listing : expired.rows) {
                    const bool waits = std::any_of(to_return_.begin(), to_return_.end(),
                                                   [&](const Return& queued) { return queued.listing.id == listing.id; });
                    if (!waits) fresh.push_back(Return{std::move(listing), now});
                }
                for (auto it = fresh.rbegin(); it != fresh.rend(); ++it) to_return_.push_front(std::move(*it));
                // A running sweep or return chain takes them with its next job; with none running one starts here.
                if (!sweep_running_ && !to_return_.empty()) {
                    sweep_running_ = true;
                    post_next_return();
                }
            }
            reply(std::move(expiry));
        });
}

}  // namespace aoc::net
