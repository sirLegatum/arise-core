#pragma once
// A player's processing jobs (docs/crafting.md C3): the queue at each
// processing station, as a pure state machine -- the clock is passed in, so
// test_processing_jobs holds it to retail's jobs without a server.
//
// What retail does (design generator, verify-wire; section 3.3):
//
//  * A 943 at a processing station queues ONE job of Quantity units. Its
//    materials and its fee (Quantity x the unit fee) are taken when it is
//    queued, and its outputs and XP rolled then (ItemRolls, XpRolls,
//    PlayerLevelAtQueue): the Complete 299 carries them, the claim grants
//    them.
//  * StartTime is the queue moment rounded UP to a whole second (3 samples
//    0.27-0.42 s ahead, verify-wire/v3_clock.txt), on the clock ClientSetTime
//    260 gave the client; Duration is BaseDuration x Quantity (granite x138:
//    8280 s = 60 x 138) x the crafter's Processing Speed factor, fixed at
//    the queue (1 with no rating; f424's rating sum 450 made 10 oak 235.25 s,
//    not 300: processing_duration, docs/crafting.md "Processing Speed").
//  * One job runs at a station at a time (the definition's
//    simultaneous_jobs, 1). A job queued while one runs is Pending; the
//    station definition's `queue_size` (t76, 1 at every T1 station) bounds
//    the Pending ones -- the running job is not counted, so 1 running + 1
//    pending is allowed and a third is refused
//    (verify-wire/fixtures/station_queue_defs.json).
//  * At a job's end it is Complete, and the next Pending one is promoted to
//    InProgress with StartTime the previous end (resonite pkt262).
//  * The player claims a Complete job (842, RequestType 4): the ItemRolls go
//    to the bags as new stacks, and the job is gone. A job waits for its
//    claim as long as it takes (retail claimed one 14.3 days after its end).
//
// ItemRolls: every `All` output x Quantity; each random reward container
// picked once per job, its items x Quantity; a t99 table (Multinomial)
// rolled once a unit -- Crush's
// Copper/Zinc/Tendonite/Coal/nothing at 1/1/1/1/4. The job's base quality is
// the ceiling of the mean over the general-cost lines of each line's
// count-weighted curve floor of the band taken (retail's protocol-ref; 39 of
// 39 retail jobs, verify-wire/fixtures/processing_quality_jobs.json, whose
// inputs all sit at their bands' floors). That quality is the
// input rarity the Artisan_Processing_*_Quantity and _Rarity formulas roll
// against (design/stat-equations.json). At rating 0 both chances are 0, so a
// Novice job is unchanged. A rating rolls each output item for one rarity-band
// upgrade and one extra item. The planner works the base quality out
// (world/recipe_craft.h craft_base_quality).
#include "protocol/emit/craft_state_codec.h"
#include "features/crafting/data/recipe_distribution.h"
#include "features/crafting/data/reward_selection.h"
#include "world/artisan_xp.h"
#include "world/crafting_recipes.h"
#include "world/game_clock.h"
#include "world/processing_time.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <stdexcept>
#include <cmath>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <variant>
#include <vector>

