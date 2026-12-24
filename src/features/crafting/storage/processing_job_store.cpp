#include "features/crafting/storage/processing_job_store.h"

#include <spdlog/spdlog.h>

#include <cstdio>
#include <stdexcept>
#include <tuple>

namespace aoc::storage::pg {

namespace {

using aoc::protocol::emit::BunchWriter;
using aoc::protocol::emit::CraftItemState;
using aoc::protocol::emit::CraftItemStateCodec;

std::string exact(double value) {
    char text[32];
    std::snprintf(text, sizeof text, "%.17g", value);
    return text;
}

}  // namespace

std::string ProcessingJobStore::encode_state(CraftItemState state, const std::optional<ProcessingJobBase>& base) {
    state.status = CraftItemState::kComplete;  // the rolls are written only for Complete
    BunchWriter out;
    CraftItemStateCodec::write_state(out, state);
    if (base) {
        while (out.bit_pos() % 8) out.write_bit(0);  // from the state's next whole byte
        out.write_uint8(kBaseTag);
        out.write_uint64(base->item);
        out.write_uint32(base->quality);
    }
    const auto bytes = (out.bit_pos() + 7) / 8;
    std::string hex = "\\x";
    char two[3];
    for (size_t i = 0; i < bytes; ++i) {
        std::snprintf(two, sizeof two, "%02x", out.data()[i]);
        hex += two;
    }
    return hex;
}

std::pair<CraftItemState, std::optional<ProcessingJobBase>> ProcessingJobStore::decode_state(const std::string& text) {
    // "\x" + hex, as Postgres prints a bytea
    if (text.size() < 2 || text[0] != '\\' || text[1] != 'x') throw DatabaseError("A processing job's state is not a bytea");
    std::vector<uint8_t> bytes;
    for (size_t i = 2; i + 1 < text.size(); i += 2) bytes.push_back(static_cast<uint8_t>(std::stoi(text.substr(i, 2), nullptr, 16)));
    size_t pos = 0;
    std::pair<CraftItemState, std::optional<ProcessingJobBase>> out{CraftItemStateCodec::read_state(bytes.data(), bytes.size() * 8, pos),
                                                                     std::nullopt};
    const size_t at = (pos + 7) / 8;  // the state's next whole byte
    constexpr size_t kBaseBytes = 1 + 8 + 4;
    if (bytes.size() >= at + kBaseBytes && bytes[at] == kBaseTag) {
        ProcessingJobBase base;
        for (size_t i = 0; i < 8; ++i) base.item |= static_cast<uint64_t>(bytes[at + 1 + i]) << (8 * i);
        for (size_t i = 0; i < 4; ++i) base.quality |= static_cast<uint32_t>(bytes[at + 9 + i]) << (8 * i);
        out.second = base;
    }
    return out;
}

double ProcessingJobStore::unix_queue_time(double queue_time, double effective_start) {
    if (queue_time <= 0) return queue_time;
    const double unix_seconds = queue_time + static_cast<double>(kFixedEpoch);
    return unix_seconds - effective_start > kReepoch232Shift / 2 ? unix_seconds - kReepoch232Shift : unix_seconds;
}

std::vector<ProcessingJobRecord> ProcessingJobStore::load(const std::string& character_id) {
    auto session = database_.session();
    // Migration 167: craft.processing_jobs_of, the character's rows by seq, in the columns read below.
    const auto rows = session.exec("select * from craft.processing_jobs_of($1::text)", {character_id});
    std::vector<ProcessingJobRecord> out;
    for (int row = 0; row < rows.rows(); ++row) {
        ProcessingJobRecord job;
        job.character_id = character_id;
        try {
            const auto format = rows.integer(row, 4);
            if (format != kStateFormat && format != kFixedEpochStateFormat && format != kUnixStateFormat)
                throw DatabaseError("state format " + std::to_string(format) + ", this server reads " +
                                    std::to_string(kUnixStateFormat) + " to " + std::to_string(kStateFormat));
            job.station_key = rows.text(row, 0);
            job.seq = rows.integer(row, 1);
            job.effective_start = rows.real(row, 2);
            std::tie(job.state, job.base) = decode_state(rows.text(row, 3));
            bool taken_read = true;
            try {
                job.taken = decode_taken(rows.text(row, 6));
            } catch (const std::exception& ex) {
                // The job itself is whole: it stays claimable, only an orphan refund has nothing to give back.
                taken_read = false;
                spdlog::error("[ProcessingJobStore] job {} of {}: its taken materials are unreadable, kept without them: {}",
                              rows.text(row, 5), character_id, ex.what());
            }
            if (format == kFixedEpochStateFormat)
                job.state.start_time = unix_queue_time(job.state.start_time, job.effective_start);
            // An older row is written back as format 3. Only when `taken` was read (a save would write it back empty) and
            // without losing the job to a failed write: the conversion is repeatable, so the next load tries again.
            if (format != kStateFormat && taken_read) {
                try {
                    save(job);
                } catch (const std::exception& ex) {
                    spdlog::error("[ProcessingJobStore] job {} of {}: its converted queue time was not saved: {}",
                                  rows.text(row, 5), character_id, ex.what());
                }
            }
        } catch (const std::exception& ex) {
            // Not deleted: the row stays in the table for an operator (and a later server that reads it).
            spdlog::error("[ProcessingJobStore] job {} of {} skipped, its row kept: {}", rows.text(row, 5), character_id,
                          ex.what());
            continue;
        }
        out.push_back(std::move(job));
    }
    return out;
}

void ProcessingJobStore::save(const ProcessingJobRecord& job) {
    auto session = database_.session();
    write(session, job);
}

void ProcessingJobStore::write(Session& session, const ProcessingJobRecord& job) {
    if (job.state.craft_id.empty()) throw std::invalid_argument("A processing job needs a craft id");
    // Migration 167: craft.processing_job_save, the row made or replaced (a craft id held by another character is left as it is).
    session.exec(
        "select craft.processing_job_save($1::text, $2::text, $3::text, $4::bigint, $5::double precision, $6::bytea, $7::smallint, $8::text)",
        {job.state.craft_id, job.character_id, job.station_key, std::to_string(job.seq),
         exact(job.effective_start), encode_state(job.state, job.base), std::to_string(kStateFormat), encode_taken(job.taken)});
}

void ProcessingJobStore::remove(const std::string& craft_id) {
    auto session = database_.session();
    session.exec("select craft.processing_job_delete($1::text, null::text)", {craft_id});
}

bool ProcessingJobStore::remove(Session& session, const std::string& character_id, const std::string& craft_id) {
    return session.exec("select craft.processing_job_delete($1::text, $2::text)", {craft_id, character_id}).boolean(0, 0);
}

}  // namespace aoc::storage::pg
