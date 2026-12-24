#include "features/marketplace/wire/marketplace_codec.h"

#include "protocol/emit/chat_message_codec.h"
#include "protocol/emit/rpc_parameters.h"
#include "world/game_clock.h"
#include "protocol/wire/ue5_primitives.h"

#include <bit>
#include <exception>
#include <stdexcept>
#include <utility>

namespace aoc::protocol::emit {

const char* marketplace_response_name(MarketplaceResponse response) {
    switch (response) {
    case MarketplaceResponse::Success: return "SUCCESS";
    case MarketplaceResponse::ErrorGeneric: return "ERROR_GENERIC";
    case MarketplaceResponse::RequestExpired: return "REQUEST_EXPIRED";
    case MarketplaceResponse::RequestAlreadyInProgress: return "REQUEST_ALREADY_IN_PROGRESS";
    case MarketplaceResponse::NodeNotFound: return "NODE_NOT_FOUND";
    case MarketplaceResponse::ItemNotFound: return "ITEM_NOT_FOUND";
    case MarketplaceResponse::ItemUntradable: return "ITEM_UNTRADABLE";
    case MarketplaceResponse::ItemInUse: return "ITEM_IN_USE";
    case MarketplaceResponse::InvalidQuantity: return "INVALID_QUANTITY";
    case MarketplaceResponse::InvalidPlayer: return "INVALID_PLAYER";
    case MarketplaceResponse::InvalidPlayerLevel: return "INVALID_PLAYER_LEVEL";
    case MarketplaceResponse::ItemIsLocked: return "ITEM_IS_LOCKED";
    case MarketplaceResponse::InventoryFull: return "INVENTORY_FULL";
    case MarketplaceResponse::CurrencyNotFound: return "CURRENCY_NOT_FOUND";
    case MarketplaceResponse::InvalidDescriptionLen: return "INVALID_DESCRIPTION_LEN";
    case MarketplaceResponse::InvalidDescription: return "INVALID_DESCRIPTION";
    case MarketplaceResponse::InvalidSearchLen: return "INVALID_SEARCH_LEN";
    case MarketplaceResponse::ServiceMaintenance: return "SERVICE_MAINTENANCE";
    case MarketplaceResponse::FreeholdPurchaseFailure: return "FREEHOLD_PURCHASE_FAILURE";
    case MarketplaceResponse::ItemDisabled: return "ITEM_DISABLED";
    }
    return "?";
}

namespace {

constexpr uint8_t kResponseCount = 20;  // SUCCESS .. ITEM_DISABLED
constexpr uint8_t kStatusCount = 6;     // LISTED .. EXPIRED_DELETED
constexpr uint8_t kRarityCount = 8;     // Common .. Artifact, and cCount (7): any

// A cursor over [pos, end) that throws on a short read; every reader catches it.
struct Reader {
    const uint8_t* data;
    size_t end;
    size_t pos;
    size_t last_units = 0;  // the wire's own unit count (Num-1) of the last fstring()
    uint64_t bits(int n) {
        if (pos + static_cast<size_t>(n) > end) throw std::invalid_argument("marketplace parameters truncated");
        return ue5::read_bits(data, (end + 7) / 8, pos, n);
    }
    bool present() { return bits(1) != 0; }
    MarketplaceGuid guid() {
        MarketplaceGuid out{};
        for (auto& word : out) word = static_cast<uint32_t>(bits(32));
        return out;
    }
    std::string fstring() {
        auto text = ChatMessageCodec::read_fstring_counted(data, end, pos, last_units);
        if (text.size() > MarketplaceCodec::kMaxStringChars) throw std::invalid_argument("marketplace string too long");
        return text;
    }
    double f64() { return std::bit_cast<double>(bits(64)); }
    std::optional<PlainItemWireState> item() { return ItemInstanceCodec::decode_plain(data, end, pos); }
    // FCurrencyContainer: [u32 n] n x [u64 tier][u64 TypeId][u64 value].
    std::vector<MarketplaceCurrencyWire> currency() {
        const auto n = bits(32);
        if (n > MarketplaceCodec::kMaxCurrencyEntries) throw std::invalid_argument("too many currency entries");
        std::vector<MarketplaceCurrencyWire> out;
        for (uint64_t i = 0; i < n; ++i) {
            MarketplaceCurrencyWire entry;
            entry.tier = bits(64);
            entry.type_id = bits(64);
            entry.value = bits(64);
            out.push_back(entry);
        }
        return out;
    }
    // The one Money-tier entry the server writes; anything else is not a listing this server made.
    uint64_t money() {
        const auto entries = currency();
        if (entries.size() != 1 || entries[0].tier != MarketplaceCodec::kMoneyTier ||
            entries[0].type_id != MarketplaceCodec::kCurrencyTierDefTypeId)
            throw std::invalid_argument("not the one Money-tier entry");
        return entries[0].value;
    }
    // Parameters, each [1][value] or [0] at its default.
    MarketplaceGuid p_guid() { return present() ? guid() : MarketplaceGuid{}; }
    int32_t p_i32() { return present() ? static_cast<int32_t>(bits(32)) : 0; }
    uint64_t p_u64() { return present() ? bits(64) : 0; }
    std::string p_string() { return present() ? fstring() : std::string(); }
    uint8_t p_enum(int width, uint8_t count) {
        if (!present()) return 0;
        const auto value = bits(width);
        if (value >= count) throw std::invalid_argument("not a value the client's enum names");
        return static_cast<uint8_t>(value);
    }
    void finish() const {
        if (pos != end) throw std::invalid_argument("marketplace parameters: bits left over");
    }
};

template <typename Read>
auto read_all(const uint8_t* data, size_t end, size_t pos, Read&& read) -> std::optional<decltype(read(std::declval<Reader&>()))> {
    try {
        Reader in{data, end, pos};
        auto out = read(in);
        in.finish();
        return out;
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

// ---- writing ----

void put_guid(BunchWriter& out, const MarketplaceGuid& guid) {
    for (const auto word : guid) out.write_uint32(word);
}

void p_guid(RpcParameterWriter& w, const MarketplaceGuid& guid) {
    if (guid == MarketplaceGuid{}) w.skipped();
    else w.structure([&](BunchWriter& out) { put_guid(out, guid); });
}

void p_i32(RpcParameterWriter& w, int32_t value) {
    if (value == 0) w.skipped();
    else w.int32(value);
}

void p_u64(RpcParameterWriter& w, uint64_t value) {
    if (value == 0) w.skipped();
    else w.int64(value);
}

void p_string(RpcParameterWriter& w, const std::string& text) {
    if (text.empty()) w.skipped();
    else w.structure([&](BunchWriter& out) { ChatMessageCodec::write_fstring(out, text); });
}

void p_enum(RpcParameterWriter& w, uint8_t value, int width, uint8_t count) {
    if (value >= count) throw std::invalid_argument("marketplace: not a value the client's enum names");
    if (value == 0) w.skipped();
    else w.structure([&](BunchWriter& out) { out.write_bits(value, width); });
}

void put_item(BunchWriter& out, const std::optional<PlainItemWireState>& item) {
    if (!item) {
        out.write_bit(0);
        return;
    }
    const auto bits = ItemInstanceCodec::encode_plain(*item);  // its present bit first
    out.write_bit_range(bits.data(), 0, bits.bit_pos());
}

void put_currency(BunchWriter& out, const std::vector<MarketplaceCurrencyWire>& entries) {
    out.write_uint32(static_cast<uint32_t>(entries.size()));
    for (const auto& entry : entries) {
        out.write_uint64(entry.tier);
        out.write_uint64(entry.type_id);
        out.write_uint64(entry.value);
    }
}

void put_item_data(BunchWriter& out, const MarketplaceItemDataWire& item) {
    const auto status = static_cast<uint8_t>(item.status);
    if (status >= kStatusCount) throw std::invalid_argument("marketplace: not an EMarketplaceItemStatus");
    out.write_uint64(static_cast<uint64_t>(item.node));
    put_guid(out, item.seller);
    ChatMessageCodec::write_fstring(out, item.seller_name);
    put_guid(out, item.listing);
    put_item(out, item.item);
    ChatMessageCodec::write_fstring(out, item.item_name);
    put_currency(out, {{MarketplaceCodec::kMoneyTier, MarketplaceCodec::kCurrencyTierDefTypeId, item.price}});
    out.write_double(aoc::world::GameClock::to_client(item.issued));
    out.write_double(aoc::world::GameClock::to_client(item.expires));
    out.write_bits(status, MarketplaceCodec::kStatusBits);
}

MarketplaceItemDataWire read_item_data(Reader& in) {
    MarketplaceItemDataWire item;
    item.node = static_cast<int64_t>(in.bits(64));
    item.seller = in.guid();
    item.seller_name = in.fstring();
    item.listing = in.guid();
    item.item = in.item();
    item.item_name = in.fstring();
    item.price = in.money();
    item.issued = aoc::world::GameClock::from_client(in.f64());
    item.expires = aoc::world::GameClock::from_client(in.f64());
    const auto status = in.bits(MarketplaceCodec::kStatusBits);
    if (status >= kStatusCount) throw std::invalid_argument("not an EMarketplaceItemStatus");
    item.status = static_cast<MarketplaceItemStatus>(status);
    return item;
}

void put_header(BunchWriter& out, const MarketplaceHeaderWire& header) {
    out.write_uint64(static_cast<uint64_t>(header.node));
    put_guid(out, header.player);
    ChatMessageCodec::write_fstring(out, header.name);
    ChatMessageCodec::write_fstring(out, header.description);
    out.write_double(aoc::world::GameClock::to_client(header.issued));
    out.write_bit(header.city);
}

MarketplaceHeaderWire read_header(Reader& in) {
    MarketplaceHeaderWire header;
    header.node = static_cast<int64_t>(in.bits(64));
    header.player = in.guid();
    header.name = in.fstring();
    header.description = in.fstring();
    header.issued = aoc::world::GameClock::from_client(in.f64());
    header.city = in.bits(1) != 0;
    return header;
}

// An array parameter: an empty one is the default, a 0 bit (the emptied storefront, captured_marketplace_226_storefront_empty_f219).
template <typename Item, typename Put>
void p_array(RpcParameterWriter& w, const std::vector<Item>& items, Put&& put) {
    if (items.empty()) {
        w.skipped();
        return;
    }
    w.array(items, [&](BunchWriter& out, const Item& item) { put(out, item); });
}

// An array's count: each element is at least `min_bits`, so a count the bits left cannot hold is refused before anything is reserved.
size_t count(Reader& in, size_t min_bits) {
    const auto n = in.bits(16);
    if (n > (in.end - in.pos) / min_bits) throw std::invalid_argument("count past the end of the payload");
    return static_cast<size_t>(n);
}

// FMarketplaceItemData without its item and strings is 64 + 128 + 32 + 128 + 1 + 32 + 32 + 64 + 64 + 3 bits.
constexpr size_t kItemDataMinBits = 548;
// FMarketplaceHeader: 64 + 128 + 32 + 32 + 64 + 1.
constexpr size_t kHeaderMinBits = 321;

}  // namespace

// ---------------------------------------------------------------------------------------------- S>C writers --

BunchWriter MarketplaceCodec::open_parameters(const MarketplaceGuid& market, const std::optional<NodeTaxDetails>& taxes) {
    BunchWriter out(2048);
    RpcParameterWriter w(out);
    p_guid(w, market);
    if (taxes) NodeTaxCodec::write_details(out, *taxes);  // [1][u64 NodeGuid][i32 n]..., the 259's own writer
    else w.skipped();
    return out;
}

BunchWriter MarketplaceCodec::headers_parameters(const MarketplaceHeadersWire& headers) {
    if (headers.rarity >= kRarityCount) throw std::invalid_argument("marketplace: not an EItemRarity");
    BunchWriter out(2048);
    RpcParameterWriter w(out);
    if (headers.node == 0) w.skipped();
    else w.int64(static_cast<uint64_t>(headers.node));
    p_array(w, headers.headers, put_header);
    p_u64(w, headers.version);
    p_string(w, headers.search);
    p_enum(w, headers.rarity, kRarityBits, kRarityCount);
    w.boolean(headers.complete);
    return out;
}

BunchWriter MarketplaceCodec::data_parameters(const MarketplaceDataWire& data) {
    BunchWriter out(8192);
    RpcParameterWriter w(out);
    p_guid(w, data.player);
    p_array(w, data.items, put_item_data);
    return out;
}

BunchWriter MarketplaceCodec::registration_response_parameters(const std::optional<MarketplaceItemDataWire>& item,
                                                                MarketplaceResponse response) {
    BunchWriter out(4096);
    RpcParameterWriter w(out);
    if (item) w.structure([&](BunchWriter& leaves) { put_item_data(leaves, *item); });
    else w.skipped();
    p_enum(w, static_cast<uint8_t>(response), kResponseBits, kResponseCount);
    return out;
}

BunchWriter MarketplaceCodec::purchase_response_parameters(const MarketplaceGuid& listing, int32_t quantity,
                                                            MarketplaceResponse response) {
    BunchWriter out;
    RpcParameterWriter w(out);
    p_guid(w, listing);
    p_i32(w, quantity);
    p_enum(w, static_cast<uint8_t>(response), kResponseBits, kResponseCount);
    return out;
}

BunchWriter MarketplaceCodec::removal_response_parameters(const MarketplaceGuid& listing, MarketplaceResponse response) {
    BunchWriter out;
    RpcParameterWriter w(out);
    p_guid(w, listing);
    p_enum(w, static_cast<uint8_t>(response), kResponseBits, kResponseCount);
    return out;
}

BunchWriter MarketplaceCodec::header_update_response_parameters(const std::string& description, MarketplaceResponse response) {
    BunchWriter out;
    RpcParameterWriter w(out);
    p_string(w, description);
    p_enum(w, static_cast<uint8_t>(response), kResponseBits, kResponseCount);
    return out;
}

// ---------------------------------------------------------------------------------------------- C>S readers --

std::optional<MarketplaceDataRequestWire> MarketplaceCodec::read_data_request(const uint8_t* data, size_t end, size_t pos) {
    return read_all(data, end, pos, [](Reader& in) {
        MarketplaceDataRequestWire out;
        out.market = in.p_guid();
        out.player = in.p_guid();
        return out;
    });
}

std::optional<MarketplaceHeadersRequestWire> MarketplaceCodec::read_headers_request(const uint8_t* data, size_t end, size_t pos) {
    return read_all(data, end, pos, [](Reader& in) {
        MarketplaceHeadersRequestWire out;
        out.market = in.p_guid();
        out.version = in.p_u64();
        return out;
    });
}

std::optional<MarketplaceHeaderUpdateWire> MarketplaceCodec::read_header_update(const uint8_t* data, size_t end, size_t pos) {
    return read_all(data, end, pos, [](Reader& in) {
        MarketplaceHeaderUpdateWire out;
        out.market = in.p_guid();
        in.last_units = 0;
        out.description = in.p_string();
        out.description_units = static_cast<uint32_t>(in.last_units);
        return out;
    });
}

std::optional<MarketplacePurchaseWire> MarketplaceCodec::read_purchase(const uint8_t* data, size_t end, size_t pos) {
    return read_all(data, end, pos, [](Reader& in) {
        MarketplacePurchaseWire out;
        out.market = in.p_guid();
        out.listing = in.p_guid();
        out.quantity = in.p_i32();
        return out;
    });
}

std::optional<MarketplaceRegistrationWire> MarketplaceCodec::read_registration(const uint8_t* data, size_t end, size_t pos) {
    return read_all(data, end, pos, [](Reader& in) {
        MarketplaceRegistrationWire out;
        out.market = in.p_guid();
        if (in.present()) out.item = in.item();  // the parameter's bit, then FItemInstance's own present bit
        out.quantity = in.p_i32();
        if (in.present()) {
            out.price = in.currency();
            out.price_written = true;
        }
        return out;
    });
}

std::optional<MarketplaceRemovalWire> MarketplaceCodec::read_removal(const uint8_t* data, size_t end, size_t pos) {
    return read_all(data, end, pos, [](Reader& in) {
        MarketplaceRemovalWire out;
        out.market = in.p_guid();
        out.listing = in.p_guid();
        return out;
    });
}

std::optional<MarketplaceSearchWire> MarketplaceCodec::read_search(const uint8_t* data, size_t end, size_t pos) {
    return read_all(data, end, pos, [](Reader& in) {
        MarketplaceSearchWire out;
        out.market = in.p_guid();
        in.last_units = 0;
        out.search = in.p_string();
        out.search_units = static_cast<uint32_t>(in.last_units);
        out.rarity = in.p_enum(kRarityBits, kRarityCount);
        return out;
    });
}

// ---------------------------------------------------------------------------------- the other direction --

BunchWriter MarketplaceCodec::data_request_parameters(const MarketplaceDataRequestWire& request) {
    BunchWriter out;
    RpcParameterWriter w(out);
    p_guid(w, request.market);
    p_guid(w, request.player);
    return out;
}

BunchWriter MarketplaceCodec::headers_request_parameters(const MarketplaceHeadersRequestWire& request) {
    BunchWriter out;
    RpcParameterWriter w(out);
    p_guid(w, request.market);
    p_u64(w, request.version);
    return out;
}

BunchWriter MarketplaceCodec::header_update_parameters(const MarketplaceHeaderUpdateWire& request) {
    BunchWriter out;
    RpcParameterWriter w(out);
    p_guid(w, request.market);
    p_string(w, request.description);
    return out;
}

BunchWriter MarketplaceCodec::purchase_parameters(const MarketplacePurchaseWire& request) {
    BunchWriter out;
    RpcParameterWriter w(out);
    p_guid(w, request.market);
    p_guid(w, request.listing);
    p_i32(w, request.quantity);
    return out;
}

BunchWriter MarketplaceCodec::registration_parameters(const MarketplaceRegistrationWire& request) {
    BunchWriter out(2048);
    RpcParameterWriter w(out);
    p_guid(w, request.market);
    if (request.item) w.structure([&](BunchWriter& leaves) { put_item(leaves, request.item); });
    else w.skipped();
    p_i32(w, request.quantity);
    if (request.price_written) w.structure([&](BunchWriter& leaves) { put_currency(leaves, request.price); });
    else w.skipped();
    return out;
}

BunchWriter MarketplaceCodec::removal_parameters(const MarketplaceRemovalWire& request) {
    BunchWriter out;
    RpcParameterWriter w(out);
    p_guid(w, request.market);
    p_guid(w, request.listing);
    return out;
}

BunchWriter MarketplaceCodec::search_parameters(const MarketplaceSearchWire& request) {
    BunchWriter out;
    RpcParameterWriter w(out);
    p_guid(w, request.market);
    p_string(w, request.search);
    p_enum(w, request.rarity, kRarityBits, kRarityCount);
    return out;
}

std::optional<MarketplaceHeadersWire> MarketplaceCodec::read_headers(const uint8_t* data, size_t end, size_t pos) {
    return read_all(data, end, pos, [](Reader& in) {
        MarketplaceHeadersWire out;
        out.node = static_cast<int64_t>(in.p_u64());
        if (in.present()) {
            const auto n = count(in, kHeaderMinBits);
            for (size_t i = 0; i < n; ++i) out.headers.push_back(read_header(in));
        }
        out.version = in.p_u64();
        out.search = in.p_string();
        out.rarity = in.p_enum(kRarityBits, kRarityCount);
        out.complete = in.bits(1) != 0;
        return out;
    });
}

std::optional<MarketplaceDataWire> MarketplaceCodec::read_data(const uint8_t* data, size_t end, size_t pos) {
    return read_all(data, end, pos, [](Reader& in) {
        MarketplaceDataWire out;
        out.player = in.p_guid();
        if (in.present()) {
            const auto n = count(in, kItemDataMinBits);
            for (size_t i = 0; i < n; ++i) out.items.push_back(read_item_data(in));
        }
        return out;
    });
}

std::optional<MarketplaceRegistrationResponseWire> MarketplaceCodec::read_registration_response(const uint8_t* data, size_t end,
                                                                                                 size_t pos) {
    return read_all(data, end, pos, [](Reader& in) {
        MarketplaceRegistrationResponseWire out;
        if (in.present()) out.item = read_item_data(in);
        out.response = static_cast<MarketplaceResponse>(in.p_enum(kResponseBits, kResponseCount));
        return out;
    });
}

std::optional<MarketplacePurchaseResponseWire> MarketplaceCodec::read_purchase_response(const uint8_t* data, size_t end,
                                                                                         size_t pos) {
    return read_all(data, end, pos, [](Reader& in) {
        MarketplacePurchaseResponseWire out;
        out.listing = in.p_guid();
        out.quantity = in.p_i32();
        out.response = static_cast<MarketplaceResponse>(in.p_enum(kResponseBits, kResponseCount));
        return out;
    });
}

std::optional<MarketplaceRemovalResponseWire> MarketplaceCodec::read_removal_response(const uint8_t* data, size_t end, size_t pos) {
    return read_all(data, end, pos, [](Reader& in) {
        MarketplaceRemovalResponseWire out;
        out.listing = in.p_guid();
        out.response = static_cast<MarketplaceResponse>(in.p_enum(kResponseBits, kResponseCount));
        return out;
    });
}

std::optional<MarketplaceHeaderUpdateResponseWire> MarketplaceCodec::read_header_update_response(const uint8_t* data, size_t end,
                                                                                                  size_t pos) {
    return read_all(data, end, pos, [](Reader& in) {
        MarketplaceHeaderUpdateResponseWire out;
        out.description = in.p_string();
        out.response = static_cast<MarketplaceResponse>(in.p_enum(kResponseBits, kResponseCount));
        return out;
    });
}

std::optional<MarketplaceCodec::OpenWire> MarketplaceCodec::read_open(const uint8_t* data, size_t end, size_t pos) {
    try {
        Reader in{data, end, pos};
        OpenWire out;
        out.market = in.p_guid();
        if (in.pos >= end) return std::nullopt;
        if (ue5::read_bits_at(data, (end + 7) / 8, in.pos, 1) == 0) {
            in.bits(1);
            in.finish();
            return out;
        }
        auto taxes = NodeTaxCodec::read_set_tax_override(data, end, in.pos);  // the 918's reader: the same FNodeTaxDetails
        if (!taxes) return std::nullopt;
        out.taxes = std::move(*taxes);
        return out;
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

}  // namespace aoc::protocol::emit