namespace aoc::world {

using ProcessingJobStatus = protocol::emit::ProcessingJobStatus;

/// One output of a job, as its ItemRolls carry it: the stack it will be,
/// before the claim splits it at the stack limit and gives it new GUIDs.
struct ProcessingItemRoll {
    uint64_t item = 0;
    uint32_t quantity = 0;
    uint32_t quality = 1;
    std::string instance_id;  // 32 hex: the roll's own FItemInstance GUID on the wire
    uint64_t created = 0;     // FDateTime ticks: the made stacks' CreatedTime
    bool operator==(const ProcessingItemRoll&) const = default;
};

/// One stack's share a job took when it was queued: what a cancel gives back.
struct ProcessingTake {
    uint64_t item = 0;
    uint32_t quantity = 0;
    uint32_t quality = 1;
    bool operator==(const ProcessingTake&) const = default;
};

/// Takes eligible for a player cancel refund (#1537): omits fixed reagents
/// (`recipe->primary` items not also a direct general cost), keeping reagents
/// and fee. New jobs already skip Cost::Reagent when queued; this also filters
/// pre-patch stored rows.
inline std::vector<ProcessingTake> processing_cancel_refund_takes(const std::vector<ProcessingTake>& taken,
                                                                  const CraftingStationRecipe* recipe) {
    std::vector<ProcessingTake> out;
    for (const auto& t : taken) {
        if (recipe) {
            const bool is_reagent = std::any_of(recipe->primary.begin(), recipe->primary.end(),
                                                [&](const auto& r) { return r.item == t.item; });
            const bool is_general = std::any_of(recipe->general.begin(), recipe->general.end(),
                                                [&](const auto& g) { return !g.by_tags() && g.item == t.item; });
            if (is_reagent && !is_general) continue;
        }
        out.push_back(t);
    }
    return out;
}

struct ProcessingJob {
    std::string craft_id;        // 32 hex, the server's
    std::string transaction;     // 32 hex, the 943's ClientTransactionId
    std::string station;         // "<place>:<spawn hex>" (processing_station_key)
    uint64_t recipe = 0;
    uint32_t quantity = 1;
    double start_time = 0;       // synchronized seconds (world/game_clock.h): Unix time
    float duration = 0;          // seconds, all units
    ProcessingJobStatus status = ProcessingJobStatus::Pending;
    // The 943's selections, echoed in every state of the job.
    std::vector<protocol::emit::StationCraftResourceSelection> general, flexible;
    std::vector<protocol::emit::CraftTagSelection> tags;
    bool uses_exact_items = true;
    std::vector<ProcessingTake> taken;
    std::vector<protocol::emit::StationCraftXpRoll> xp_rolls;
    std::vector<ProcessingItemRoll> item_rolls;
    int32_t player_level = 1;
    int32_t node_xp = 0, guild_xp = 0;
    /// ECON-03: true from the job's enqueue until a save of it has gone through (ProcessingQueue::mark_stored). The server keeps a job
    /// whose save failed in memory alone (GameServer::store_processing_job), so it has no row for a claim's or a cancel's delete to
    /// find, and that is not a replay (processing_job_row_replayed). A job read from the store never has it: its row is there.
    bool never_stored = false;

