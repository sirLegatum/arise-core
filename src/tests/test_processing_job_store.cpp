#ifdef NDEBUG
#undef NDEBUG
#endif
// ProcessingJobStore (features/crafting/storage/processing_job_store.h, migration 17,
// docs/crafting-wire.md "Processing stations"): a job round-trips through the database with its
// rolls and both times, a second save replaces it whole, jobs come back in queue order per
// character, remove deletes one, and deleting the character takes its jobs along.
//
// The `state` column's text (the job's base output after the state) is checked first, without a database; the rest is
// skipped without AOC_DATABASE_URL, the same as every other Postgres test, and runs in a schema of its own
// (aoc::test::OwnDatabase, pg_test_schema.h).
#include "tests/pg_test_schema.h"
#include "features/crafting/net/processing_jobs.h"
#include "features/crafting/storage/processing_job_store.h"
#include "storage/postgres/schema.h"

#include <cassert>
#include <cstdlib>
#include <iostream>

using namespace aoc::storage::pg;
using aoc::protocol::emit::CraftItemState;

namespace {

ProcessingJobRecord job(const std::string& character, const std::string& craft, int64_t seq, double start) {
    ProcessingJobRecord out;
    out.character_id = character;
    out.station_key = "nlr:station:1";
    out.seq = seq;
    out.effective_start = start;
    out.state.recipe_id = 0x5429e3ea2aea0000ULL;
    out.state.start_time = 1000;
    out.state.duration = 235.25f;
    out.state.quantity = 10;
    out.state.general = {{0x63484c5856bcULL, {{1, 10, false}}}};
    out.state.client_transaction_id = "302c1d7a44fc4d3c55095e8feb11d370";
    out.state.craft_id = craft;
    out.state.xp_rolls = {{0, 0x638dd0f95687ULL, 1340}, {0, 0, 1120}};
    aoc::protocol::emit::PlainItemWireState roll;
    roll.instance = {"00000000000000000000000000001234", {0x63484db656c4ULL, 0}, aoc::items::ItemCreationState{6, 0.0f, 99}, 10};
    roll.quantity = 10;
    roll.quality = 6;
    roll.creation_time = 99;
    out.state.item_rolls = {roll};
    out.state.player_level_at_queue = 15;
    return out;
}

}  // namespace

// A format-2 row's queue time, without a database: on the epoch migration 232 chose, or on the one before it when the row
// was queued earlier, since 232 moved the effective_start column but not the blob (#2097). Both come out as Unix seconds.
void format_2_queue_time() {
    constexpr double kShift = ProcessingJobStore::kReepoch232Shift;
    constexpr double kEpoch = static_cast<double>(ProcessingJobStore::kFixedEpoch);
    constexpr double kQueued = 1'797'771'000.0, kRunStart = 1'797'770'000.0;
    constexpr double kDuration = 7200.0;  // the 2 h cooking job of the report
    constexpr double kBehind = kRunStart + kDuration;  // the effective_start of a job waiting behind a running one
    const auto unix_time = ProcessingJobStore::unix_queue_time;
    assert(unix_time(kQueued - kEpoch, kBehind) == kQueued);           // written after 232
    assert(unix_time(kQueued - kEpoch + kShift, kBehind) == kQueued);  // written before it
    // `!finishjobs` moves effective_start back by the duration, so the queue time may be a little after it, on either epoch.
    assert(unix_time(kQueued - kEpoch, kQueued - kDuration) == kQueued);
    assert(unix_time(kQueued - kEpoch + kShift, kQueued - kDuration) == kQueued);
    assert(unix_time(kQueued - kEpoch, kQueued - 86400) == kQueued);   // a day's lag is not the shift
    assert(unix_time(0, kBehind) == 0);                                // unset stays unset
    // What the wire then shows of the waiting job: its own 2 h, not 83 days and 2 h.
    auto waiting = job("anna", "0000000000000000000000000000aa0a", 7, kBehind);
    waiting.state.start_time = unix_time(kQueued - kEpoch + kShift, kBehind);
    waiting.state.duration = static_cast<float>(kDuration);
    const double now = kQueued + 1000;
    assert(aoc::net::ProcessingJobs::status_at(waiting, now) == aoc::net::ProcessingJobs::Status::Pending);
    const auto wire = aoc::net::ProcessingJobs::wire_state(waiting, now);
    assert(wire.start_time == kQueued && static_cast<double>(wire.duration) == kDuration);
    std::cout << "  [ok] a format-2 queue time from either side of migration 232 reads as the same Unix seconds\n";
}

