#pragma once
// A whole Reliquary snapshot is guarded by one revision. write() joins an
// inventory save's transaction; save() is for changes without carried goods.
#include "features/nodes/data/node_relic_state.h"
#include "features/caravans/data/stabled_vehicle.h"
#include "storage/postgres/connection.h"
#include <functional>

namespace aoc::storage::pg {

class NodeRelicStore {
public:
    explicit NodeRelicStore(Database& database) : database_(database) {}

    aoc::world::NodeRelicSnapshot load_all();
    // Durable live item locations, online or offline, outside Reliquaries.
    // Ground crates, unrolled corpses and transient bots are runtime-only.
    uint64_t item_count(uint64_t item_id) const;
    // After the inventory write, in that same transaction. Serializes world
    // admission and includes this transaction's newly granted item rows.
    static void check_quantity(Session& session, uint64_t relic_record_id,
                               uint64_t item_id, int32_t quantity_limit, uint64_t runtime_items = 0);
    uint64_t save(const aoc::world::NodeRelicSnapshot& candidate);
    uint64_t save_checked(const aoc::world::NodeRelicSnapshot& candidate,
                          uint64_t relic_record_id, uint64_t item_id, int32_t quantity_limit, uint64_t runtime_items = 0);
    // Cargo first, then node metadata: the same ordering as vehicle companions.
    // No inventory save. The output is assigned only after a confirmed commit.
    uint64_t transfer_from_caravan(const aoc::world::NodeRelicSnapshot& candidate,
        const std::string& owner, const std::string& vehicle, size_t slot,
        const aoc::items::ItemInstance& expected, aoc::net::CrateStore& committed_after,
        const std::function<void(Session&)>& also = {},
        const aoc::net::CaravanPartStatLookup& part_stat = {});
    // Caller owns the transaction. AR002: candidate.revision is stale.
    // The returned revision is adopted only after the caller commits.
    static uint64_t write(Session& session, const aoc::world::NodeRelicSnapshot& candidate);

private:
    Database& database_;
};

}  // namespace aoc::storage::pg