    double end_time() const { return start_time + static_cast<double>(duration); }
    /// Seconds until it is done: 0 once due; its whole duration while Pending.
    double seconds_left(double now) const {
        if (status == ProcessingJobStatus::Pending) return duration;
        if (status != ProcessingJobStatus::InProgress) return 0;
        return std::max(0.0, end_time() - now);
    }
    bool open() const {
        return status == ProcessingJobStatus::Pending || status == ProcessingJobStatus::InProgress ||
               status == ProcessingJobStatus::Complete;
    }
};

/// ECON-03: whether the delete of `job`'s row says an earlier claim or cancel of it already went through. `removed` is what
/// craft.station_job_delete answered (StationProcessingJobStore::remove): whether this call deleted a row. A claim or a refund whose row
/// is already gone must grant nothing -- but only when the row was there to find: a job whose save never went through
/// (`never_stored`) has none, so for it a missing row is no replay and its claim or cancel goes through as it did before ECON-03.
inline bool processing_job_row_replayed(const ProcessingJob& job, bool removed) {
    return !removed && !job.never_stored;
}

/// Ends the transaction a claim or a refund rides in when the job's row was required and is gone. The one throw: a bag claim, a Claim
/// to Warehouse and a material refund call it inside their transaction (test_atomic_call_sites holds the three call sites).
inline void require_station_job_row(const ProcessingJob& job, bool removed) {
    if (processing_job_row_replayed(job, removed)) throw std::logic_error("the processing job's row is not there");
}

/// A processing station's key for its jobs: its place and spawn record,
/// "avens_end:0x5429e91722330026". The villages share spawn records, so the
/// place is part of it.
inline std::string processing_station_key(const std::string& place, uint64_t spawn) {
    char text[32];
    std::snprintf(text, sizeof text, "%#llx", static_cast<unsigned long long>(spawn));
    return place + ":" + text;
}

inline const char* processing_status_name(ProcessingJobStatus status) {
    return protocol::emit::processing_job_status_name(static_cast<uint8_t>(status));
}

/// The job as FCraftItemState carries it: its status, or `as` (a claim's
/// Claimed, a cancel's Cancelled); the rolls only when that is Complete.
inline protocol::emit::StationCraftItemState craft_item_state(const ProcessingJob& job,
                                                       std::optional<ProcessingJobStatus> as = std::nullopt) {
    namespace emit = protocol::emit;
    emit::StationCraftItemState state;
    state.recipe = job.recipe;
    state.start_time = job.start_time;
    state.duration = job.duration;
    state.quantity = static_cast<int32_t>(job.quantity);
    state.general = job.general;
    state.flexible = job.flexible;
    state.tags = job.tags;
    if (const auto words = emit::CraftStateCodec::guid_words(job.transaction)) state.transaction = *words;
    if (const auto words = emit::CraftStateCodec::guid_words(job.craft_id)) state.craft_id = *words;
    state.status = static_cast<uint8_t>(as.value_or(job.status));
    state.uses_exact_items = job.uses_exact_items ? 1 : 0;
    if (state.complete()) {
        state.xp_rolls = job.xp_rolls;
        for (const auto& roll : job.item_rolls) {
            emit::PlainItemWireState item;
            item.instance.id = roll.instance_id;
            item.instance.variant.item_id = roll.item;
            item.quantity = roll.quantity;
            item.quality = roll.quality;
            item.creation_time = roll.created;
            state.item_rolls.push_back(std::move(item));
        }
        state.node_xp = job.node_xp;
        state.guild_xp = job.guild_xp;
        state.player_level_at_queue = job.player_level;
    }
    return state;
}

/// The next rarity band's quality floor (gathering's quality values, and
/// xp_rarity_of_quality's bands). Rarity 5 and 6 have no upgrade in
/// Artisan_Processing_Rarity, so the quality is unchanged.
inline uint32_t processing_upgraded_quality(uint32_t quality) {
    const uint8_t rarity = xp_rarity_of_quality(quality);
    return rarity < 5 ? kXpRarityFloors[rarity] : quality;
}

/// Chances from Artisan_Processing_*_Quantity and _Rarity at the job's input
/// rarity, plus the Time formula's duration factor. Absent (or a 0 chance)
/// is the captured Novice job: no extra unit, no upgrade, duration unscaled.
struct ProcessingRatingEffects {
    double quantity_chance = 0;
    double rarity_chance = 0;
    double time_factor = 1;
    uint32_t upgraded_quality = 0;
};

/// `count` items of one output at `quality`, rolled with `effects` as every
/// processing station rolls them (docs/crafting.md "Processing ratings at every
/// station"): per item, an upgrade to `upgraded` -- only when it is above
/// `quality` -- at `rarity_chance`, then an extra item at `quantity_chance`, the
/// draws in that order and none for a chance of 0. The starting places
/// (roll_processing_items) and the town and plot benches
/// (features/crafting/net/processing_jobs.cpp) share it, so the rule cannot
/// drift between tiers.
struct RatedCount {
    uint32_t at_quality = 0;
    uint32_t at_upgraded = 0;
};
inline RatedCount roll_rated_count(uint64_t count, uint32_t quality, uint32_t upgraded, const ProcessingRatingEffects& effects,
                                   const std::function<double()>& uniform) {
    RatedCount out;
    for (uint64_t i = 0; i < count; ++i) {
        const bool raised = upgraded > quality && effects.rarity_chance > 0 && uniform && uniform() < effects.rarity_chance;
        auto& bucket = raised ? out.at_upgraded : out.at_quality;
        bucket += 1;
        if (effects.quantity_chance > 0 && uniform && uniform() < effects.quantity_chance) bucket += 1;
    }
    return out;
}

/// A job's Duration: BaseDuration x Quantity x the Time formula (1 at rating
/// 0, 0.84 at 316) x config/crafting.json's `processing_time_scale`.
inline float processing_duration(const CraftingStationRecipe& recipe, uint32_t units, double scale,
                                 double time_factor = 1.0) {
    if (!std::isfinite(time_factor) || time_factor <= 0) time_factor = 1.0;
    return static_cast<float>(recipe.base_duration_s * static_cast<double>(units) * scale * time_factor);
}

/// The ItemRolls of `units` of `recipe` at `quality`: every All output, one
/// pick per random reward container for the job, the t99 table rolled a unit
/// (roll_recipe_distribution, which the town and plot stations roll too), gathered
/// per item in the order first made. `uniform` is a draw in [0, 1).
/// `effects`, when set, rolls each output item (recipe count times queued
/// units) for an upgrade and an extra item. A count-5 cooking output is five
/// resources; the 2026-10-15 addendum rolls every resource in the batch.
inline std::vector<ProcessingItemRoll> roll_processing_items(
    const CraftingStationRecipe& recipe, uint32_t units, uint32_t quality, const std::function<double()>& uniform,
    const std::function<std::string()>& new_id, uint64_t created, const ProcessingRatingEffects* effects = nullptr) {
    std::vector<ProcessingItemRoll> rolls;
    const auto place = [&](uint64_t item, uint32_t count, uint32_t at_quality) {
        if (!item || !count) return;
        for (auto& roll : rolls)
            if (roll.item == item && roll.quality == at_quality) {
                roll.quantity += count;
                return;
            }
        rolls.push_back({item, count, at_quality, new_id ? new_id() : std::string{}, created});
    };
    const auto add = [&](uint64_t item, uint64_t count) {
        if (!effects || count == 0) {
            place(item, static_cast<uint32_t>(count), quality);
            return;
        }
        const uint32_t upgraded = effects->upgraded_quality;
        const auto rolled = roll_rated_count(count, quality, upgraded, *effects, uniform);
        place(item, rolled.at_quality, quality);
        place(item, rolled.at_upgraded, upgraded);
    };
    std::vector<CraftRewardSelection> selections;
    for (const auto& output : recipe.outputs)
        selections.push_back({output.selection, output.reward_group, output.reward_index,
                              output.weight, output.number_to_select});
    for (const auto index : select_craft_outputs(selections, uniform)) {
        const auto& output = recipe.outputs[index];
        add(output.item, static_cast<uint64_t>(output.count) * units);
    }
    if (recipe.distribution)
        for (const auto& byproduct : roll_recipe_distribution(*recipe.distribution, units, uniform))
            add(byproduct.item, byproduct.count);
    return rolls;
}

/// The XpRolls of a job of `units` of `recipe` at base quality `quality`:
/// the profession's (its t49 record) and Adventuring's, each Quantity x a
/// unit's whole value at the one band of that quality. `base_kill_xp` and
/// `tier_factor` are the two curves read at the player's level
/// (artisan_xp.h); `rating_factor` the crafter's artisan rating factor when
/// the job is queued (world/artisan_rating.h), in the profession's roll
/// alone. None for a recipe without XP (the crates).
inline std::vector<protocol::emit::StationCraftXpRoll> roll_processing_xp(const CraftingStationRecipe& recipe, uint32_t units,
                                                                   uint32_t quality, double base_kill_xp,
                                                                   double tier_factor, double rating_factor = 1.0) {
    namespace emit = protocol::emit;
    std::vector<emit::StationCraftXpRoll> rolls;
    if (!recipe.xp) return rolls;
    const auto rarity = xp_rarity_of_quality(quality);
    if (recipe.profession_id && !recipe.xp->profession.empty() && recipe.xp->profession[0] > 0)
        rolls.push_back({recipe.profession_id, emit::CraftStateCodec::kProfessionXpType,
                         static_cast<int64_t>(units) *
                             processing_profession_xp(recipe.xp->profession[0], rarity, rating_factor)});
    if (!recipe.xp->adventuring_formula.empty() && base_kill_xp > 0)
        rolls.push_back({emit::CraftStateCodec::kAdventuringXpGuid, emit::CraftStateCodec::kAdventuringXpType,
                         static_cast<int64_t>(units) *
                             adventuring_xp(base_kill_xp, tier_factor, artisan_activity(recipe.xp->adventuring_formula),
                                            rarity)});
    return rolls;
}

/// One grant a claim makes from a job's XpRolls (docs/crafting.md C4):
/// Adventuring's roll to Adventuring; the profession's -- keyed by its t49
/// record, as retail keys it on the wire -- to the LevelingTypeDef the
/// recipes name for that profession (CraftingRecipes::leveling_type_of).
/// `leveling_type` 0: a profession no recipe names, granted nothing.
struct ClaimXpGrant {
    bool adventuring = false;
    uint64_t profession = 0;     // the roll's t49; 0 for Adventuring
    uint64_t leveling_type = 0;  // where a profession's goes
    int64_t amount = 0;
};
/// Every grant a claim of a job with `rolls` makes, in the rolls' order;
/// nothing for a roll of 0 or less. Retail stores the roll uncapped and caps
/// only when it grants, so the cap is the caller's, at the grant.
inline std::vector<ClaimXpGrant> claim_xp_grants(const std::vector<protocol::emit::StationCraftXpRoll>& rolls,
                                                 const CraftingRecipes& recipes) {
    std::vector<ClaimXpGrant> grants;
    for (const auto& roll : rolls) {
        if (roll.amount <= 0) continue;
        ClaimXpGrant grant;
        grant.amount = roll.amount;
        if (roll.xp_guid == protocol::emit::CraftStateCodec::kAdventuringXpGuid) {
            grant.adventuring = true;
        } else {
            grant.profession = roll.xp_guid;
            grant.leveling_type = recipes.leveling_type_of(roll.xp_guid);
        }
        grants.push_back(grant);
    }
    return grants;
}

/// A claim's 240 ClientRecieveBatchedStorageEvents: the Adds of what it made
/// (`events`, in the order made; `made` each new stack's instance id and
/// count, in that order; `rolls` each ItemRoll's count, whose stacks were
/// made in turn) as one batch a roll, the LAST roll first -- copper ingot
/// pkt149 the slag, then pkt150 the ingot -- and a batch for each container
/// a roll's stacks went to (red ink x59: two stacks in one batch, the third
/// in the next, pkt695/698). The containers of a roll go in the order the
/// events name them, or, with `order` (a Claim to Warehouse's: each roll's
/// containers, by storage ObjectId, in the order its stacks went in), in
/// that order -- R14's "containers in the order the stacks went in".
inline std::vector<std::vector<protocol::emit::ItemStorageEventWire>> processing_claim_batches(
    const std::vector<protocol::emit::ItemStorageEventWire>& events,
    const std::vector<std::pair<std::string, uint32_t>>& made, const std::vector<uint32_t>& rolls,
    const std::vector<std::vector<uint64_t>>& order = {}) {
    std::map<std::string, size_t> roll_of;
    size_t roll = 0;
    uint64_t filled = 0;
    for (const auto& [id, quantity] : made) {
        while (roll + 1 < rolls.size() && filled >= rolls[roll]) {
            ++roll;
            filled = 0;
        }
        roll_of[id] = roll;
        filled += quantity;
    }
    std::vector<std::vector<protocol::emit::ItemStorageEventWire>> batches;
    for (size_t r = rolls.size(); r-- > 0;) {
        std::vector<std::pair<uint64_t, std::vector<protocol::emit::ItemStorageEventWire>>> by_container;
        for (const auto& event : events) {
            if (!event.item) continue;
            const auto it = roll_of.find(event.item->instance.id);
            if (it == roll_of.end() || it->second != r) continue;
            const uint64_t container = event.targets.empty() ? 0 : event.targets[0].storage.ObjectId;
            auto group = std::find_if(by_container.begin(), by_container.end(),
                                      [&](const auto& g) { return g.first == container; });
            if (group == by_container.end()) {
                by_container.emplace_back(container, std::vector<protocol::emit::ItemStorageEventWire>{});
                group = std::prev(by_container.end());
            }
            group->second.push_back(event);
        }
        if (r < order.size()) {
            const auto rank = [&](uint64_t container) {
                return static_cast<size_t>(std::find(order[r].begin(), order[r].end(), container) - order[r].begin());
            };
            std::stable_sort(by_container.begin(), by_container.end(),
                             [&](const auto& a, const auto& b) { return rank(a.first) < rank(b.first); });
        }
        for (auto& [container, group] : by_container) batches.push_back(std::move(group));
    }
    return batches;
}

struct ProcessingRefusal {
    std::string callout;  // what the player is told
    std::string why;      // what the log says
};

/// One character's jobs, at every station, in the order they were queued.
class ProcessingQueue {
public:
    struct Transition {
        std::string craft_id;
        std::string station;
        ProcessingJobStatus from, to;
    };

