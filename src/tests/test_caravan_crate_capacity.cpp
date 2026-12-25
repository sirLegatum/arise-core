#undef NDEBUG
// Standalone zero-data unit tests for data-driven caravan crate storage capacity
// (`caravan_crate_dimensions`, `resize_crate_store`, `ItemDefinitionCatalog` / `items-tuning.json` stat lookup,
// `CaravanMaster::purchase` and `CaravanMaster::install` live grid resizing, and server wiring pins).
#include "features/caravans/data/stabled_vehicle.h"
#include "features/caravans/net/caravan_master.h"
#include "features/caravans/wire/caravan_cargo_codec.h"
#include "items/item_definition_catalog.h"
#include "protocol/emit/boats/stabled_vehicle_codec.h"
#include "protocol/emit/character_guid_codec.h"
#include "protocol/emit/guid_hex.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace {

using aoc::net::BasicCaravan;
using aoc::net::CaravanMaster;
using aoc::net::CaravanPartStatLookup;
using aoc::net::CrateStore;
using aoc::net::ICaravanMasterSink;
using aoc::net::StabledPart;
using aoc::net::StabledVehicle;
using aoc::net::VehicleMint;
using aoc::protocol::emit::BunchWriter;
using aoc::protocol::emit::CaravanCargoCodec;
using aoc::protocol::emit::CharacterGuidCodec;
using aoc::protocol::emit::FIntrepidNetworkGUID;
using aoc::protocol::emit::GuidHex;
using aoc::protocol::emit::StabledVehicleCodec;

constexpr uint64_t kCaravanBasic = BasicCaravan::kRecord;
constexpr uint64_t kMade = 639000000000000000ULL;
constexpr uint64_t kWinstead = 0x62d024b45678ULL;
constexpr uint8_t kChassisSlot = static_cast<uint8_t>(aoc::protocol::emit::CaravanSlot::Chassis);
constexpr uint8_t kCarriageSlot = static_cast<uint8_t>(aoc::protocol::emit::CaravanSlot::Carriage);

void check(bool ok, const std::string& what) {
    if (ok) return;
    std::fprintf(stderr, "test_caravan_crate_capacity: FAILED: %s\n", what.c_str());
    std::exit(1);
}

std::string id_of(uint32_t seed) {
    return GuidHex::format({0x10000000u + seed, 0x20000000u + seed, 0x30000000u + seed, 0x40000000u + seed});
}

std::array<uint32_t, 4> words_of(uint32_t seed) {
    return *CharacterGuidCodec::parse(id_of(seed));
}

std::vector<uint8_t> bits_of(const BunchWriter& writer) {
    std::vector<uint8_t> out;
    out.reserve(writer.bit_pos());
    const auto& bytes = writer.bytes();
    for (size_t i = 0; i < writer.bit_pos(); ++i)
        out.push_back(static_cast<uint8_t>((bytes[i / 8] >> (i % 8)) & 1u));
    return out;
}

std::string read_source(const std::filesystem::path& rel_path) {
    const auto full = std::filesystem::path(AOC_REPO_ROOT) / rel_path;
    std::ifstream input(full, std::ios::binary);
    check(static_cast<bool>(input), "cannot read " + full.string());
    std::ostringstream contents;
    contents << input.rdbuf();
    auto text = contents.str();
    text.erase(std::remove(text.begin(), text.end(), '\r'), text.end());
    return text;
}

std::string_view between(std::string_view source, std::string_view first, std::string_view last) {
    const auto begin = source.find(first);
    check(begin != std::string_view::npos, std::string("marker not found: ") + std::string(first));
    const auto end = source.find(last, begin + first.size());
    check(end != std::string_view::npos, std::string("end marker not found: ") + std::string(last));
    return source.substr(begin, end - begin);
}

bool has(std::string_view haystack, std::string_view needle) {
    return haystack.find(needle) != std::string_view::npos;
}

