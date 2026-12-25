#include "features/nodes/storage/node_relic_store.h"
#include "features/caravans/storage/stabled_vehicle_store.h"

#include <nlohmann/json.hpp>

#include <cmath>
#include <limits>
#include <stdexcept>

namespace aoc::storage::pg {
namespace {
using Json = nlohmann::json;
using Instance = aoc::protocol::emit::NodeSummaryRelicInstance;

int64_t integer(const Json& value) {
    if (!value.is_number_integer()) throw DatabaseError("Stored relic field is not an integer");
    if (value.is_number_unsigned()) {
        const auto n = value.get<uint64_t>();
        if (n > static_cast<uint64_t>(std::numeric_limits<int64_t>::max()))
            throw DatabaseError("Stored relic integer is out of range");
        return static_cast<int64_t>(n);
    }
    return value.get<int64_t>();
}

uint32_t word(const Json& value) {
    const auto n = integer(value);
    if (n < 0 || n > std::numeric_limits<uint32_t>::max())
        throw DatabaseError("Stored relic GUID word is out of range");
    return static_cast<uint32_t>(n);
}

double number(const Json& value) {
    if (!value.is_number()) throw DatabaseError("Stored relic field is not a number");
    const auto n = value.get<double>();
    if (!std::isfinite(n)) throw DatabaseError("Stored relic number is not finite");
    return n;
}

Json encode(const Instance& r) {
    return {{"relic_record_id", r.relic_record_id},
        {"relic_guid", {r.relic_guid_a, r.relic_guid_b, r.relic_guid_c, r.relic_guid_d}},
        {"relic_expiration_in_sync_time", r.relic_expiration_in_sync_time},
        {"relic_expiration_time_ticks", r.relic_expiration_time_ticks}, {"node_id", r.node_id},
        {"is_relic_active", r.is_relic_active}, {"slot_occupied", r.slot_occupied},
        {"activation_cooldown_timestamp", r.activation_cooldown_timestamp},
        {"spawn_actor_guid", {r.spawn_actor_guid_a, r.spawn_actor_guid_b, r.spawn_actor_guid_c, r.spawn_actor_guid_d}},
        {"spawn_relic_guid", {r.spawn_relic_guid_a, r.spawn_relic_guid_b, r.spawn_relic_guid_c, r.spawn_relic_guid_d}},
        {"spawn_relic_item_record_guid", r.spawn_relic_item_record_guid},
        {"spawn_location", {r.spawn_location_x, r.spawn_location_y, r.spawn_location_z}},
        {"spawn_rotation", {r.spawn_rotation_pitch, r.spawn_rotation_yaw, r.spawn_rotation_roll}},
        {"context_information", r.context_information}};
}

void guid(const Json& value, uint32_t& a, uint32_t& b, uint32_t& c, uint32_t& d) {
    if (!value.is_array() || value.size() != 4) throw DatabaseError("Invalid stored relic GUID");
    a = word(value[0]); b = word(value[1]); c = word(value[2]); d = word(value[3]);
}

Instance decode(const Json& j) {
    Instance r;
    r.relic_record_id = integer(j.at("relic_record_id"));
    guid(j.at("relic_guid"), r.relic_guid_a, r.relic_guid_b, r.relic_guid_c, r.relic_guid_d);
    r.relic_expiration_in_sync_time = number(j.at("relic_expiration_in_sync_time"));
    r.relic_expiration_time_ticks = integer(j.at("relic_expiration_time_ticks"));
    r.node_id = integer(j.at("node_id"));
    r.is_relic_active = j.at("is_relic_active").get<bool>();
    const auto slot = word(j.at("slot_occupied"));
    if (slot > 255) throw DatabaseError("Stored relic slot is out of range");
    r.slot_occupied = static_cast<uint8_t>(slot);
    r.activation_cooldown_timestamp = integer(j.at("activation_cooldown_timestamp"));
    guid(j.at("spawn_actor_guid"), r.spawn_actor_guid_a, r.spawn_actor_guid_b, r.spawn_actor_guid_c, r.spawn_actor_guid_d);
    guid(j.at("spawn_relic_guid"), r.spawn_relic_guid_a, r.spawn_relic_guid_b, r.spawn_relic_guid_c, r.spawn_relic_guid_d);
    r.spawn_relic_item_record_guid = integer(j.at("spawn_relic_item_record_guid"));
    const auto& location = j.at("spawn_location");
    if (!location.is_array() || location.size() != 3) throw DatabaseError("Invalid stored relic spawn location");
    r.spawn_location_x = number(location[0]); r.spawn_location_y = number(location[1]); r.spawn_location_z = number(location[2]);
    const auto& rotation = j.at("spawn_rotation");
    if (!rotation.is_array() || rotation.size() != 3) throw DatabaseError("Invalid stored relic spawn rotation");
    r.spawn_rotation_pitch = number(rotation[0]); r.spawn_rotation_yaw = number(rotation[1]); r.spawn_rotation_roll = number(rotation[2]);
    r.context_information = j.at("context_information").get<std::string>();
    return r;
}
}  // namespace

aoc::world::NodeRelicSnapshot NodeRelicStore::load_all() {
    auto session = database_.session();
    Transaction transaction(session);
    // Writers take this lock before changing any node row. READ COMMITTED
    // therefore reads the header and every node from the same committed state.
    const auto meta = session.exec("select * from node.relic_meta_lock(false)");  // migration 178: the lock runs as the table's owner
    if (meta.rows() != 1) throw DatabaseError("The relic allocator row is missing");
    aoc::world::NodeRelicSnapshot snapshot;
    snapshot.revision = meta.unsigned_integer(0, 0);
    snapshot.next_guid_seq = meta.unsigned_integer(0, 1);
    const auto rows = session.exec("select node_guid, bonus_slots, relics from node.relic_nodes order by node_guid");
    for (int row = 0; row < rows.rows(); ++row) {
        auto& state = snapshot.nodes[rows.integer(row, 0)];
        const auto bonus = rows.integer(row, 1);
        if (bonus < 0 || bonus > std::numeric_limits<int32_t>::max()) throw DatabaseError("Invalid stored relic bonus slots");
        state.bonus_slots = static_cast<int32_t>(bonus);
        const auto relics = Json::parse(rows.text(row, 2));
        if (!relics.is_array()) throw DatabaseError("Invalid stored relic array");
        for (const auto& relic : relics) state.relic_instances.push_back(decode(relic));
    }
    aoc::world::validate_node_relic_snapshot(snapshot);
    transaction.commit();
    return snapshot;
}

namespace {
uint64_t count_items(Session& session, uint64_t item_id) {
    // One statement sees a transfer at one side of its commit. Ledgers and
    // claimed-mail descriptions are history, not holdings. Pile slots are
    // freshly minted on pickup and are outside the instance registry.
    return session.exec(
        "select coalesce(sum(quantity), 0) from ("
        " select quantity from item.inventory_items where item_id = $1::numeric"
        " union all select quantity from item.warehouse_items where item_id = $1::numeric"
        " union all select quantity from item.mule_cargo where item_id = $1::numeric"
        " union all select quantity from item.stabled_vehicle_crates where item_id = $1::numeric"
        " union all select quantity from item.stabled_vehicle_parts where item_id = $1::numeric"
        " union all select quantity from guild.storage_items where item_id = $1::numeric"
        " union all select quantity from node.marketplace_listings where item_id = $1::numeric"
        " union all select quantity from item.mail_items where item_id = $1::numeric"
        " union all select i.quantity from item.loot_pile_items i join item.loot_piles p on p.id = i.pile_id"
        " where i.item_id = $1::numeric and p.expires_at > now()"
        ") held", {std::to_string(item_id)}).unsigned_integer(0, 0);
}

}  // namespace

uint64_t NodeRelicStore::item_count(uint64_t item_id) const {
    auto session = database_.session();
    return count_items(session, item_id);
}

void NodeRelicStore::check_quantity(Session& session, uint64_t relic_record_id,
                                   uint64_t item_id, int32_t quantity_limit, uint64_t runtime_items) {
    if (!relic_record_id || !item_id || quantity_limit <= 0)
        throw DatabaseError("Relic has no available world quantity");
    if (session.exec("select * from node.relic_meta_lock(true)").rows() != 1)  // migration 178
        throw DatabaseError("The relic allocator row is missing");
    const auto stored = session.exec(
        "select count(*) from node.relic_nodes n cross join lateral jsonb_array_elements(n.relics) r"
        " where (r->>'relic_record_id')::numeric = $1::numeric", {std::to_string(relic_record_id)}).unsigned_integer(0, 0);
    const auto items = count_items(session, item_id);
    const auto limit = static_cast<uint64_t>(quantity_limit);
    if (stored > limit || items > limit - stored || runtime_items > limit - stored - items)
        throw DatabaseError("Relic quantity limit reached");
}

uint64_t NodeRelicStore::save(const aoc::world::NodeRelicSnapshot& candidate) {
    auto session = database_.session();
    Transaction transaction(session);
    const auto revision = write(session, candidate);
    transaction.commit();
    return revision;
}

uint64_t NodeRelicStore::save_checked(const aoc::world::NodeRelicSnapshot& candidate,
                                      uint64_t relic_record_id, uint64_t item_id, int32_t quantity_limit,
                                      uint64_t runtime_items) {
    auto session = database_.session();
    Transaction transaction(session);
    const auto revision = write(session, candidate);
    check_quantity(session, relic_record_id, item_id, quantity_limit, runtime_items);
    transaction.commit();
    return revision;
}

uint64_t NodeRelicStore::transfer_from_caravan(const aoc::world::NodeRelicSnapshot& candidate,
        const std::string& owner, const std::string& vehicle, size_t slot,
        const aoc::items::ItemInstance& expected, aoc::net::CrateStore& committed_after,
        const std::function<void(Session&)>& also,
        const aoc::net::CaravanPartStatLookup& part_stat) {
    auto session = database_.session();
    Transaction transaction(session);
    auto after = StabledVehicleStore::take_active_crate(session, owner, vehicle, slot, expected, part_stat);
    const auto revision = write(session, candidate);
    if (also) also(session);
    transaction.commit();
    committed_after = std::move(after);
    return revision;
}

uint64_t NodeRelicStore::write(Session& session, const aoc::world::NodeRelicSnapshot& candidate) {
    aoc::world::validate_node_relic_snapshot(candidate);
    if (candidate.revision >= static_cast<uint64_t>(std::numeric_limits<int64_t>::max()))
        throw DatabaseError("The relic revision is exhausted");
    Json nodes = Json::array();
    for (const auto& [node, state] : candidate.nodes) {
        Json relics = Json::array();
        for (const auto& relic : state.relic_instances) relics.push_back(encode(relic));
        nodes.push_back({{"node_guid", node}, {"bonus_slots", state.bonus_slots}, {"relics", std::move(relics)}});
    }
    // Migration 178: node.relics_save moves the global revision (AR002, kStaleRevision, when another writer moved it first) and replaces every node
    // in one call. The global revision guards every node, including quantity admission and the allocator.
    return session.exec("select node.relics_save($1::bigint, $2::bigint, $3::jsonb)",
                        {std::to_string(candidate.revision), std::to_string(candidate.next_guid_seq), nodes.dump()}).unsigned_integer(0, 0);
}

}  // namespace aoc::storage::pg