    const std::vector<ProcessingJob>& jobs() const { return jobs_; }
    bool empty() const { return jobs_.empty(); }
    /// The jobs the store holds, read at the first look (their rows are there: `never_stored` stays false).
    void restore(std::vector<ProcessingJob> jobs) { jobs_ = std::move(jobs); }
    /// The store's jobs, read again in the session that holds this queue (a claim or a cancel ended in doubt or found its row gone):
    /// the store says what is left, except for the open jobs only this queue holds (`never_stored`: their save failed), which no row
    /// speaks for. Those stay where they were queued, so the next job to start is the one the player queued first; a job the store
    /// holds too is the store's.
    void reread(std::vector<ProcessingJob> stored) {
        const auto row_of = [&](const std::string& craft_id) {
            return std::find_if(stored.begin(), stored.end(), [&](const ProcessingJob& row) { return row.craft_id == craft_id; });
        };
        std::vector<ProcessingJob> merged;
        for (auto& job : jobs_) {
            if (const auto row = row_of(job.craft_id); row != stored.end()) {
                merged.push_back(std::move(*row));
                stored.erase(row);
            } else if (job.never_stored && job.open()) {
                merged.push_back(std::move(job));
            }
        }
        for (auto& row : stored) merged.push_back(std::move(row));   // rows this queue never held
        jobs_ = std::move(merged);
    }
    void clear() { jobs_.clear(); }
    /// A save of `craft_id` went through: its row is there from now on, so the delete at its claim or cancel must find it again
    /// (ProcessingJob::never_stored, processing_job_row_replayed). A save that failed leaves the mark as it was.
    void mark_stored(const std::string& craft_id) {
        for (auto& job : jobs_)
            if (job.craft_id == craft_id) job.never_stored = false;
    }