std::vector<StabledPart> make_parts(uint64_t chassis_id, uint32_t chassis_quality, uint64_t carriage_id,
                                    uint32_t carriage_quality, bool install_non_base = true) {
    uint32_t next_seed = 1;
    auto parts = *VehicleMint::basic_caravan_parts([&]() { return id_of(next_seed++); }, kMade);
    if (install_non_base) {
        StabledPart chassis;
        chassis.slot = kChassisSlot;
        chassis.base = false;
        chassis.item.id = id_of(100);
        chassis.item.variant = {chassis_id, 0};
        chassis.item.quantity = 1;
        chassis.item.creation = aoc::items::ItemCreationState{chassis_quality, 0.0f, kMade};
        parts.push_back(std::move(chassis));

        StabledPart carriage;
        carriage.slot = kCarriageSlot;
        carriage.base = false;
        carriage.item.id = id_of(101);
        carriage.item.variant = {carriage_id, 0};
        carriage.item.quantity = 1;
        carriage.item.creation = aoc::items::ItemCreationState{carriage_quality, 0.0f, kMade};
        parts.push_back(std::move(carriage));
    }
    return parts;
}

// ---- (1) Pure dimension resolution & catalog / items-tuning integration ----

void test_caravan_crate_dimensions() {
    constexpr uint64_t kBraidwoodChassis = 0x5429e6df3566000bULL;
    constexpr uint64_t kBraidwoodCarriage = 0x5429e6df34560006ULL;
    constexpr uint64_t kDevMassiveChassis = 0x5429e761985100a5ULL;
    constexpr uint64_t kDevMassiveCarriage = 0x5429e761984d00a4ULL;
    constexpr uint64_t kCustomChassis = 0x5429e99900010001ULL;
    constexpr uint64_t kCustomCarriage = 0x5429e99900010002ULL;
    const auto grid = [](uint16_t w, uint16_t h) { return std::pair<uint16_t, uint16_t>{w, h}; };

    // Non-Basic templates always return {0, 0} even when part_stat returns positive values.
    {
        const auto parts = make_parts(kCustomChassis, 71, kCustomCarriage, 71);
        const auto dims = aoc::net::caravan_crate_dimensions(
            kCaravanBasic + 1, parts, [](uint64_t, uint32_t, uint64_t) -> std::optional<double> { return 8.0; });
        check(dims == grid(0, 0), "unknown template returns 0x0 even with part_stat");
    }

    // Static fallback when part_stat is omitted or returns std::nullopt.
    {
        const auto basic = make_parts(0, 1, 0, 1, false);
        check(aoc::net::caravan_crate_dimensions(kCaravanBasic, basic) == grid(3, 1), "basic caravan fallback is 3x1");
        const auto braidwood = make_parts(kBraidwoodChassis, 1, kBraidwoodCarriage, 1);
        check(aoc::net::caravan_crate_dimensions(kCaravanBasic, braidwood) == grid(4, 2),
              "known upgraded chassis/carriage fallback is 4x2");
        const auto unknown = make_parts(kCustomChassis, 71, kCustomCarriage, 71);
        check(aoc::net::caravan_crate_dimensions(kCaravanBasic, unknown) == grid(3, 1),
              "unknown parts without part_stat fall back to 3x1");
        const auto null_lookup = [](uint64_t, uint32_t, uint64_t) -> std::optional<double> { return std::nullopt; };
        check(aoc::net::caravan_crate_dimensions(kCaravanBasic, braidwood, null_lookup) == grid(4, 2),
              "nullopt part_stat falls back to static table");

        constexpr std::array<uint32_t, 6> kQualities = {1, 6, 16, 31, 51, 71};
        constexpr std::array<uint16_t, 6> kDevWidths = {3, 4, 6, 8, 9, 10};
        constexpr std::array<uint16_t, 6> kDevHeights = {1, 4, 7, 10, 13, 16};
        for (size_t tier = 0; tier < kQualities.size(); ++tier) {
            const auto dev = make_parts(kDevMassiveChassis, kQualities[tier], kDevMassiveCarriage, kQualities[tier]);
            check(aoc::net::caravan_crate_dimensions(kCaravanBasic, dev) == grid(kDevWidths[tier], kDevHeights[tier]),
                  "DevMassive fallback matches rarity tier " + std::to_string(tier));
        }
    }

    // Dynamic item-type + quality scaling across all 6 rarities, including previously-unknown item IDs.
    {
        const auto lookup = [&](uint64_t item_id, uint32_t quality, uint64_t stat_id) -> std::optional<double> {
            const uint8_t tier = aoc::items::rarity_tier_of_quality(quality);
            if (item_id == kCustomChassis && stat_id == aoc::net::kCaravanCapacityWidthStat)
                return static_cast<double>(3 + tier);
            if (item_id == kCustomCarriage && stat_id == aoc::net::kCaravanCapacityHeightStat)
                return static_cast<double>(1 + tier);
            return std::nullopt;
        };
        constexpr std::array<uint32_t, 6> kQualities = {1, 6, 16, 31, 51, 71};
        for (size_t tier = 0; tier < kQualities.size(); ++tier) {
            const auto parts = make_parts(kCustomChassis, kQualities[tier], kCustomCarriage, kQualities[tier]);
            check(aoc::net::caravan_crate_dimensions(kCaravanBasic, parts, lookup) ==
                      grid(static_cast<uint16_t>(3 + tier), static_cast<uint16_t>(1 + tier)),
                  "dynamic part_stat scales custom parts at rarity tier " + std::to_string(tier));
        }
        uint32_t seen_quality = 0;
        const auto zero_q = make_parts(kCustomChassis, 0, kCustomCarriage, 0);
        const auto dims = aoc::net::caravan_crate_dimensions(
            kCaravanBasic, zero_q, [&](uint64_t, uint32_t q, uint64_t) -> std::optional<double> {
                seen_quality = q;
                return 5.0;
            });
        check(seen_quality == 1 && dims == grid(5, 5), "quality 0 normalizes to 1 when querying part_stat");
    }

    // Rounding, floor >= 1, invalid/non-finite fallback, and 32767 total-slot cap.
    {
        const auto braidwood = make_parts(kBraidwoodChassis, 16, kBraidwoodCarriage, 16);
        check(aoc::net::caravan_crate_dimensions(
                  kCaravanBasic, braidwood,
                  [](uint64_t, uint32_t, uint64_t stat_id) -> std::optional<double> {
                      return stat_id == aoc::net::kCaravanCapacityWidthStat ? 3.4 : 3.5;
                  }) == grid(3, 4),
              "fractional stats round to nearest integer (3.4 -> 3, 3.5 -> 4)");
        check(aoc::net::caravan_crate_dimensions(
                  kCaravanBasic, braidwood,
                  [](uint64_t, uint32_t, uint64_t) -> std::optional<double> { return 0.2; }) == grid(1, 1),
              "tiny positive stat floors safely at 1 rather than 0");
        for (const double bad : {0.0, -3.0, std::numeric_limits<double>::quiet_NaN(),
                                 std::numeric_limits<double>::infinity(), -std::numeric_limits<double>::infinity()}) {
            check(aoc::net::caravan_crate_dimensions(
                      kCaravanBasic, braidwood,
                      [bad](uint64_t, uint32_t, uint64_t) -> std::optional<double> { return bad; }) == grid(4, 2),
                  "invalid/non-positive/non-finite stat falls back cleanly");
        }
        const auto capped = aoc::net::caravan_crate_dimensions(
            kCaravanBasic, braidwood,
            [](uint64_t, uint32_t, uint64_t stat_id) -> std::optional<double> {
                return stat_id == aoc::net::kCaravanCapacityWidthStat ? 300.0 : 200.0;
            });
        check(capped == grid(300, 109) &&
                  static_cast<size_t>(capped.first) * static_cast<size_t>(capped.second) <= aoc::net::kMaxCaravanCrateSlots,
              "width * height > 32767 clamps height so total slots <= 32767");
        const auto huge = aoc::net::caravan_crate_dimensions(
            kCaravanBasic, braidwood,
            [](uint64_t, uint32_t, uint64_t) -> std::optional<double> { return 1e18; });
        check(huge == grid(static_cast<uint16_t>(aoc::net::kMaxCaravanCrateSlots), 1),
              "huge finite stat values clamp cleanly without integer overflow");
        CrateStore store = CrateStore::of_size(3, 1);
        check(!aoc::net::resize_crate_store(store, 300, 200) && store.width == 3 && store.height == 1,
              "resize_crate_store refuses grids exceeding kMaxCaravanCrateSlots without modifying the store");
    }

    // End-to-end integration with ItemDefinitionCatalog::stat_value and set_item_stats (items-tuning.json overrides).
    {
        const nlohmann::json doc = {
            {"items",
             {{{"item_id", "0x5429e99900010001"},
               {"default_quality", 1},
               {"rarity_min", 0},
               {"rarity_max", 5},
               {"quality_thresholds", {1, 5, 6, 15, 16, 30, 31, 50, 51, 70, 71, 100, 101}},
               {"stats",
                {{{"stat_id", "0x5429e4d4e6080001"},
                  {"rarity_min_max", {3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 8, 8}}}}}},
              {{"item_id", "0x5429e99900010002"},
               {"default_quality", 1},
               {"rarity_min", 0},
               {"rarity_max", 5},
               {"quality_thresholds", {1, 5, 6, 15, 16, 30, 31, 50, 51, 70, 71, 100, 101}},
               {"stats",
                {{{"stat_id", "0x5429e4d4e5e90000"},
                  {"rarity_min_max", {1, 1, 2, 2, 2, 2, 3, 3, 4, 4, 5, 5, 5, 5}}}}}}}}};
        auto catalog = aoc::items::ItemDefinitionCatalog::from_json(doc);
        const CaravanPartStatLookup catalog_lookup = [&](uint64_t id, uint32_t quality,
                                                         uint64_t stat_id) -> std::optional<double> {
            if (!catalog.all().contains(id)) return std::nullopt;
            if (const auto value = catalog.stat_value(id, stat_id, quality > 0 ? quality : 1u))
                return static_cast<double>(*value);
            return std::nullopt;
        };
        check(aoc::net::caravan_crate_dimensions(kCaravanBasic, make_parts(kCustomChassis, 1, kCustomCarriage, 1),
                                                 catalog_lookup) == grid(3, 1),
              "catalog Common custom chassis/carriage yields 3x1");
        check(aoc::net::caravan_crate_dimensions(kCaravanBasic, make_parts(kCustomChassis, 16, kCustomCarriage, 31),
                                                 catalog_lookup) == grid(5, 3),
              "catalog Rare chassis + Heroic carriage yields 5x3");
        check(aoc::net::caravan_crate_dimensions(kCaravanBasic, make_parts(kCustomChassis, 71, kCustomCarriage, 71),
                                                 catalog_lookup) == grid(8, 5),
              "catalog Legendary custom chassis/carriage yields 8x5");

        check(catalog.set_item_stats(
                  kCustomChassis,
                  {{aoc::net::kCaravanCapacityWidthStat, {4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 10, 10, 10, 10}}}),
              "set_item_stats overrides Caravan_CapacityWidth");
        check(aoc::net::caravan_crate_dimensions(kCaravanBasic, make_parts(kCustomChassis, 71, kCustomCarriage, 71),
                                                 catalog_lookup) == grid(10, 5),
              "tuning override immediately changes Legendary grid to 10x5");

        // Item absent from catalog falls back cleanly without throwing.
        check(aoc::net::caravan_crate_dimensions(kCaravanBasic, make_parts(kBraidwoodChassis, 1, kBraidwoodCarriage, 1),
                                                 catalog_lookup) == grid(4, 2),
              "item missing from catalog falls back cleanly to static table");
    }
}

