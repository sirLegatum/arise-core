#pragma once
// ============================================================================
//  features/caravans/data/stabled_vehicle.h
//
//  A stabled vehicle: a record on a character (docs/caravans-master.md C, docs/persistence.md "Stabled vehicles") -- what the Caravan Master sells and its window lists
//  (FStabledVehicleClientData, client type layout), and what a harbour will sell a ship as. It is a plain value, as CrateStore is: the rules are the
//  Caravan Master's (features/caravans/net/caravan_master.h) and the rows are StabledVehicleStore's (features/caravans/storage/stabled_vehicle_store.h).
//
//  What it holds is what slices 2 to 4 of the Caravan Master write and read: the guid, the type, the template, the node it is stabled at, its state, the deploy item
//  while it is WaitingDeploy and not yet placed (the launch writes it, the placement takes it away), where a PLACED deployable stands and when its wagon is due (slice 4: state
//  WaitingDeploy, no deploy item, `placed`), where an ACTIVE vehicle is parked and its mode (slice 4: the wagon that stays in the world across a relog and a restart, `parked`), the
//  second it was bought, its parts, and the crate store (`crates`: the template's grid, empty at a mint and filled by StabledVehicleStore from the rows of `item.stabled_vehicle_crates` -- slice 5 part 2;
//  it is the store a wagon stands with, and the one the Caravan Master's window shows).
//
//  THE PARTS ARE MINTED BY ONE FUNCTION (`VehicleMint::basic_caravan_parts`), which a purchase and the GM's `!caravan` wagon (CaravanService::spawn) both call: the six
//  base parts of a Caravan_Basic, each an item instance with a guid of its own and the second it was made, in the order retail's 235 lists them. The parts keep their
//  guids from the purchase to the wagon's open (docs/caravans-master.md A.3: the same six guids and times are inside the wagon that opens 118 s later).
// ============================================================================
#include "features/caravans/data/basic_caravan.h"
#include "features/caravans/data/crate_store.h"
#include "items/inventory.h"
#include "items/item_rarity.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace aoc::net {

/// Where a PLACED deployable stands and when its wagon is due (`deploy_x/y/z/yaw_deg`, `deploy_due_at`, migration 49): the placement of the deploy item, which the server keeps so that
/// the construction pile can be shown again after a relog or a restart and the wagon opens when it is due whether or not its owner is connected (docs/caravans-master.md C.8).
struct DeployedAt {
    /// TargetTransform's translation, centimetres -- the FLOOR the player put the deployable on -- and its yaw in degrees, in [0, 360).
    double x_cm = 0, y_cm = 0, z_cm = 0, yaw_deg = 0;
    /// When the wagon opens, in seconds of the SYNCHRONIZED clock (GameServer::synchronized_seconds: Unix time less the game clock's epoch, the clock every cooldown, effect and
    /// ActivationTime is on), stored as the column's timestamptz exactly as the gatherable spawns' timers are (docs/persistence.md): the placement's own second plus 118.
    double due_at = 0;

    bool operator==(const DeployedAt&) const = default;
};

/// Where an ACTIVE vehicle stands (`parked_x/y/z/yaw_deg`, `vehicle_mode`, migration 49): a vehicle in the world stays there across a relog and a restart (the user's rule of
/// 2026-10-03, docs/caravans-master.md C.8) and is saved at every settled change -- its birth, the end of a ride, a teleport, the end of a conversion, an Unstuck.
struct ParkedAt {
    /// The column's own numbering (migration 49: `check (vehicle_mode in (1, 2))`): 1 a wagon on the ground, 2 a raft (a raft stays a raft) -- NOT EVehicleMode's, which is Ground 2 and Water 3;
    /// CaravanService translates between the two in one pair of functions (`parked_mode_of`, `vehicle_mode_of`). The construction (15 s) is never stored: a restart in the middle of one finds
    /// the vehicle in the mode it started from.
    static constexpr uint8_t kGround = 1, kRaft = 2;