    /// The jobs at `station` not yet claimed or cancelled, in queue order.
    std::vector<const ProcessingJob*> at(const std::string& station) const {
        std::vector<const ProcessingJob*> out;
        for (const auto& job : jobs_)
            if (job.station == station && job.open()) out.push_back(&job);
        return out;
    }
    const ProcessingJob* find(const std::string& craft_id) const {
        for (const auto& job : jobs_)
            if (job.craft_id == craft_id) return &job;
        return nullptr;
    }
    /// By its transaction, when the craft id is not known (a cancel).
    const ProcessingJob* find_transaction(const std::string& transaction) const {
        for (const auto& job : jobs_)
            if (job.transaction == transaction) return &job;
        return nullptr;
    }
    size_t count(const std::string& station, ProcessingJobStatus status) const {
        return static_cast<size_t>(std::count_if(jobs_.begin(), jobs_.end(), [&](const ProcessingJob& job) {
            return job.station == station && job.status == status;
        }));
    }

    /// Whether another job may be queued at `station`: not when its Pending
    /// jobs already fill `queue_size` (the running one is not counted).
    std::optional<ProcessingRefusal> admits(const std::string& station, uint32_t queue_size) const {
        const auto pending = count(station, ProcessingJobStatus::Pending);
        const bool running = count(station, ProcessingJobStatus::InProgress) > 0;
        if (running && pending >= queue_size)
            return ProcessingRefusal{"This station's queue is full.",
                                     "one job runs and " + std::to_string(pending) + " wait at " + station +
                                         ", the station's queue_size is " + std::to_string(queue_size)};
        return std::nullopt;
    }