// ---- (2) CaravanMaster purchase & component install (695 -> 217 + 108) ----

struct RecordingSink final : ICaravanMasterSink {
    struct Event {
        enum class Kind { ControllerRpc, Offer, Purchase, Wallet, Callout, Create, OwnerInfo, PawnRpc, ItemRemoved, InstallPart };
        Kind kind{};
        uint32_t field = 0;
        FIntrepidNetworkGUID container{};
        BunchWriter parameters;
    };

    std::vector<Event> events;
    std::optional<std::vector<StabledVehicle>> stored = std::vector<StabledVehicle>{};
    std::optional<uint64_t> wallet = 10000;
    uint32_t next_id_seed = 0x500;
    uint64_t next_block_base = 0x10000;
    std::map<std::string, aoc::protocol::PlayerNetGuidBlock> blocks;
    std::map<std::string, InstallCandidate> install_items;
    std::map<std::tuple<uint64_t, uint32_t, uint64_t>, double> part_stats_by_quality;
    uint32_t installs = 0;

    bool controller_rpc(const std::string&, uint32_t field, const BunchWriter& parameters) override {
        events.push_back(Event{Event::Kind::ControllerRpc, field, {}, parameters});
        return true;
    }
    bool offer_storage(const std::string&, uint64_t) override {
        events.push_back(Event{Event::Kind::Offer, 0, {}, BunchWriter()});
        return true;
    }
    std::optional<Owner> player(const std::string&) override {
        return Owner{id_of(1), words_of(1), "Tester"};
    }
    std::optional<std::vector<StabledVehicle>> vehicles(const std::string&) override { return stored; }
    std::optional<uint64_t> copper(const std::string&) override { return wallet; }
    uint32_t vehicles_per_node() override { return 16; }
    std::string random_instance_id() override { return id_of(next_id_seed++); }
    uint64_t now_ticks() override { return kMade; }
    Bought purchase(const std::string&, const StabledVehicle& vehicle, uint64_t price) override {
        events.push_back(Event{Event::Kind::Purchase, 0, {}, BunchWriter()});
        if (stored) stored->push_back(vehicle);
        if (wallet && *wallet >= price) *wallet -= price;
        return Bought::Done;
    }
    bool send_wallet(const std::string&) override {
        events.push_back(Event{Event::Kind::Wallet, 0, {}, BunchWriter()});
        return true;
    }
    bool callout(const std::string&, const std::string&) override {
        events.push_back(Event{Event::Kind::Callout, 0, {}, BunchWriter()});
        return true;
    }
    aoc::protocol::PlayerNetGuidBlock allocate_block(const std::string& key) override {
        auto& block = blocks[key];
        if (!block.base) {
            block.base = next_block_base;
            next_block_base += 256;
        }
        return block;
    }
    void release_block(const std::string&) override {}
    bool create_container(const std::string&, const FIntrepidNetworkGUID& container,
                          const std::array<uint32_t, 4>&) override {
        events.push_back(Event{Event::Kind::Create, 0, container, BunchWriter()});
        return true;
    }
    bool owner_info_block(const std::string&, const BunchWriter& properties) override {
        events.push_back(Event{Event::Kind::OwnerInfo, 0, {}, properties});
        return true;
    }
    bool pawn_rpc(const std::string&, uint32_t field, const BunchWriter& parameters) override {
        events.push_back(Event{Event::Kind::PawnRpc, field, {}, parameters});
        return true;
    }
    bool backpack_has_room(const std::string&) override { return true; }
    Launched launch(const std::string&, const std::string&, uint64_t, const DeployItem&) override { return {}; }
    bool item_added(const std::string&, const aoc::items::InventorySnapshot&,
                    const aoc::items::InventorySnapshot&) override {
        return true;
    }
    bool owner_info_block_with_wallet(const std::string&, const BunchWriter&) override { return true; }
    bool destroy_container(const std::string&, const FIntrepidNetworkGUID&) override { return true; }
    bool launch_node(const std::string&, uint64_t) override { return true; }
    Reset reset_vehicles(const std::string&, const std::vector<std::string>&) override { return {}; }
    bool take_down_wagon(const std::string&, const std::array<uint32_t, 4>&) override { return false; }
    bool drop_deployable(const std::string&) override { return false; }
    bool item_removed(const std::string&, const aoc::items::InventorySnapshot&,
                      const aoc::items::InventorySnapshot&) override {
        events.push_back(Event{Event::Kind::ItemRemoved, 0, {}, BunchWriter()});
        return true;
    }
    std::optional<InstallCandidate> inspect_install_item(const std::string&, const std::string& item_guid) override {
        const auto found = install_items.find(item_guid);
        return found == install_items.end() ? std::nullopt : std::optional<InstallCandidate>(found->second);
    }
    std::optional<double> part_stat(uint64_t item_id, uint32_t quality, uint64_t stat_id) override {
        const auto found = part_stats_by_quality.find({item_id, quality, stat_id});
        return found == part_stats_by_quality.end() ? std::nullopt : std::optional<double>(found->second);
    }
    InstalledPart install_part(const std::string&, const std::string& vehicle_guid,
                               const std::vector<StabledPart>& parts, uint16_t width, uint16_t height,
                               const std::string& item_guid) override {
        events.push_back(Event{Event::Kind::InstallPart, 0, {}, BunchWriter()});
        ++installs;
        InstalledPart out;
        out.done = true;
        if (const auto item = install_items.find(item_guid); item != install_items.end()) {
            out.before.backpack.emplace(3, item->second.item);
            install_items.erase(item);
        }
        if (stored) {
            for (auto& vehicle : *stored) {
                if (vehicle.guid == vehicle_guid) {
                    vehicle.parts = parts;
                    aoc::net::resize_crate_store(vehicle.crates, width, height);
                }
            }
        }
        return out;
    }

