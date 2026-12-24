#pragma once
// A character's processing jobs (docs/crafting.md C3; migration 43):
// world/processing_jobs.h's ProcessingJob, one row per job not yet claimed
// or cancelled. Read once a connection's character is in the world, written
// whenever a job is queued or changes state, deleted when it is claimed or
// cancelled -- so a job survives a relog and a server restart, and is done
// when its end has passed, however long the player was away (retail claimed
// one 14.3 days after its end).
//
// StartTime is Unix seconds (world/game_clock.h; migration 233), kept to the
// last bit a double holds;
// the 943's selections, what was taken, and the rolls are JSON
// (world/processing_jobs.h writes and reads them).
#include "storage/postgres/connection.h"
#include "world/game_clock.h"
#include "world/processing_jobs.h"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <cstdio>
#include <stdexcept>
#include <string>
#include <vector>

namespace aoc::storage::pg {

// Named apart from develop's plot-station ProcessingJobStore
// (features/crafting/storage/processing_job_store.h, migration 17), which
// is in the same namespace: this one holds the starting places' stations'
// jobs (develop-sync D2).
class StationProcessingJobStore {
public:
    explicit StationProcessingJobStore(Database& database) : database_(database) {}

    /// Every job of the character, in the order they were queued (by
    /// StartTime: a waiting job's is when it was queued).
    std::vector<aoc::world::ProcessingJob> load(const std::string& character_id) {
        auto session = database_.session();
        // Migration 167: craft.station_jobs_of, in the columns read below.
        const auto rows = session.exec("select * from craft.station_jobs_of($1::text)", {character_id});
        std::vector<aoc::world::ProcessingJob> jobs;
        for (int row = 0; row < rows.rows(); ++row) {
            aoc::world::ProcessingJob job;
            job.craft_id = rows.text(row, 0);
            job.transaction = rows.text(row, 1);
            job.station = rows.text(row, 2);
            job.recipe = rows.identifier(row, 3);
            job.quantity = static_cast<uint32_t>(rows.unsigned_integer(row, 4));
            job.start_time = rows.real(row, 5);
            job.duration = static_cast<float>(rows.real(row, 6));
            const auto status = rows.unsigned_integer(row, 7);
            if (status < 1 || status > 3) throw DatabaseError("A stored processing job is Pending, InProgress or Complete");
            job.status = static_cast<aoc::world::ProcessingJobStatus>(status);
            try {
                aoc::world::read_processing_selections(job, nlohmann::json::parse(rows.text(row, 8)));
                aoc::world::read_processing_item_rolls(job, nlohmann::json::parse(rows.text(row, 9)));
                aoc::world::read_processing_xp_rolls(job, nlohmann::json::parse(rows.text(row, 10)));
            } catch (const std::exception& ex) {
                throw DatabaseError("Processing job " + job.craft_id + " cannot be read: " + ex.what());
            }
            job.player_level = static_cast<int32_t>(rows.integer(row, 11));
            jobs.push_back(std::move(job));
        }
        return jobs;
    }

    /// The job as it is now: its row made or replaced, in one statement.
    void save(const std::string& character_id, const aoc::world::ProcessingJob& job) {
        if (character_id.empty() || job.craft_id.empty()) throw std::invalid_argument("A job needs its character and id");
        if (!job.quantity) throw std::invalid_argument("A job makes at least one");
        auto session = database_.session();
        // Migration 167: craft.station_job_save.
        session.exec(
            "select craft.station_job_save($1::text, $2::text, $3::text, $4::text, $5::numeric, $6::integer, $7::double precision,"
            " $8::real, $9::smallint, $10::jsonb, $11::jsonb, $12::jsonb, $13::integer)",
            {character_id, job.craft_id, job.transaction, job.station, std::to_string(job.recipe),
             std::to_string(job.quantity), exact(job.start_time), exact(static_cast<double>(job.duration)),
             std::to_string(static_cast<int>(job.status)), aoc::world::processing_selections_json(job).dump(),
             aoc::world::processing_item_rolls_json(job).dump(), aoc::world::processing_xp_rolls_json(job).dump(),
             std::to_string(job.player_level)});
    }

    /// A claimed or cancelled job.
    void remove(const std::string& character_id, const std::string& craft_id) {
        auto session = database_.session();
        remove(session, character_id, craft_id);
    }
    /// The same, in the caller's open transaction. True only when this call deleted the row: a claim whose row is already
    /// gone must not grant (ECON-03). A claim's or a cancel's grant is the inventory save, and the job's row goes as its
    /// companion (PostgresInventoryRepository::with_companion), so the items are given and the job gone, or neither.
    static bool remove(Session& session, const std::string& character_id, const std::string& craft_id) {
        return session.exec("select craft.station_job_delete($1::text, $2::text)", {character_id, craft_id}).boolean(0, 0);
    }

    /// Every job of the character (`!clearjobs`); how many there were.
    int remove_all(const std::string& character_id) {
        auto session = database_.session();
        return static_cast<int>(session.exec("select craft.station_jobs_delete_all($1::text)", {character_id}).integer(0, 0));
    }

private:
    /// A double as text Postgres reads back to the same bits.
    static std::string exact(double value) {
        char text[40];
        std::snprintf(text, sizeof text, "%.17g", value);
        return text;
    }
    Database& database_;
};

}  // namespace aoc::storage::pg