// The `state` column's text without a database: the base output after the state, a row without one as it always was, and
// a server that knows nothing of the base output reads the same state from a row that has one.
void state_text() {
    const auto record = job("anna", "0000000000000000000000000000aa09", 1, 1000);
    const ProcessingJobBase base{0x63484db656c4ULL, 6};
    const auto plain = ProcessingJobStore::encode_state(record.state, std::nullopt);
    const auto with_base = ProcessingJobStore::encode_state(record.state, base);
    // Without a base: write_state's bytes alone, as every row before it.
    auto complete = record.state;
    complete.status = CraftItemState::kComplete;
    aoc::protocol::emit::BunchWriter alone;
    aoc::protocol::emit::CraftItemStateCodec::write_state(alone, complete);
    assert(plain.size() == 2 + 2 * ((alone.bit_pos() + 7) / 8));
    assert(with_base.size() == plain.size() + 2 * 13 && with_base.compare(0, plain.size(), plain) == 0);
    {
        const auto [state, read_base] = ProcessingJobStore::decode_state(with_base);
        assert(read_base && *read_base == base);
        assert(ProcessingJobStore::encode_state(state, std::nullopt) == plain);
        assert(state.item_rolls.size() == 1 && state.item_rolls[0].quality == 6 && state.xp_rolls.size() == 2);
    }
    {
        const auto [state, read_base] = ProcessingJobStore::decode_state(plain);
        assert(!read_base && ProcessingJobStore::encode_state(state, std::nullopt) == plain);
    }
    {   // A server before the base output reads the state and stops at its end.
        std::vector<uint8_t> bytes;
        for (size_t i = 2; i + 1 < with_base.size(); i += 2) bytes.push_back(static_cast<uint8_t>(std::stoi(with_base.substr(i, 2), nullptr, 16)));
        size_t pos = 0;
        const auto old = aoc::protocol::emit::CraftItemStateCodec::read_state(bytes.data(), bytes.size() * 8, pos);
        assert(pos == alone.bit_pos() && ProcessingJobStore::encode_state(old, std::nullopt) == plain);
    }
    {   // Bytes after the state that are no base output are left unread.
        const auto [state, read_base] = ProcessingJobStore::decode_state(plain + "ff00");
        assert(!read_base && ProcessingJobStore::encode_state(state, std::nullopt) == plain);
        const auto [short_state, short_base] = ProcessingJobStore::decode_state(with_base.substr(0, with_base.size() - 2));
        assert(!short_base && ProcessingJobStore::encode_state(short_state, std::nullopt) == plain);
    }
    std::cout << "  [ok] the state's text: the base output after the state, read back; a row without it as before; an older reader unaffected\n";
}