    std::string kinds() const {
        std::string out;
        for (const auto& e : events) {
            switch (e.kind) {
            case Event::Kind::ControllerRpc: out.push_back(e.field == 217 ? 'r' : 'c'); break;
            case Event::Kind::Offer: out.push_back('o'); break;
            case Event::Kind::Purchase: out.push_back('P'); break;
            case Event::Kind::Wallet: out.push_back('W'); break;
            case Event::Kind::Callout: out.push_back('T'); break;
            case Event::Kind::Create: out.push_back('C'); break;
            case Event::Kind::OwnerInfo: out.push_back('I'); break;
            case Event::Kind::PawnRpc: out.push_back('S'); break;
            case Event::Kind::ItemRemoved: out.push_back('V'); break;
            case Event::Kind::InstallPart: out.push_back('M'); break;
            }
        }
        return out;
    }
};

void test_caravan_master_purchase_and_install() {
    constexpr uint64_t kMythrilChassis = 0x5429e99900020001ULL;
    constexpr uint64_t kMythrilCarriage = 0x5429e99900020002ULL;

    // 1) Purchase respects part_stat overrides on base parts immediately.
    {
        RecordingSink sink;
        CaravanMaster caravans(sink);
        check(caravans.open_window("a", kWinstead), "open_window succeeds");
        sink.events.clear();
        for (const auto& base : BasicCaravan::kParts) {
            if (base.slot == aoc::protocol::emit::CaravanSlot::Chassis)
                sink.part_stats_by_quality[{base.record, 1u, aoc::net::kCaravanCapacityWidthStat}] = 5.0;
            if (base.slot == aoc::protocol::emit::CaravanSlot::Carriage)
                sink.part_stats_by_quality[{base.record, 1u, aoc::net::kCaravanCapacityHeightStat}] = 2.0;
        }
        check(caravans.purchase("a", StabledVehicleCodec::Purchase{kCaravanBasic, StabledVehicle::kCaravan}),
              "purchase handled");
        check(sink.stored && sink.stored->size() == 1, "purchased vehicle stored");
        check(sink.stored->at(0).crates.width == 5 && sink.stored->at(0).crates.height == 2,
              "purchased caravan inherits tuned base part dimensions (5x2)");
    }

    // 2) Install resizes dynamically by item type + quality, emits 108 + 217, and blocks downgrade with StorageNotEmpty.
    {
        RecordingSink sink;
        CaravanMaster caravans(sink);
        auto v = *VehicleMint::basic_caravan([k = 0x200u]() mutable { return id_of(k++); }, kMade, kWinstead);
        const auto v_words = *CharacterGuidCodec::parse(v.guid);
        sink.stored = std::vector<StabledVehicle>{v};
        check(caravans.open_window("a", kWinstead), "open_window succeeds");
        sink.events.clear();
        check(caravans.fetch_inventories("a", kWinstead), "container created on pawn via 157");
        check(!sink.events.empty() && sink.events[0].kind == RecordingSink::Event::Kind::Create,
              "first event after 157 creates container");
        const auto container = sink.events[0].container;
        sink.events.clear();

        sink.part_stats_by_quality[{kMythrilChassis, 1u, aoc::net::kCaravanCapacityWidthStat}] = 3.0;
        sink.part_stats_by_quality[{kMythrilChassis, 71u, aoc::net::kCaravanCapacityWidthStat}] = 6.0;
        sink.part_stats_by_quality[{kMythrilCarriage, 51u, aoc::net::kCaravanCapacityHeightStat}] = 3.0;

        const auto make_candidate = [](uint32_t seed, uint64_t item_id, uint32_t quality, uint8_t slot) {
            ICaravanMasterSink::InstallCandidate c;
            c.item.id = id_of(seed);
            c.item.variant = {item_id, 0};
            c.item.creation = aoc::items::ItemCreationState{quality, 0.0f, kMade};
            c.item.quantity = 1;
            c.equip_slots = {slot};
            c.display_name = "MythrilPart";
            return c;
        };

        // Legendary unknown-ID Chassis (quality 71 -> width 6): 3x1 -> 6x1.
        sink.install_items[id_of(0x810)] = make_candidate(0x810, kMythrilChassis, 71u, kChassisSlot);
        check(caravans.install("a", {v_words, words_of(0x810), kChassisSlot}), "Legendary chassis install handled");
        check(sink.kinds() == "MVScr" && sink.installs == 1, "Legendary chassis emits M,V,S(108),c(235),r(217): got " + sink.kinds());
        check(sink.stored->at(0).crates.width == 6 && sink.stored->at(0).crates.height == 1, "grid resized to 6x1");
        check(bits_of(sink.events[2].parameters) ==
                  bits_of(CaravanCargoCodec::storage_payload(container, sink.stored->at(0).crates)),
              "108 carries resized 6x1 storage payload");
        check(bits_of(sink.events.back().parameters) ==
                  bits_of(StabledVehicleCodec::install_response(v_words, true, 6, 1)),
              "217 carries 6x1 and bSuccess=true");
        sink.events.clear();

        // Epic unknown-ID Carriage (quality 51 -> height 3): 6x1 -> 6x3.
        sink.install_items[id_of(0x811)] = make_candidate(0x811, kMythrilCarriage, 51u, kCarriageSlot);
        check(caravans.install("a", {v_words, words_of(0x811), kCarriageSlot}), "Epic carriage install handled");
        check(sink.kinds() == "MVScr" && sink.installs == 2, "Epic carriage emits M,V,S(108),c(235),r(217): got " + sink.kinds());
        check(sink.stored->at(0).crates.width == 6 && sink.stored->at(0).crates.height == 3, "grid resized to 6x3");
        check(bits_of(sink.events[2].parameters) ==
                  bits_of(CaravanCargoCodec::storage_payload(container, sink.stored->at(0).crates)),
              "108 carries resized 6x3 storage payload");
        check(bits_of(sink.events.back().parameters) ==
                  bits_of(StabledVehicleCodec::install_response(v_words, true, 6, 3)),
              "217 carries 6x3 and bSuccess=true");
        sink.events.clear();

        // Crate in slot 10 (>= 3 * 3 = 9) blocks downgrading Chassis to Common (width 3).
        aoc::items::ItemInstance crate;
        crate.id = id_of(0x901);
        crate.variant = {0x5429e4da02f00001ULL, 0};
        crate.quantity = 1;
        sink.stored->at(0).crates.slots[10] = crate;
        sink.install_items[id_of(0x812)] = make_candidate(0x812, kMythrilChassis, 1u, kChassisSlot);
        check(caravans.install("a", {v_words, words_of(0x812), kChassisSlot}), "rarity downgrade install handled");
        check(sink.kinds() == "Tr" && sink.installs == 2 &&
                  sink.stored->at(0).crates.width == 6 && sink.stored->at(0).crates.height == 3,
              "crate in slot 10 blocks downgrading from 6x3 to 3x3");
        sink.events.clear();

        // Clearing slot 10 allows the Common downgrade -> 3x3.
        sink.stored->at(0).crates.slots[10].reset();
        check(caravans.install("a", {v_words, words_of(0x812), kChassisSlot}),
              "rarity downgrade after clearing cargo handled");
        check(sink.kinds() == "MVScr" && sink.installs == 3 &&
                  sink.stored->at(0).crates.width == 3 && sink.stored->at(0).crates.height == 3,
              "clearing cargo allows downgrading chassis to Common 3x3");
        check(bits_of(sink.events.back().parameters) ==
                  bits_of(StabledVehicleCodec::install_response(v_words, true, 3, 3)),
              "217 carries shrunk 3x3 and bSuccess=true");
    }
}

