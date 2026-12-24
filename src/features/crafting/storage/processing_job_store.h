#pragma once
// A character's processing-station jobs, kept across a restart (migration 17,
// docs/crafting-wire.md "Processing stations"). One row per job; the job's FCraftItemState is
// stored in its archive encoding (CraftItemStateCodec::write_state) with the rolls always
// written, so a job in progress and a finished one are the same row.
#include "features/crafting/wire/craft_item_state_codec.h"
#include "storage/postgres/connection.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace aoc::storage::pg {

/// One stack a job took when it was queued: refunded in full on orphan station loss (migration 87),
/// and non-reagent entries refunded on player cancel under `processing_cancel_refund` = "materials" (#1537).
struct ProcessingJobTaken {
    uint64_t item_id = 0;
    std::optional<uint32_t> quality;  // the stack's ItemCreationState quality; none for a stack without one
    uint32_t quantity = 0;
    bool reagent = false;             // Fixed reagent take: refunded on orphan loss, kept on player cancel
    bool operator==(const ProcessingJobTaken&) const = default;
};

/// `processing_jobs.taken`'s text: `item:quality:quantity[:r]` per stack, hex item, `-` for no quality,
/// `:r` suffix when `reagent` is true, comma separated; '' for none.
inline std::string encode_taken(const std::vector<ProcessingJobTaken>& taken) {
    std::string out;
    for (const auto& t : taken) {
        if (!out.empty()) out += ',';
        char text[64];
        std::snprintf(text, sizeof text, "%llx:", static_cast<unsigned long long>(t.item_id));
        out += text;
        out += t.quality ? std::to_string(*t.quality) : std::string("-");
        out += ':' + std::to_string(t.quantity);
        if (t.reagent) out += ":r";
    }
    return out;
}
/// The inverse; throws std::invalid_argument on text it did not write.
inline std::vector<ProcessingJobTaken> decode_taken(const std::string& text) {
    std::vector<ProcessingJobTaken> out;
    size_t at = 0;
    while (at < text.size()) {
        const auto comma = std::min(text.find(',', at), text.size());
        const auto entry = text.substr(at, comma - at);
        const auto first = entry.find(':'), second = entry.find(':', first == std::string::npos ? first : first + 1);
        if (first == std::string::npos || second == std::string::npos || !first || second == first + 1 ||
            second + 1 == entry.size())
            throw std::invalid_argument("A processing job's taken stack is not item:quality:quantity: " + entry);
        const auto third = entry.find(':', second + 1);
        if (third != std::string::npos && (third == second + 1 || entry.substr(third + 1) != "r"))
            throw std::invalid_argument("A processing job's taken stack has junk: " + entry);
        const auto number = [&](const std::string& digits, int base) {
            size_t used = 0;
            const auto value = std::stoull(digits, &used, base);
            if (used != digits.size()) throw std::invalid_argument("A processing job's taken stack has junk: " + entry);
            return value;
        };
        ProcessingJobTaken t;
        t.item_id = number(entry.substr(0, first), 16);
        const auto quality = entry.substr(first + 1, second - first - 1);
        if (quality != "-") t.quality = static_cast<uint32_t>(number(quality, 10));
        const auto qty_end = third == std::string::npos ? entry.size() : third;
        t.quantity = static_cast<uint32_t>(number(entry.substr(second + 1, qty_end - second - 1), 10));
        t.reagent = third != std::string::npos;
        out.push_back(t);
        at = comma + 1;
    }
    return out;
}

/// A job's base output: the item and quality its 192's XpRolls were read at when it was queued (CraftPlan::output_item and
/// its quality, before any Processing Rarity upgrade). Retained on the stored row for history and compatibility;
/// claims pay the queue-time `xp_rolls` directly (`ProcessingJobs::awards_of`, #1512).
struct ProcessingJobBase {
    uint64_t item = 0;
    uint32_t quality = 0;
    bool operator==(const ProcessingJobBase&) const = default;
};