    double x_cm = 0, y_cm = 0, z_cm = 0, yaw_deg = 0;
    uint8_t mode = kGround;

    bool operator==(const ParkedAt&) const = default;
};

/// One part of a stabled vehicle: an item instance in a slot of the vehicle (FCaravanComponentInstance: the slot, the item, `bIsBaseComponent`).
struct StabledPart {
    /// EEquipSlot (client type layout): 42 Chassis, 43 Carriage, 44 Wheels, 45 BeastOfBurden, 46 Harness, 47 Armor for a Caravan_Basic. Seven bits on the wire.
    uint8_t slot = 0;
    /// The vehicle's own part of that slot (all six of a bought caravan are); a part installed later (695, never captured) is not.
    bool base = true;
    /// The instance: its guid (32 hex digits), record, quantity and creation state (quality, durability, the second it was made).
    aoc::items::ItemInstance item;

    bool operator==(const StabledPart&) const = default;
};

struct StabledVehicle {
    /// EAoCStabledVehicleType (client type layout): the table's check names these two.
    static constexpr uint8_t kCaravan = 1, kBoat = 2;
    /// EAoCCaravanState (client type layout), the values this server reads or writes: a bought vehicle is Stabled, one that is launched waits to be
    /// placed (WaitingDeploy: the Caravan Master's launch, docs/caravans-master.md A.4) and is Active at the end, and a Destroyed one holds no slot. (The table's check
    /// allows 1 to 7.)
    static constexpr uint8_t kStabled = 1, kWaitingDeploy = 2, kActive = 3, kDestroyed = 5;

    /// StabledVehicleGuid: 32 hex digits, CharacterGuidCodec::parse's form.
    std::string guid;
    uint8_t type = kCaravan;
    /// BaseCaravanRecordId: the template (Caravan_Basic 0x5429e4f1fd0e05c0).
    uint64_t template_id = 0;
    /// StabledNode: the node record the vehicle is stabled at; 0 for a vehicle a GM made. While it is WaitingDeploy it is also the node the controller's CaravanLaunchNode
    /// names (docs/caravans-master.md A.4 row 9).
    uint64_t stabled_node = 0;
    uint8_t state = kStabled;
    /// The instance id of the Caravan_Spawn_Item in the character's backpack while the vehicle is WaitingDeploy and not yet placed (`deploy_item_id`, migration 49). The item's guid
    /// is NOT the vehicle's (the launch of Lance's session: f8d0597d-... for the item, c3facb1b-... for the vehicle; docs/caravans-master.md A.4), so the server remembers which item
    /// belongs to which vehicle. Empty in every other state, and once the deployable is PLACED: the item is removed from the backpack by the placement's own transaction.
    std::string deploy_item;
    /// FDateTime ticks of the purchase second: every part's creation time is the same.
    uint64_t created_ticks = 0;
    /// In the order the 235 lists them, which is not the slots' order (Harness 46 comes before BeastOfBurden 45): it is stored, and read back, as written.
    std::vector<StabledPart> parts;
    /// WaitingDeploy and PLACED: where the construction pile stands and when its wagon is due. Set exactly while the state is WaitingDeploy and `deploy_item` is empty.
    std::optional<DeployedAt> placed;
    /// Active: where the wagon stands (it stands there, in the world, whether its owner is connected or not).
    std::optional<ParkedAt> parked;
    /// What its crate store holds, as `item.stabled_vehicle_crates` holds it: the template's grid (`empty_crate_store`: a Basic caravan's 3 x 1) and the crate instance in each slot that has one.
    /// A vehicle has it from the moment it is minted (`VehicleMint::basic_caravan`) and `StabledVehicleStore::load` and `load_world` read the rows into it, so that a vehicle in the
    /// stable, a wagon that is born from a placed deployable and one that stands again after a restart all hold the crates that were put on it. It changes only after a commit: the wagon's F
    /// store and Pack Crates write the rows first (`CharacterPersistence::store_vehicle_crates_with_goods`, `store_vehicle_crates_with_rows`) and the copy follows. A store with no grid (width 0)
    /// is one for a template this server knows no grid of (a ship's tank is the boats lane's).
    CrateStore crates;

