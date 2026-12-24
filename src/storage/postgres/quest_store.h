#pragma once
// A character's commissions (docs/crafting.md C5; migration 44, 104 for a second objective, 107 for a go-to's points):
// world/commission_state.h's CommissionInstance, one row per commission
// accepted and not abandoned -- Active, Done (its objective at its count,
// waiting for 719) or Completed (kept, the last of each quest, for the
// board list's bCompletedAlready). Read once a connection's character is in
// the world, written at every change, so an accepted commission and its
// count survive a relog and a restart.
//
// The GUIDs are FGuids as 32 hex digits; accepted_at and completed_at are
// Unix seconds (world/game_clock.h; migration 233), to the last bit a
// double holds.
// A commission with a second objective (CommissionInstance::next) keeps it in the five next_ columns, all
// null for one with a single objective; a row with only some of them set is refused as it is read.
// steps (migration 107) is a multi-step go-to's reached points, one bit each (CommissionInstance::steps_done).
#include "storage/postgres/connection.h"
#include "world/commission_state.h"
#include "world/game_clock.h"

#include <cstdint>
#include <cstdio>
#include <stdexcept>
#include <string>
#include <vector>

namespace aoc::storage::pg {

class QuestStore {
public:
    explicit QuestStore(Database& database) : database_(database) {}

    std::vector<aoc::world::CommissionInstance> load(const std::string& character_id) {
        auto session = database_.session();
        const auto rows = session.exec(
            "select instance_guid, quest_id, objective_id, objective_instance, preview_guid, board, node_id,"
            "       progress, target, state, accepted_at, completed_at,"
            "       next_objective_id, next_objective_instance, next_progress, next_target, next_started_at, steps"
            "  from character_quests where character_id = $1 order by accepted_at, instance_guid",
            {character_id});
        std::vector<aoc::world::CommissionInstance> out;
        for (int row = 0; row < rows.rows(); ++row) {
            aoc::world::CommissionInstance c;
            const auto guid = [&](int column) {
                const auto words = aoc::world::commission_guid_of(rows.text(row, column));
                if (!words) throw DatabaseError("A stored commission's GUID is not 32 hex digits");
                return *words;
            };
            c.instance = guid(0);
            c.quest = rows.identifier(row, 1);
            c.objective = rows.identifier(row, 2);
            c.objective_instance = guid(3);
            c.preview = guid(4);
            c.board = rows.text(row, 5);
            c.node = rows.identifier(row, 6);
            c.count = static_cast<uint32_t>(rows.unsigned_integer(row, 7));
            c.target = static_cast<uint32_t>(rows.unsigned_integer(row, 8));
            const auto state = rows.unsigned_integer(row, 9);
            if (state < 1 || state > 3) throw DatabaseError("A stored commission is Active, Done or Completed");
            c.status = static_cast<aoc::world::CommissionStatus>(state);
            c.accepted_at = rows.real(row, 10);
            c.completed_at = rows.null(row, 11) ? 0.0 : rows.real(row, 11);
            int set = 0;
            for (int column = 12; column <= 16; ++column) set += !rows.null(row, column);
            if (set == 5) {
                aoc::world::CommissionStep next;
                next.objective = rows.identifier(row, 12);
                next.instance = guid(13);
                next.count = static_cast<uint32_t>(rows.unsigned_integer(row, 14));
                next.target = static_cast<uint32_t>(rows.unsigned_integer(row, 15));
                next.started_at = rows.real(row, 16);
                c.next = next;
            } else if (set != 0) {
                throw DatabaseError("A stored commission has some of its second objective's columns, not all");
            }
            const auto steps = rows.unsigned_integer(row, 17);
            if (steps > UINT32_MAX) throw DatabaseError("A stored commission's reached points are 32 bits at most");
            c.steps_done = static_cast<uint32_t>(steps);
            out.push_back(std::move(c));
        }
        return out;
    }

    /// The commission as it is now: its row made or replaced. A Completed
    /// one replaces any earlier completion of the same quest at the same
    /// node; another node's stays. The board rule reads the latest of them
    /// (CommissionBook::restore keeps the most recent completed_at), and a
    /// mayoral commission's repeat rule is per bought commission, by the
    /// row's preview (world::mayoral_completed_already, C3): a node runs one
    /// purchase of a record at a time, so its latest completion is the one a
    /// running purchase can have.
    void save(const std::string& character_id, const aoc::world::CommissionInstance& c) {
        auto session = database_.session();
        save(session, character_id, c);
    }
    /// The same, in the caller's open transaction: a turn-in's count is the companion of the inventory save that
    /// takes the items it counts (PostgresInventoryRepository::with_companion, commissions.inl
    /// `handle_turn_in_items`), so the items are gone and counted, or neither.
    static void save(Session& session, const std::string& character_id, const aoc::world::CommissionInstance& c) {
        if (character_id.empty() || !c.quest || !c.target) throw std::invalid_argument("A commission needs its character");
        const auto instance = aoc::world::commission_guid_hex(c.instance);
        const bool completed = c.status == aoc::world::CommissionStatus::Completed;
        const auto next_or_null = [&](auto value) { return c.next ? Parameter(value()) : Parameter{}; };
        // Migration 174: quest.commission_save, a Completed one replacing an earlier completion of the quest at the node in the same call.
        session.exec(
            "select quest.commission_save($1::text, $2::text, $3::numeric, $4::numeric, $5::text, $6::text, $7::text, $8::numeric, $9::integer,"
            " $10::integer, $11::smallint, $12::double precision, $13::double precision, $14::numeric, $15::text, $16::integer, $17::integer,"
            " $18::double precision, $19::bigint)",
            {character_id, instance, std::to_string(c.quest), std::to_string(c.objective),
             aoc::world::commission_guid_hex(c.objective_instance), aoc::world::commission_guid_hex(c.preview),
             c.board, std::to_string(c.node), std::to_string(c.count), std::to_string(c.target),
             std::to_string(static_cast<int>(c.status)), exact(c.accepted_at),
             completed ? Parameter(exact(c.completed_at)) : Parameter{},
             next_or_null([&] { return std::to_string(c.next->objective); }),
             next_or_null([&] { return aoc::world::commission_guid_hex(c.next->instance); }),
             next_or_null([&] { return std::to_string(c.next->count); }),
             next_or_null([&] { return std::to_string(c.next->target); }),
             next_or_null([&] { return exact(c.next->started_at); }),
             std::to_string(c.steps_done)});
    }

    /// An abandoned commission.
    void remove(const std::string& character_id, const aoc::world::CommissionGuid& instance) {
        auto session = database_.session();
        session.exec("select quest.commission_delete($1::text, $2::text)", {character_id, aoc::world::commission_guid_hex(instance)});
    }

    /// Every one of the character's (`!commission reset`); how many there were.
    int remove_all(const std::string& character_id) {
        auto session = database_.session();
        return static_cast<int>(session.exec("select quest.commissions_delete_all($1::text)", {character_id}).integer(0, 0));
    }

private:
    static std::string exact(double value) {
        char text[40];
        std::snprintf(text, sizeof text, "%.17g", value);
        return text;
    }
    Database& database_;
};

}  // namespace aoc::storage::pg