int main() {
    state_text();
    format_2_queue_time();
    const char* url = std::getenv("AOC_DATABASE_URL");
    if (!url || !*url) {
        std::cout << "test_processing_job_store: skipped (set AOC_DATABASE_URL to run it)\n";
        return 0;
    }
    const aoc::test::OwnDatabase schema(url, "aoc_test_processing_job_store");
    Database database(schema.url());
    assert(apply_schema(database) >= 19);
    for (const char* id : {"anna", "bert"})
        database.session().exec("insert into characters (id) values ($1)", {id});
    ProcessingJobStore store(database);
    const std::string first = "0000000000000000000000000000aa01", second = "0000000000000000000000000000aa02";

    assert(store.load("anna").empty());
    store.save(job("anna", second, 2, 1300));
    store.save(job("anna", first, 1, 1000));
    store.save(job("bert", "0000000000000000000000000000bb01", 1, 5));
    {
        const auto jobs = store.load("anna");
        assert(jobs.size() == 2 && jobs[0].state.craft_id == first && jobs[1].state.craft_id == second);  // queue order
        const auto& got = jobs[1];
        const auto want = job("anna", second, 2, 1300);
        assert(got.station_key == want.station_key && got.effective_start == 1300 && got.seq == 2);
        assert(got.state.start_time == 1000 && got.state.duration == 235.25f && got.state.quantity == 10);
        assert(got.state.recipe_id == want.state.recipe_id && got.state.client_transaction_id == want.state.client_transaction_id);
        assert(got.state.general.size() == 1 && got.state.general[0].rarities[0].count == 10);
        // The rolls come back although the stored status is not the running one.
        assert(got.state.xp_rolls.size() == 2 && got.state.xp_rolls[0].xp == 1340 && got.state.item_rolls.size() == 1);
        assert(got.state.item_rolls[0].quantity == 10 && got.state.item_rolls[0].quality == 6 &&
               got.state.item_rolls[0].instance.id == "00000000000000000000000000001234");
        assert(got.state.player_level_at_queue == 15);
        std::cout << "  [ok] round trip: state, rolls, both times, queue order\n";
    }
    {   // The base output comes back with its row; a row saved without one has none.
        auto based = job("anna", first, 1, 1000);
        based.base = ProcessingJobBase{0x63484db656c4ULL, 6};
        store.save(based);
        const auto jobs = store.load("anna");
        assert(jobs.size() == 2 && jobs[0].base && *jobs[0].base == *based.base && !jobs[1].base);
        std::cout << "  [ok] the base output round-trips with its row\n";
    }
    {
        auto changed = job("anna", first, 1, 1000);
        changed.state.item_rolls.clear();  // a partial claim keeps the rest
        store.save(changed);
        const auto jobs = store.load("anna");
        assert(jobs.size() == 2 && jobs[0].state.item_rolls.empty());
        std::cout << "  [ok] a second save replaces the job whole\n";
    }
    // A row of another format, and one that does not decode, are skipped; the character's other job still loads.
    {
        const std::string other_format = "0000000000000000000000000000aa03", garbage = "0000000000000000000000000000aa04";
        store.save(job("anna", other_format, 3, 1400));
        store.save(job("anna", garbage, 4, 1500));
        database.session().exec("update processing_jobs set format = 4 where craft_id = $1", {other_format});
        database.session().exec("update processing_jobs set state = '\\x0102' where craft_id = $1", {garbage});
        const auto jobs = store.load("anna");
        assert(jobs.size() == 2 && jobs[0].state.craft_id == first && jobs[1].state.craft_id == second);
        database.session().exec("delete from processing_jobs where craft_id in ($1, $2)", {other_format, garbage});
        std::cout << "  [ok] a row of another format or an undecodable state is skipped, not thrown\n";
    }
    // Older formats: a format-1 blob holds Unix seconds as format 3 does; a format-2 blob holds its start_time less
    // kFixedEpoch, or less the epoch before migration 232. Load reads all of them as Unix seconds and writes the row back
    // as format 3, once. (effective_start is converted by migration 233's SQL, so it is read as stored.)
    constexpr double kEpoch = static_cast<double>(ProcessingJobStore::kFixedEpoch);
    for (const auto& [format, epoch] : {std::pair{ProcessingJobStore::kUnixStateFormat, 0.0},
                                        std::pair{ProcessingJobStore::kFixedEpochStateFormat, kEpoch},
                                        std::pair{ProcessingJobStore::kFixedEpochStateFormat, kEpoch - ProcessingJobStore::kReepoch232Shift}}) {
        const std::string old_row = "0000000000000000000000000000aa05";
        const auto stored_format = [&] {
            return database.session().exec("select format from processing_jobs where craft_id = $1", {old_row}).integer(0, 0);
        };
        auto old = job("anna", old_row, 5, 1'797'772'338);
        old.state.start_time = 1'797'772'338;
        store.save(old);
        auto stored = old.state;
        stored.start_time -= epoch;
        // First with its taken materials unreadable: the job loads converted but is not written back, which would empty them.
        database.session().exec("update processing_jobs set state = $2::bytea, format = $3::smallint, taken = 'x' where craft_id = $1",
                                {old_row, ProcessingJobStore::encode_state(stored, std::nullopt), std::to_string(format)});
        auto jobs = store.load("anna");
        assert(jobs.size() == 3 && jobs[2].state.craft_id == old_row && jobs[2].state.start_time == 1'797'772'338);
        assert(stored_format() == format);
        database.session().exec("update processing_jobs set taken = '' where craft_id = $1", {old_row});
        for (int load = 0; load < 2; ++load) {  // converted once, not again
            jobs = store.load("anna");
            assert(jobs.size() == 3 && jobs[2].state.craft_id == old_row);
            assert(jobs[2].state.start_time == 1'797'772'338 && jobs[2].effective_start == 1'797'772'338);
            assert(stored_format() == ProcessingJobStore::kStateFormat);
        }
        database.session().exec("delete from processing_jobs where craft_id = $1", {old_row});
    }
    std::cout << "  [ok] format-1 and format-2 rows read as Unix seconds and are saved back as format 3\n";
    store.remove(first);
    assert(store.load("anna").size() == 1 && store.load("bert").size() == 1);
    database.session().exec("delete from characters where id = $1", {"anna"});
    assert(store.load("anna").empty() && store.load("bert").size() == 1);
    std::cout << "  [ok] remove, and the cascade on character delete\n";
    std::cout << "test_processing_job_store: ok\n";
    return 0;
}