    /// A vehicle waiting for its item to be used: launched, not placed.
    bool awaits_placement() const { return type == kCaravan && state == kWaitingDeploy && !deploy_item.empty() && !placed; }

    /// A caravan the character keeps at `node`: of the Caravan type, stabled at it and not destroyed (a destroyed one holds no place and is not listed). The Caravan Master's window lists them and its purchase's limit counts them -- a
    /// launched vehicle still holds its node's slot -- and a turn-in's does too, besides the vehicle being turned in (the same rule is StabledVehicleStore::turn_in's statement).
    bool kept_at(uint64_t node) const { return type == kCaravan && stabled_node == node && state != kDestroyed; }

    bool operator==(const StabledVehicle&) const = default;
};

/// A vehicle that stands in the world -- a placed deployable or an Active wagon -- with its owner: what the server restores at its start (StabledVehicleStore::load_world) and what the
/// components that show them are handed. The owner's id is the character's (`player.characters.id`); its name is what the wagon's nameplate reads.
struct WorldVehicle {
    std::string character_id;
    std::string character_name;
    StabledVehicle vehicle;
};

/// The node the controller's CaravanLaunchNode names for a character (docs/caravans-master.md A.4 row 9): the node of the first of its `vehicles` that waits to be placed
/// (`StabledVehicle::awaits_placement`), 0 when none does. The one answer the login and a placement give the client, and the Caravan Master's reset gives it too -- a vehicle that waited
/// may be gone.
uint64_t launch_node_of(const std::vector<StabledVehicle>& vehicles);

/// The crate store a vehicle of the record `template_id` is born with, empty: Caravan_Basic's grid, the chassis' width times the carriage's height, 3 x 1 (`BasicCaravan::kCrateStoreWidth`, `kCrateStoreHeight`;
/// docs/caravans-rules.md 2.3: MaximumItems 3 and Dimension 3.0 x 1.0 in every capture). Any other template has no grid this server knows (width 0): the table holds no grid (it is the template's), and
/// the other lane's ships are not sold here. The one place that says it: the mint and the load ask this. In the header, with the constants it reads, because the store that reads a vehicle (a member of
/// aoc_character_persistence) and the mint that makes one (a member of aoc_caravans) are linked apart.
inline CrateStore empty_crate_store(uint64_t template_id) {
    return template_id == BasicCaravan::kRecord ? CrateStore::of_size(BasicCaravan::kCrateStoreWidth, BasicCaravan::kCrateStoreHeight) : CrateStore{};
}

/// What actually works in each caravan slot (42..52): a non-base installed part overrides the base part of its slot, while
/// both remain listed in 235 and CaravanComponents (matching ships' effective_components, docs/boats.md 3).
inline std::vector<const StabledPart*> effective_caravan_parts(const std::vector<StabledPart>& parts) {
    std::vector<const StabledPart*> out;
    for (const auto& part : parts) {
        if (!part.base) continue;
        bool replaced = false;
        for (const auto* kept : out)
            if (kept->slot == part.slot) replaced = true;
        if (!replaced) out.push_back(&part);
    }
    for (const auto& part : parts) {
        if (part.base) continue;
        bool replaced = false;
        for (auto*& kept : out) {
            if (kept->slot == part.slot) {
                kept = &part;
                replaced = true;
                break;
            }
        }
        if (!replaced) out.push_back(&part);
    }
    return out;
}