    /// Queues `job` at `now`: InProgress when nothing runs at its station,
    /// else Pending; StartTime `now` rounded up to a whole second. The job is never_stored until a save of it goes through.
    const ProcessingJob& enqueue(ProcessingJob job, double now) {
        job.never_stored = true;
        job.start_time = std::ceil(now);
        job.status = count(job.station, ProcessingJobStatus::InProgress) ? ProcessingJobStatus::Pending
                                                                         : ProcessingJobStatus::InProgress;
        jobs_.push_back(std::move(job));
        return jobs_.back();
    }

    /// Every running job past its end becomes Complete, and its station's
    /// next Pending job starts at that end -- again and again while that one
    /// is past its end too. A station with a job waiting and none running
    /// starts the first at `now`. The changes, in the order they happened.
    std::vector<Transition> advance(double now) {
        std::vector<Transition> out;
        for (bool changed = true; changed;) {
            changed = false;
            for (auto& job : jobs_) {
                if (job.status != ProcessingJobStatus::InProgress || job.end_time() > now) continue;
                job.status = ProcessingJobStatus::Complete;
                out.push_back({job.craft_id, job.station, ProcessingJobStatus::InProgress, ProcessingJobStatus::Complete});
                if (auto* next = next_pending(job.station)) {
                    next->status = ProcessingJobStatus::InProgress;
                    next->start_time = job.end_time();
                    out.push_back({next->craft_id, next->station, ProcessingJobStatus::Pending,
                                   ProcessingJobStatus::InProgress});
                }
                changed = true;
            }
        }
        std::set<std::string> stations;
        for (const auto& job : jobs_) stations.insert(job.station);
        for (const auto& station : stations)
            if (!count(station, ProcessingJobStatus::InProgress))
                if (auto* next = next_pending(station)) {
                    next->status = ProcessingJobStatus::InProgress;
                    next->start_time = std::ceil(now);
                    out.push_back({next->craft_id, station, ProcessingJobStatus::Pending, ProcessingJobStatus::InProgress});
                }
        return out;
    }

    /// Every job not yet done made done now (`!finishjobs`): Complete, its
    /// StartTime moved back so it ends now.
    std::vector<Transition> finish_all(double now) {
        std::vector<Transition> out;
        for (auto& job : jobs_) {
            if (job.status != ProcessingJobStatus::InProgress && job.status != ProcessingJobStatus::Pending) continue;
            out.push_back({job.craft_id, job.station, job.status, ProcessingJobStatus::Complete});
            job.status = ProcessingJobStatus::Complete;
            job.start_time = now - static_cast<double>(job.duration);
        }
        return out;
    }