// ---- (3) Source-wiring pins (GameServer & CaravanService) ----

void test_server_wiring_pins() {
    const auto server = read_source("src/net/game_server/game_server.cpp");
    const auto ctor = between(server, "GameServer::GameServer(Config config)",
                              "const aoc::players::ConnectionProfile& GameServer::profile_locked(");
    check(has(ctor, "stored_.set_caravan_part_stat_lookup(") &&
              has(ctor, "return caravan_part_stat(item_id, quality, stat_id);"),
          "GameServer constructor wires caravan_part_stat into stored_ before any vehicle DB read");

    const auto relic_delivery = between(server, "aoc::net::CaravanRelicDelivery GameServer::deliver_caravan_relics(",
                                        "std::optional<aoc::items::InventorySnapshot> GameServer::reconcile_relic_inventory(");
    check(has(relic_delivery, "StabledVehicleStore cargo_store(config_.require_database(), part_stat);") &&
              has(relic_delivery, "request.expected, after, {}, part_stat);"),
          "deliver_caravan_relics forwards part_stat to both cargo_store and transfer_from_caravan");

    const auto gs_master = read_source("src/net/game_server/caravan_master.cpp");
    const auto part_stat_fn = between(gs_master, "std::optional<double> GameServer::caravan_part_stat(", "\n}\n");
    check(has(part_stat_fn, "definitions.all().contains(item_id)") && has(part_stat_fn, "catch (const std::exception&)"),
          "GameServer::caravan_part_stat guards against missing item definitions without throwing");

    const auto service = read_source("src/features/caravans/net/caravan_service.cpp");
    const auto spawn_fn = between(service, "CaravanService::Spawned CaravanService::spawn(", "\n}\n");
    check(has(spawn_fn, "caravan_crate_dimensions(") && has(spawn_fn, "sink_.part_stat("),
          "CaravanService::spawn sizes initial crates via caravan_crate_dimensions and sink_.part_stat");
}

}  // namespace

int main() {
    test_caravan_crate_dimensions();
    test_caravan_master_purchase_and_install();
    test_server_wiring_pins();
    std::printf("test_caravan_crate_capacity: all checks passed\n");
    return 0;
}