/// Stat record IDs controlling caravan crate store dimensions (design/item-definitions.json):
/// the effective Chassis (slot 42) provides `Caravan_CapacityWidth` and the effective Carriage (slot 43)
/// provides `Caravan_CapacityHeight`.
inline constexpr uint64_t kCaravanCapacityWidthStat = 0x5429e4d4e6080001ULL;
inline constexpr uint64_t kCaravanCapacityHeightStat = 0x5429e4d4e5e90000ULL;

/// Maximum total crate slots a vehicle store can hold (matches `StabledVehicleStore::check_crates`
/// and the `smallint` slot column limit of `item.stabled_vehicle_crates`).
inline constexpr size_t kMaxCaravanCrateSlots = 32767;

/// Optional item-stat lookup `(item_id, quality, stat_id) -> stat value` backed by `ItemDefinitionCatalog::stat_value`.
using CaravanPartStatLookup = std::function<std::optional<double>(uint64_t item_id, uint32_t quality, uint64_t stat_id)>;

/// Crate store dimensions (width, height) from a caravan's effective Chassis (42) and Carriage (43) parts.
/// Queries `part_stat` (`Caravan_CapacityWidth` / `Caravan_CapacityHeight`) by item type and quality first so
/// any item definition, rarity tier, or `items-tuning.json` stat override takes effect automatically; falls back
/// to the built-in table only when `part_stat` is unset or returns no valid positive value.
/// Kept inline here so StabledVehicleStore (aoc_character_persistence) and CaravanMaster (aoc_caravans) size grids identically.
inline std::pair<uint16_t, uint16_t> caravan_crate_dimensions(uint64_t template_id, const std::vector<StabledPart>& parts,
                                                              const CaravanPartStatLookup& part_stat = {}) {
    if (template_id != BasicCaravan::kRecord) return {uint16_t{0}, uint16_t{0}};
    const auto stat_dimension = [&](uint64_t item_id, uint32_t quality, uint64_t stat_id) -> std::optional<uint16_t> {
        if (!part_stat) return std::nullopt;
        const auto value = part_stat(item_id, quality, stat_id);
        if (!value || !std::isfinite(*value) || *value <= 0.0) return std::nullopt;
        const double rounded = std::floor(*value + 0.5);
        if (rounded < 1.0) return uint16_t{1};
        if (rounded > static_cast<double>(kMaxCaravanCrateSlots)) return static_cast<uint16_t>(kMaxCaravanCrateSlots);
        return static_cast<uint16_t>(rounded);
    };

    uint16_t width = BasicCaravan::kCrateStoreWidth;
    uint16_t height = BasicCaravan::kCrateStoreHeight;
    for (const auto* part : effective_caravan_parts(parts)) {
        const uint64_t item_id = part->item.variant.item_id;
        const uint32_t quality = part->item.creation && part->item.creation->quality > 0 ? part->item.creation->quality : 1u;
        if (part->slot == static_cast<uint8_t>(aoc::protocol::emit::CaravanSlot::Chassis)) {
            if (const auto resolved = stat_dimension(item_id, quality, kCaravanCapacityWidthStat)) {
                width = *resolved;
            } else {
                switch (item_id) {
                case 0x5429e6df3566000bULL:  // Caravan_Chassis_Braidwood
                case 0x5429e6df3583000cULL:  // Caravan_Chassis_Iron
                case 0x5429e7e3d01500baULL:  // Caravan_Chassis_JoshuaTree
                case 0x5429e6df35a5000dULL:  // Caravan_Chassis_Rividium
                case 0x5429e6df35c2000eULL:  // Caravan_Chassis_Steel
                    width = 4;
                    break;
                case 0x5429e761985100a5ULL: {  // Caravan_Chassis_DevMassive
                    static constexpr std::array<uint16_t, 6> kDevWidth = {3, 4, 6, 8, 9, 10};
                    width = kDevWidth[aoc::items::rarity_tier_of_quality(quality)];
                    break;
                }
                default:
                    width = BasicCaravan::kCrateStoreWidth;
                    break;
                }
            }
        } else if (part->slot == static_cast<uint8_t>(aoc::protocol::emit::CaravanSlot::Carriage)) {
            if (const auto resolved = stat_dimension(item_id, quality, kCaravanCapacityHeightStat)) {
                height = *resolved;
            } else {
                switch (item_id) {
                case 0x5429e6df34560006ULL:  // Caravan_Carriage_Braidwood
                case 0x5429e6df34860007ULL:  // Caravan_Carriage_Iron
                case 0x5429e7e3cef700b3ULL:  // Caravan_Carriage_JoshuaTree
                case 0x5429e6df34a40008ULL:  // Caravan_Carriage_Rividium
                case 0x5429e6df34ba0009ULL:  // Caravan_Carriage_Steel
                    height = 2;
                    break;
                case 0x5429e761984d00a4ULL: {  // Caravan_Carriage_DevMassive
                    static constexpr std::array<uint16_t, 6> kDevHeight = {1, 4, 7, 10, 13, 16};
                    height = kDevHeight[aoc::items::rarity_tier_of_quality(quality)];
                    break;
                }
                default:
                    height = BasicCaravan::kCrateStoreHeight;
                    break;
                }
            }
        }
    }
    if (static_cast<size_t>(width) * static_cast<size_t>(height) > kMaxCaravanCrateSlots)
        height = (std::max)(uint16_t{1}, static_cast<uint16_t>(kMaxCaravanCrateSlots / width));
    return {width, height};
}