    /// Why the job `craft_id`, named with its transaction at `station`,
    /// cannot be claimed; nothing when it can (a Complete job).
    std::optional<ProcessingRefusal> claimable(const std::string& craft_id, const std::string& transaction,
                                               const std::string& station) const {
        const auto* job = find(craft_id);
        if (!job) return ProcessingRefusal{"That job is not yours to claim.", "no job " + craft_id + " is queued"};
        if (job->transaction != transaction)
            return ProcessingRefusal{"That job is not yours to claim.",
                                     "job " + craft_id + "'s transaction is " + job->transaction + ", the 842 names " +
                                         transaction};
        if (job->station != station)
            return ProcessingRefusal{"That job was queued at another station.",
                                     "job " + craft_id + " is at " + job->station + ", the 842 names " + station};
        if (job->status != ProcessingJobStatus::Complete)
            return ProcessingRefusal{"That job is not done yet.",
                                     "job " + craft_id + " is " + processing_status_name(job->status)};
        return std::nullopt;
    }

    /// 842 Claimed: the job taken out of the queue, once `claimable` says so.
    std::variant<ProcessingJob, ProcessingRefusal> claim(const std::string& craft_id, const std::string& transaction,
                                                         const std::string& station) {
        if (auto refusal = claimable(craft_id, transaction, station)) return *refusal;
        const auto it = std::find_if(jobs_.begin(), jobs_.end(),
                                     [&](const ProcessingJob& job) { return job.craft_id == craft_id; });
        ProcessingJob job = std::move(*it);
        jobs_.erase(it);
        return job;
    }

    /// The job a cancel names: by its craft id, else its transaction.
    const ProcessingJob* cancelled_job(const std::string& craft_id, const std::string& transaction) const {
        if (!craft_id.empty())
            if (const auto* job = find(craft_id)) return job;
        return transaction.empty() ? nullptr : find_transaction(transaction);
    }
    /// Why that job cannot be cancelled at `station`; nothing when it can (a
    /// job waiting or running there). A Complete job is claimed instead.
    std::optional<ProcessingRefusal> cancellable(const std::string& craft_id, const std::string& transaction,
                                                 const std::string& station) const {
        const auto* job = cancelled_job(craft_id, transaction);
        if (!job)
            return ProcessingRefusal{"That job is not yours to cancel.",
                                     "no job " + craft_id + " (transaction " + transaction + ") is queued"};
        if (job->station != station)
            return ProcessingRefusal{"That job was queued at another station.",
                                     "job " + job->craft_id + " is at " + job->station + ", the 842 names " + station};
        if (job->status == ProcessingJobStatus::Complete)
            return ProcessingRefusal{"That job is done: claim it instead.", "job " + job->craft_id + " is Complete"};
        return std::nullopt;
    }

    /// 842 Cancelled: the job taken out of the queue, once `cancellable`
    /// says so; its station's next job starts at `now` when it was the
    /// running one (`promoted` says which).
    std::variant<ProcessingJob, ProcessingRefusal> cancel(const std::string& craft_id, const std::string& transaction,
                                                          const std::string& station, double now,
                                                          std::vector<Transition>* promoted = nullptr) {
        if (auto refusal = cancellable(craft_id, transaction, station)) return *refusal;
        const auto* named = cancelled_job(craft_id, transaction);
        const auto it = jobs_.begin() + (named - jobs_.data());
        const bool was_running = it->status == ProcessingJobStatus::InProgress;
        ProcessingJob job = std::move(*it);
        jobs_.erase(it);
        if (was_running)
            if (auto* next = next_pending(job.station)) {
                next->status = ProcessingJobStatus::InProgress;
                next->start_time = std::ceil(now);
                if (promoted)
                    promoted->push_back({next->craft_id, next->station, ProcessingJobStatus::Pending,
                                         ProcessingJobStatus::InProgress});
            }
        return job;
    }