struct ProcessingJobRecord {
    std::string character_id;
    std::string station_key;  // PlotActors::Station::key, the station actor's stable spawn key
    int64_t seq = 0;          // queue order within the character
    // When the job runs from: max(queue time, the previous job's end at the station), fixed at queue time.
    double effective_start = 0;
    // start_time is the queue time; status is not stored (the clock derives it); the rolls are always set.
    aoc::protocol::emit::CraftItemState state;
    // What the job took at queue time (migration 87): refunded when its station is gone. Empty for a job queued before.
    std::vector<ProcessingJobTaken> taken;
    // Kept after the state in the same `state` bytea (ProcessingJobStore::encode_state). None for a job queued before.
    std::optional<ProcessingJobBase> base;
};

class ProcessingJobStore {
public:
    /// The encoding `state` is stored in (migration 18, `processing_jobs.format`): 1 = CraftItemStateCodec::write_state
    /// with the rolls always written, its start_time in Unix seconds; 2 = the same, its start_time Unix seconds less
    /// kFixedEpoch; 3 = the same, its start_time in Unix seconds again (migration 233 moved every stored time
    /// to Unix, `effective_start` included). load reads all three and writes a format 1 or 2 row back as 3. Bump it with
    /// a codec change that old rows do not survive.
    /// A state of format 2 or later may be followed, from its next whole byte, by the job's base output (`encode_state`):
    /// a row without it reads as before, and a server that knows nothing of it stops reading at the state's end, so
    /// neither side needs a bump.
    static constexpr int kStateFormat = 3;
    static constexpr int kFixedEpochStateFormat = 2;
    static constexpr int kUnixStateFormat = 1;
    /// What format 2 subtracted from Unix time: the synchronized clock's fixed epoch between migrations 232 and 233.
    static constexpr int64_t kFixedEpoch = 1'788'200'000;
    /// How far migration 232 had moved that epoch: a format-2 state written before it is on kFixedEpoch less this, since
    /// 232 shifted the `effective_start` column but cannot reach the queue time packed into the bytea (#2097).
    static constexpr double kReepoch232Shift = 7'200'000.0;
    /// The tag byte that opens the base output after the state: then the item (u64) and the quality (u32), little-endian.
    static constexpr uint8_t kBaseTag = 1;

    /// `state` as the `state` column holds it ("\x" + hex, Postgres' bytea input form): CraftItemStateCodec::write_state
    /// with the rolls written (Status Complete), then `base` when there is one.
    static std::string encode_state(aoc::protocol::emit::CraftItemState state, const std::optional<ProcessingJobBase>& base);
    /// The inverse. Bytes after the state that are not a base output are left unread, as a server before it leaves the
    /// base output. Throws on text that is not a bytea or a state that does not decode.
    static std::pair<aoc::protocol::emit::CraftItemState, std::optional<ProcessingJobBase>> decode_state(const std::string& text);

    /// A format-2 state's queue time in Unix seconds, `effective_start` being the row's column (Unix since migration 233).
    /// effective_start is max(queue time, the previous job's end), so the queue time is never later than it, except by
    /// up to a duration that `!finishjobs` (effective_start moved back by the duration) leaves. One that would come out
    /// more than half of 232's shift past effective_start is therefore from before 232. 0 (unset) stays 0.
    static double unix_queue_time(double queue_time, double effective_start);

    explicit ProcessingJobStore(Database& database) : database_(database) {}

    /// The character's jobs in queue order. A row that cannot be read (another format, undecodable) is skipped
    /// with a log line, so one bad job does not take the character's others with it.
    std::vector<ProcessingJobRecord> load(const std::string& character_id);
    /// Inserts the job, or replaces it (same craft id) whole.
    void save(const ProcessingJobRecord& job);
    /// The same statement in the caller's open transaction: a queued job is stored with the materials it takes and the
    /// fee it charges (CharacterPersistence::store_with_money's `also`).
    static void write(Session& session, const ProcessingJobRecord& job);
    void remove(const std::string& craft_id);
    /// The character's job `craft_id` deleted in the caller's open transaction: a Claim to Warehouse's, beside the warehouse rows it writes
    /// (processing_warehouse.inl). True when the row went; false when there was none (claimed or cancelled already), which the caller turns
    /// into a rollback, so a claim never pays twice.
    static bool remove(Session& session, const std::string& character_id, const std::string& craft_id);

private:
    Database& database_;
};

}  // namespace aoc::storage::pg