/// Resizes `crates` to `(width, height)` while preserving existing crates in slots `< width * height`.
/// Returns false without changing `crates` when capacity exceeds `kMaxCaravanCrateSlots` or an occupied crate sits at or past the new capacity.
inline bool resize_crate_store(CrateStore& crates, uint16_t width, uint16_t height) {
    const size_t capacity = static_cast<size_t>(width) * static_cast<size_t>(height);
    if (capacity > kMaxCaravanCrateSlots) return false;
    for (size_t slot = capacity; slot < crates.slots.size(); ++slot)
        if (crates.slots[slot]) return false;
    crates.width = width;
    crates.height = height;
    crates.slots.resize(capacity);
    return true;
}

struct VehicleMint {
    /// A source of fresh ids, 32 hex digits each (GameServer::random_item_instance_id). It may hand back one that is no guid: four zero words are none, and the C++
    /// library's own random device returned them for a third of its draws on a Ryzen 7 9700X (docs/open-defects.md; src/util/random_hex.h is what GameServer draws from now).
    using IdSource = std::function<std::string()>;
    /// How often the source is asked for ONE usable id before it is taken for broken. Eight asks fail only when the source is broken, not when it is merely poor: at the
    /// third of draws that were zero on the machine that found this, the chance of eight in a row is one in 6,500.
    static constexpr int kIdAttempts = 8;

    struct Guid {
        std::array<uint32_t, 4> words{};   // the wire's order
        std::string text;                  // the 32 hex digits GuidHex::format(words) gives
    };
    /// The first id the source gives that is a guid (CharacterGuidCodec::parse accepts it), nothing after `kIdAttempts` asks.
    static std::optional<Guid> guid(const IdSource& source);

    /// The six base parts of a Caravan_Basic, new at `made_ticks`: BasicCaravan::kParts in retail's order, quantity and quality 1, durability 0, each with a guid of its
    /// own, asked of the source in that order. Nothing when the source gives none (the parts asked for before it are not kept).
    static std::optional<std::vector<StabledPart>> basic_caravan_parts(const IdSource& source, uint64_t made_ticks);

    /// A Caravan_Basic bought at `node` at `made_ticks`: its own guid first, then the six parts, state Stabled. Nothing when the source gives none.
    static std::optional<StabledVehicle> basic_caravan(const IdSource& source, uint64_t made_ticks, uint64_t node);
};

}  // namespace aoc::net