    /// A job taken out whatever its state (`!clearjobs`, one at a time).
    std::optional<ProcessingJob> remove(const std::string& craft_id) {
        const auto it = std::find_if(jobs_.begin(), jobs_.end(),
                                     [&](const ProcessingJob& job) { return job.craft_id == craft_id; });
        if (it == jobs_.end()) return std::nullopt;
        ProcessingJob job = std::move(*it);
        jobs_.erase(it);
        return job;
    }

private:
    ProcessingJob* next_pending(const std::string& station) {
        for (auto& job : jobs_)
            if (job.station == station && job.status == ProcessingJobStatus::Pending) return &job;
        return nullptr;
    }
    std::vector<ProcessingJob> jobs_;
};

// ---- the stored form (migration 43, storage/postgres/processing_job_store.h)

namespace processing_json {

inline std::string hex(uint64_t value) {
    char text[24];
    std::snprintf(text, sizeof text, "%#llx", static_cast<unsigned long long>(value));
    return text;
}
inline uint64_t id(const nlohmann::json& value) {
    if (value.is_number_unsigned()) return value.get<uint64_t>();
    return std::stoull(value.get<std::string>(), nullptr, 16);
}

inline nlohmann::json selection(const protocol::emit::StationCraftResourceSelection& s) {
    nlohmann::json costs = nlohmann::json::array();
    for (const auto& c : s.costs) costs.push_back({c.rarity, c.count, c.from_warehouse});
    return {{"item", hex(s.item)}, {"costs", std::move(costs)}};
}
inline protocol::emit::StationCraftResourceSelection selection(const nlohmann::json& row) {
    protocol::emit::StationCraftResourceSelection s;
    s.item = id(row.at("item"));
    for (const auto& c : row.at("costs"))
        s.costs.push_back({c.at(0).get<uint8_t>(), c.at(1).get<int32_t>(), c.at(2).get<bool>()});
    return s;
}

}  // namespace processing_json

/// The job's 943 selections and takes, as migration 43's `selections` column
/// holds them.
inline nlohmann::json processing_selections_json(const ProcessingJob& job) {
    using namespace processing_json;
    nlohmann::json general = nlohmann::json::array(), flexible = nlohmann::json::array(),
                   tags = nlohmann::json::array(), taken = nlohmann::json::array();
    for (const auto& s : job.general) general.push_back(selection(s));
    for (const auto& s : job.flexible) flexible.push_back(selection(s));
    for (const auto& t : job.tags) {
        nlohmann::json resources = nlohmann::json::array();
        for (const auto& s : t.resources) resources.push_back(selection(s));
        tags.push_back({{"resources", std::move(resources)}, {"tags", t.tags}});
    }
    for (const auto& t : job.taken) taken.push_back({{"item", hex(t.item)}, {"quantity", t.quantity}, {"quality", t.quality}});
    return {{"general", std::move(general)}, {"flexible", std::move(flexible)}, {"tags", std::move(tags)},
            {"taken", std::move(taken)}, {"uses_exact_items", job.uses_exact_items}};
}
inline void read_processing_selections(ProcessingJob& job, const nlohmann::json& document) {
    using namespace processing_json;
    for (const auto& row : document.value("general", nlohmann::json::array())) job.general.push_back(selection(row));
    for (const auto& row : document.value("flexible", nlohmann::json::array())) job.flexible.push_back(selection(row));
    for (const auto& row : document.value("tags", nlohmann::json::array())) {
        protocol::emit::CraftTagSelection t;
        for (const auto& s : row.at("resources")) t.resources.push_back(selection(s));
        t.tags = row.value("tags", std::vector<std::string>{});
        job.tags.push_back(std::move(t));
    }
    for (const auto& row : document.value("taken", nlohmann::json::array()))
        job.taken.push_back({id(row.at("item")), row.at("quantity").get<uint32_t>(), row.value("quality", 1u)});
    job.uses_exact_items = document.value("uses_exact_items", true);
}
inline nlohmann::json processing_item_rolls_json(const ProcessingJob& job) {
    nlohmann::json out = nlohmann::json::array();
    for (const auto& r : job.item_rolls)
        out.push_back({{"item", processing_json::hex(r.item)}, {"quantity", r.quantity}, {"quality", r.quality},
                       {"instance_id", r.instance_id}, {"created", std::to_string(r.created)}});
    return out;
}
inline void read_processing_item_rolls(ProcessingJob& job, const nlohmann::json& document) {
    for (const auto& row : document) {
        ProcessingItemRoll roll;
        roll.item = processing_json::id(row.at("item"));
        roll.quantity = row.at("quantity").get<uint32_t>();
        roll.quality = row.value("quality", 1u);
        roll.instance_id = row.value("instance_id", std::string{});
        roll.created = std::stoull(row.value("created", std::string("0")));
        if (!roll.item || !roll.quantity) throw std::invalid_argument("An item roll names an item and a count");
        job.item_rolls.push_back(std::move(roll));
    }
}
inline nlohmann::json processing_xp_rolls_json(const ProcessingJob& job) {
    nlohmann::json out = nlohmann::json::array();
    for (const auto& r : job.xp_rolls)
        out.push_back({{"guid", processing_json::hex(r.xp_guid)}, {"type", processing_json::hex(r.xp_type)},
                       {"amount", r.amount}});
    return out;
}
inline void read_processing_xp_rolls(ProcessingJob& job, const nlohmann::json& document) {
    for (const auto& row : document)
        job.xp_rolls.push_back({processing_json::id(row.at("guid")), processing_json::id(row.at("type")),
                                row.at("amount").get<int64_t>()});
}

}  // namespace aoc::world
