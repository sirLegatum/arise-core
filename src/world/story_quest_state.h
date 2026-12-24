#pragma once
// A character's story quests (docs/starter-quests.md "Story quests"): which
// it has taken, where each objective stands, what it has completed, its
// player variables -- and how each goes on the wire, as the commissions'
// do (world/commission_state.h): the QuestConsumerComponent's
// FNarrativeQuestInstance (field 2), its objectives' map markers (field 3)
// and its variables (field 4).
// Pure: no clock (the synchronized seconds are passed in), no GUIDs of its
// own making (the server mints them), no store, no dice (a quest's reward
// is rolled by the caller and handed in).
//
// The rules are retail's design data run as written (world/
// story_quest_catalog.h):
//  * a quest starts when its ActivationRule passes -- granted by a zone of
//    influence (1400 on entering the Ruins of Aela, 1401 the Divine Gate) or
//    accepted from a character -- and not while it runs, nor again once
//    completed unless it repeats. It starts Active; its objectives start as
//    their defaults say: an awake one Active (its OnStart actions run), a
//    hidden one Hidden. Its own OnStart actions run first (1400's sets
//    WelcomeToVerra, which its rule asks to be 0: it is granted once).
//  * an objective counts while it is Active and not done: a kill of a
//    creature spawned from its sets, a dialogue action naming it, an
//    attunement at its Emberspring, reaching its area, holding its items. At
//    its count it succeeds: Completed and Succeeded 1, Active 0, and its
//    OnSuccess actions run -- the 1400 fork is nothing else: Bronsen's
//    objective succeeds "Meet with a Gatewatcher", reveals and activates the
//    Wretched Goblins, fails al-Shaari's and sets PickedLionhold -- and its
//    rewards are handed out (the medallion, the mount).
//  * a failed objective is Failed 1, Active 0, Completed 0 (al-Shaari's,
//    once Bronsen's path is taken: his greeting asks Completed, and must not
//    take a Kaelar player for one of his).
//  * the quest completes when an objective that completes it succeeds (or,
//    in a quest none of whose objectives does, when every objective it
//    needs has): its OnSuccess actions run, its reward is paid, it leaves
//    the journal and is remembered as completed.
//  * a quest that leaves the journal -- completed, failed or abandoned --
//    takes its quest items with it: the items whose records' DeleteOnQuests-
//    RemovedData names it (StoryQuest::quest_items; 1421's Robed Stranger's
//    Orders and Foul-smelling Powder, which no action of it takes back).
//  * a quest that cannot be abandoned (1400, 1401) is not; a sub quest and
//    the running quest that waits for it are abandoned together.
//
// The variables are retail's (the Emberspring revive's world entry, pkt476,
// holds RVR_FTUE_QST_1113 with 46): the quest's Completed, Active, Failed,
// Paused, then each objective in the quest's order its Completed, Active,
// Failed, Succeeded, Hidden, Count, Awake. Field 2 lists every objective of
// the quest, one not yet activated with StartTime -1 (pkt476's
// ReturnToShaperTova), one succeeded with bRewardAggregated.
#include "protocol/emit/quest_codec.h"
#include "world/commission_state.h"
#include "world/dialogue_requirements.h"
#include "world/goto_arrival.h"
#include "world/loot_pile.h"
#include "world/story_quest_catalog.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <deque>
#include <functional>
#include <list>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>
#include <fmt/format.h>
#include <nlohmann/json.hpp>

namespace aoc::world {

using StoryGuid = CommissionGuid;

enum class StoryQuestStatus : int { Active = 1, Completed = 2, Failed = 3 };

inline const char* story_status_name(StoryQuestStatus status) {
    switch (status) {
    case StoryQuestStatus::Active: return "Active";
    case StoryQuestStatus::Completed: return "Completed";
    case StoryQuestStatus::Failed: return "Failed";
    }
    return "Active";
}

struct StoryObjectiveState {
    uint64_t objective = 0;
    StoryGuid instance{};
    bool awake = false, active = false, hidden = false, completed = false, succeeded = false, failed = false;
    bool started = false;     // its OnStart actions ran
    uint32_t count = 0;
    double started_at = -1;   // synchronized seconds it was activated; -1 never (pkt476's -1.0)

    bool done() const { return completed || failed; }
    bool counting() const { return active && !done(); }
};

struct StoryRewardItem {
    uint64_t item = 0;
    uint32_t quantity = 1, quality = 1;
    bool operator==(const StoryRewardItem&) const = default;
};
struct StoryRewardXp {
    std::string type;         // Adventuring, NodeActivity, ...
    int64_t amount = 0;
    bool operator==(const StoryRewardXp&) const = default;
};
/// A quest's own reward as it was rolled when the quest began: what the
/// journal shows (FRewardInstance) and what completing it pays.
struct StoryReward {
    std::vector<StoryRewardItem> items;
    std::vector<StoryRewardXp> experience;
    int32_t node_xp = 0;
    std::vector<uint64_t> tables;
    bool operator==(const StoryReward&) const = default;
    int64_t xp(std::string_view type) const {
        int64_t out = 0;
        for (const auto& x : experience)
            if (x.type == type) out += x.amount;
        return out;
    }
};

// INFERRED generic-loot-pile persistence contract, not TreasureLootPile_C wire parity.
// Prepared keeps one roll and identity across retries; Committed is a terminal receipt,
// never a source from which to recreate an expired/looted pile. Contents use the existing
// ordinary LootPileItem shape (including variations and stable slot/item GUIDs).
enum class StoryTreasureLifecycle { Searching, DigPrepared, Committed, Cancelled };
struct StoryTreasurePile {
    StoryGuid instance{};
    double expires_at = 0; // synchronized clock seconds; C/D choose the lifetime
    std::map<uint32_t, LootPileItem> contents;
};
struct StoryTreasureState {
    uint32_t version = 1;
    uint64_t map_item = 0, map_type = 0;
    StoryGuid map_instance{};
    StoryTreasureRarity rarity = StoryTreasureRarity::Common;
    uint64_t objective = 0;
    StoryGuid objective_instance{};
    uint64_t socket = 0;
    std::string biome;
    std::array<double, 3> socket_position_cm{}, marker_center_cm{};
    StoryTreasureLifecycle lifecycle = StoryTreasureLifecycle::Searching;
    std::optional<StoryTreasurePile> pile;
};

struct StoryQuestInstance {
    StoryGuid instance{}, preview{};
    uint64_t quest = 0;
    uint64_t node = 0;      // NodeId: the city node of the zone it began in
    StoryQuestStatus status = StoryQuestStatus::Active;
    double started_at = 0, completed_at = 0;
    std::vector<StoryObjectiveState> objectives;
    StoryReward reward;
    std::optional<StoryTreasureState> treasure;
    /// The quest's own variables (IncrementQuestVariable: 1021's
    /// "CollectedFishing Gear", 1421's evidenceFound), which a Custom
    /// objective's LocalQuestVariable rule asks.
    std::map<std::string, int64_t> locals;

    StoryObjectiveState* objective(uint64_t id) {
        for (auto& o : objectives)
            if (o.objective == id) return &o;
        return nullptr;
    }
    const StoryObjectiveState* objective(uint64_t id) const {
        return const_cast<StoryQuestInstance*>(this)->objective(id);
    }
};

// Non-treasure quests retain absent-metadata legacy saves; scoped maps require their binding.
// Present-but-invalid treasure metadata throws, never catch and replace with nullopt (a reroll).
void story_validate_objectives_envelope(const nlohmann::json& column);
nlohmann::json story_treasure_json(const StoryQuestInstance& instance);
std::optional<StoryTreasureState> story_treasure_from_json(const nlohmann::json& column,
                                                         const StoryQuestInstance& instance);
void story_validate_treasure(const StoryQuestInstance& instance);
void story_validate_treasure(const StoryQuestInstance& instance, const StoryQuest& quest, const StoryTypes& types);
void story_validate_treasure(const StoryQuestInstance& instance, const StoryQuestCatalog& catalog);

/// A reward table to roll and hand out now: an objective's rewards, a
/// GrantItem action's.
struct StoryGrantRequest {
    uint64_t quest = 0, objective = 0, table = 0;
    std::string why;
};

/// Items a RemoveItem action takes back now: its count, or every one held.
struct StoryRemoveRequest {
    uint64_t item = 0;
    uint32_t quantity = 1;
    bool all = false;
    std::string why;
};

/// An ActivateSpawns or DeactivateSpawns action's population set, for the caller to hand to world/quest_spawns.h.
struct StorySpawnRequest {
    uint64_t set = 0;
    bool activate = true;
    std::string why;
    /// The acting action's `instanced` (StoryAction::instanced: the objective's bInstancedSpawns, widened to every action that
    /// names a set a per-character action names): the set is the character's own.
    bool instanced = false;
    /// The character whose book ran the action (StoryRun::character); empty when the run names none.
    std::string character;
    /// Whose set this is, for `QuestSpawns`: the character when the flag is set and the run names one, else empty -- a
    /// shared set.
    std::string owner() const { return instanced ? character : std::string{}; }
};

/// An AssignAlignment or UnassignAlignment action's alignment and the creature it is run on (the NPC of the dialogue),
/// for the caller to hand to world/creature_alignments.h. `actor` is zero when the talk has no NPC to name.
struct StoryAlignmentRequest {
    uint64_t actor = 0;
    uint64_t alignment = 0;
    bool assign = true;
    std::string why;
};

/// What an operation came to, in order, for the caller to carry out, send
/// and log.
struct StoryEffects {
    std::vector<std::string> said;           // every step, for the log
    std::vector<StoryGrantRequest> grants;   // reward tables to roll and give
    std::vector<StoryRemoveRequest> removes; // items to take back
    std::vector<StorySpawnRequest> spawns;   // population sets to stand or take away (ActivateSpawns, DeactivateSpawns)
    std::vector<StoryAlignmentRequest> alignments;   // a creature's alignments to change (AssignAlignment, UnassignAlignment)
    std::set<uint64_t> changed;              // quests whose items go again (fields 2, 3, 4)
    std::vector<uint64_t> started, completed, failed;
    std::vector<std::pair<uint64_t, uint64_t>> objectives_succeeded;  // (quest, objective)
    std::vector<std::string> toasts;
    std::set<std::string> variables;         // the player variables set
    bool any() const {
        return !said.empty() || !grants.empty() || !removes.empty() || !spawns.empty() || !alignments.empty() ||
               !changed.empty();
    }
    std::string text() const {
        std::string out;
        for (const auto& s : said) out += (out.empty() ? "" : "; ") + s;
        return out.empty() ? std::string("nothing") : out;
    }
};

/// The quest leaves the journal -- `how`: "is completed", "fails", "is
/// abandoned", "is forgotten" -- and its quest items go with it, as retail's
/// IQuestConsumerInterface::CleanUpQuestItems takes them: each item whose
/// record's DeleteOnQuestsRemovedData names the quest (StoryQuest::
/// quest_items), every one held (All) or one (OnlyOne), into `fx.removes`.
/// One already gone (the Suspicious Bread 1421's hand-over took) is simply
/// not held. A Custom one is said and left.
inline void story_quest_items_leave(const StoryQuest& quest, const std::string& how, StoryEffects& fx) {
    for (const auto& i : quest.quest_items) {
        if (i.custom) {
            fx.said.push_back(fmt::format("{} {}: its quest item {} (DeleteType Custom) is not taken", quest.name, how,
                                          i.display_name.empty() ? i.name : i.display_name));
            continue;
        }
        fx.removes.push_back({i.item, 1, i.all, fmt::format("{} {} (DeleteOnQuestsRemovedData)", quest.name, how)});
    }
}

/// What an operation runs with besides the book: the design data, the
/// time, the player (for an action's rule), and what the book cannot do
/// alone -- mint a GUID, roll a quest's reward for a quest an action starts.
struct StoryRun {
    const StoryQuestCatalog& catalog;
    double now = 0;
    const DialogueContext* player = nullptr;
    std::function<StoryGuid()> new_guid;
    std::function<StoryReward(const StoryQuest&)> roll_reward;
    uint64_t node = 0;      // the city node of the zone the character stands in: a quest started now takes it
    /// The character this book is (the store's character id): what an instanced ActivateSpawns / DeactivateSpawns is
    /// the character's own by (StorySpawnRequest::character). Empty: the run knows none, every set is shared.
    std::string character;
};

class StoryQuestBook {
public:
    // Actions that start actions nest this deep in one call stack; deeper
    // lists wait in a queue the event drains after, so a long chain runs to
    // its end without the stack growing with it (t_bbe9e1b9). A loop in the
    // data -- a quest that starts itself again, an objective reset and
    // succeeded again -- is stopped and said, not run until it overflows.
    static constexpr int kMaxDepth = 16;

    // ---- the store's view -----------------------------------------------------------------------
    void restore(std::vector<StoryQuestInstance> rows, std::map<std::string, int64_t> variables) {
        active_.clear();
        completed_.clear();
        failed_.clear();
        variables_ = std::move(variables);
        for (auto& row : rows) {
            if (row.status == StoryQuestStatus::Completed) completed_[row.quest] = row.completed_at;
            else if (row.status == StoryQuestStatus::Failed) failed_[row.quest] = row.completed_at;
            else active_.push_back(std::move(row));
        }
    }
    /// Reveals active, awake, hidden TurnIn sub-objectives that increment a visible
    /// Custom LocalQuestVariable parent objective when no action in the quest ever reveals them (#1679).
    void reconcile_revealed_turn_ins(const StoryQuestCatalog& catalog);
    /// One quest as its own durable write left it (#356's treasure accept, dig and abandon commit the instance
    /// themselves): an Active one replaces the running instance of that quest or joins the book; a Completed or Failed
    /// one leaves the running list for completed_/failed_. Nothing else in the book changes -- unlike restore().
    void adopt(StoryQuestInstance row) {
        active_.remove_if([&](const StoryQuestInstance& q) { return q.quest == row.quest || q.instance == row.instance; });
        if (row.status == StoryQuestStatus::Completed) completed_[row.quest] = row.completed_at;
        else if (row.status == StoryQuestStatus::Failed) failed_[row.quest] = row.completed_at;
        else active_.push_back(std::move(row));
    }
    void clear() {
        active_.clear();
        completed_.clear();
        failed_.clear();
        variables_.clear();
    }

    const std::list<StoryQuestInstance>& active() const { return active_; }
    const std::map<uint64_t, double>& completed() const { return completed_; }
    const std::map<uint64_t, double>& failed() const { return failed_; }
    const std::map<std::string, int64_t>& variables() const { return variables_; }

    StoryQuestInstance* find(uint64_t quest) {
        for (auto& q : active_)
            if (q.quest == quest && q.status == StoryQuestStatus::Active) return &q;
        return nullptr;
    }
    const StoryQuestInstance* find(uint64_t quest) const { return const_cast<StoryQuestBook*>(this)->find(quest); }
    StoryQuestInstance* find_instance(const StoryGuid& instance) {
        for (auto& q : active_)
            if (q.instance == instance) return &q;
        return nullptr;
    }
    bool was_completed(uint64_t quest) const { return completed_.count(quest) > 0; }

    int64_t variable(std::string_view name) const {
        const auto it = variables_.find(std::string(name));
        return it == variables_.end() ? 0 : it->second;
    }

    // ---- what a dialogue or a rule asks -------------------------------------------------------------
    /// EQuestStateQueryType: Available (it could start now), Active,
    /// Completed, Failed, ReadyForHandIn (no hand-in here: 0).
    std::optional<int64_t> quest_state(const StoryQuestCatalog& catalog, uint64_t quest, std::string_view query,
                                       const DialogueContext* player) const {
        if (query == "Active") return find(quest) ? 1 : 0;
        if (query == "Completed") return was_completed(quest) ? 1 : 0;
        if (query == "Failed") return failed_.count(quest) ? 1 : 0;
        if (query == "ReadyForHandIn") return 0;
        if (query == "Available") {
            const auto* q = catalog.quest(quest);
            if (!q) return 0;
            return start_refusal(catalog, *q, player).has_value() ? 0 : 1;
        }
        return std::nullopt;
    }
    /// EObjectiveStateQueryType of a running quest's objective; of any other
    /// quest's, 0.
    std::optional<int64_t> objective_state(uint64_t quest, uint64_t objective, std::string_view query) const {
        const auto* q = find(quest);
        const auto* o = q ? q->objective(objective) : nullptr;
        if (!o) {
            for (const auto& entry : active_) {
                if (entry.status != StoryQuestStatus::Active) continue;
                if (const auto* found = entry.objective(objective)) {
                    o = found;
                    break;
                }
            }
        }
        if (!o) return 0;
        if (query == "Completed" || query == "bComplete") return o->completed;
        if (query == "Active") return o->active;
        if (query == "Failed") return o->failed;
        if (query == "Succeeded") return o->succeeded;
        if (query == "Hidden") return o->hidden;
        if (query == "Count" || query == "cCount") return o->count;
        return std::nullopt;
    }
    /// `base` with its quest questions answered from this book (which must
    /// outlive what it returns).
    DialogueContext context(const StoryQuestCatalog& catalog, DialogueContext base) const {
        const auto* self = this;
        const auto* design = &catalog;
        // The rules an Available question evaluates are asked without the
        // player's items or race: a quest's prerequisites are quests,
        // variables and the level (Outlaw's End's GetPlayerLevel() >= 4,
        // design/story-quests.json).
        base.quest_state = [self, design, level = base.level](uint64_t quest,
                                                              std::string_view query) -> std::optional<int64_t> {
            DialogueContext inner;
            inner.level = level;
            inner.quest_state = [self, design](uint64_t q, std::string_view k) {
                return self->quest_state(*design, q, k, nullptr);
            };
            inner.objective_state = [self](uint64_t q, uint64_t o, std::string_view k) {
                return self->objective_state(q, o, k);
            };
            inner.player_variable = [self](std::string_view n) -> std::optional<int64_t> { return self->variable(n); };
            return self->quest_state(*design, quest, query, &inner);
        };
        base.objective_state = [self](uint64_t quest, uint64_t objective, std::string_view query) {
            return self->objective_state(quest, objective, query);
        };
        base.player_variable = [self](std::string_view name) -> std::optional<int64_t> { return self->variable(name); };
        return base;
    }

    /// Why `quest` cannot start for this character now; nothing when it can.
    std::optional<std::string> start_refusal(const StoryQuestCatalog& catalog, const StoryQuest& quest,
                                             const DialogueContext* player) const {
        if (find(quest.id)) return std::string("You are on this quest already.");
        if (was_completed(quest.id) && !quest.can_repeat()) return std::string("You have completed this quest.");
        if (quest.activation) {
            DialogueContext asked = context(catalog, player ? *player : DialogueContext{});
            const auto passes = evaluate_requirements(quest.activation->criteria, quest.activation->tokens, asked);
            if (!passes) return "Its requirements cannot be answered here (" + quest.activation->description + ").";
            if (!*passes) return "Its requirements are not met (" + quest.activation->description + ").";
        }
        return std::nullopt;
    }

    // ---- starting ------------------------------------------------------------------------------------
    /// Starts `quest`: Active, its objectives at their defaults, its OnStart
    /// actions and its awake objectives' run. `objective_guids` are the
    /// objectives' InstanceGuids, in the quest's order.
    StoryEffects start(const StoryRun& run, const StoryQuest& quest, const StoryGuid& instance,
                       const std::vector<StoryGuid>& objective_guids, const StoryGuid& preview, StoryReward reward) {
        StoryEffects fx;
        start_into(run, quest, instance, objective_guids, preview, std::move(reward), fx, 0);
        finish(run, fx);
        return fx;
    }

    // ---- what moves an objective ----------------------------------------------------------------------
    /// Whether a kill of a creature spawned from `spawn` counts for `o`: a Kill objective whose sets place it
    /// (`kill_spawns`, which the generator fills for a tag target too: KILL_TAG_STAND_INS). The one test `kill` and
    /// `counts_kill` make.
    static bool kill_counts(const StoryObjective& o, uint64_t spawn) { return o.type == "Kill" && o.kill_spawns.count(spawn) > 0; }

    /// Whether a kill of a creature spawned from `spawn` would count for a running quest of this book: a counting
    /// Kill objective of an active quest that `kill` would move. Asks nothing of the player and changes nothing.
    bool counts_kill(const StoryQuestCatalog& catalog, uint64_t spawn) const {
        for (const auto& q : active_) {
            const auto* quest = catalog.quest(q.quest);
            if (!quest || q.status != StoryQuestStatus::Active) continue;
            for (const auto& s : q.objectives) {
                const auto* o = quest->objective(s.objective);
                if (o && s.counting() && kill_counts(*o, spawn)) return true;
            }
        }
        return false;
    }

    /// A kill of a creature spawned from `spawn`: each counting Kill
    /// objective whose sets place it counts one.
    StoryEffects kill(const StoryRun& run, uint64_t spawn) {
        StoryEffects fx;
        each_counting(run, [&](StoryQuestInstance& q, const StoryQuest& quest, const StoryObjective& o,
                               StoryObjectiveState& s) {
            if (!kill_counts(o, spawn)) return;
            add(run, q, quest, o, s, 1, fmt::format("kill of spawn {:#x}", spawn), fx);
        });
        finish(run, fx);
        return fx;
    }
    /// The quest-item drops a kill of `spawn` rolls for this character: each
    /// counting Collect objective's FQuestItemReward naming it, while the
    /// objective still needs its items.
    std::vector<std::pair<const StoryObjective*, const StoryDrop*>> drops_for_kill(const StoryQuestCatalog& catalog,
                                                                                   uint64_t spawn) const {
        std::vector<std::pair<const StoryObjective*, const StoryDrop*>> out;
        for (const auto& q : active_) {
            const auto* quest = catalog.quest(q.quest);
            if (!quest || q.status != StoryQuestStatus::Active) continue;
            for (const auto& s : q.objectives) {
                const auto* o = quest->objective(s.objective);
                if (!o || !s.counting() || s.count >= o->target()) continue;
                for (const auto& d : o->drops)
                    if (d.spawns.count(spawn) || d.instances.count(spawn)) out.push_back({o, &d});
            }
        }
        return out;
    }
    /// Whether a running quest has a counting Collect objective, by item (not by tag), that still needs `item`
    /// (its count short of its target; `holding` keeps that count to what the bags hold). Party quest loot
    /// (world/party_quest_loot.h) asks it of a member who did not roll the corpse.
    bool wants_item(const StoryQuestCatalog& catalog, uint64_t item) const {
        for (const auto& q : active_) {
            const auto* quest = catalog.quest(q.quest);
            if (!quest || q.status != StoryQuestStatus::Active) continue;
            for (const auto& s : q.objectives) {
                const auto* o = quest->objective(s.objective);
                if (!o || !s.counting() || o->type != "Collect" || o->collect_type != "InventoryUpdate" ||
                    s.count >= o->target())
                    continue;
                if (std::find(o->collect_items.begin(), o->collect_items.end(), item) != o->collect_items.end()) return true;
            }
        }
        return false;
    }
    /// A dialogue's action (a node's OnEnter or OnExit, a choice's): the
    /// objective actions a dialogue can take.
    StoryEffects dialogue_action(const StoryRun& run, const std::string& type, uint64_t quest_id, uint64_t objective) {
        // Retail leaves QuestId empty on some (Farzaan_52's "Agreed." in The Proof, design/dialogues.json): the
        // running quest that has the objective is the one it moves.
        if (!quest_id && objective) return objective_action(run, type, objective);
        StoryEffects fx;
        auto* q = find(quest_id);
        const auto* quest = run.catalog.quest(quest_id);
        if (!q || !quest) {
            fx.said.push_back(fmt::format("{} of {:#x}: the quest is not running", type, quest_id));
            return fx;
        }
        const auto* o = quest->objective(objective);
        auto* s = q->objective(objective);
        if (!o || !s) {
            if (objective) {
                auto fallback = objective_action(run, type, objective);
                if (!fallback.changed.empty()) return fallback;
            }
            fx.said.push_back(fmt::format("{}: {} has no objective {:#x}", type, quest->name, objective));
            return fx;
        }
        if (type == "CompleteDialogueObjective") {
            if (!s->counting()) fx.said.push_back(fmt::format("{} of {}: it is not active", type, o->name));
            else succeed(run, *q, *quest, *o, *s, "a dialogue completes it", fx, 0);
        } else if (type == "IncrementDialogueObjective") {
            if (!s->counting()) fx.said.push_back(fmt::format("{} of {}: it is not active", type, o->name));
            else add(run, *q, *quest, *o, *s, 1, "a dialogue", fx);
        } else if (type == "ActivateObjective") {
            activate(run, *q, *quest, *o, *s, fx, 0);
        } else if (type == "RevealObjective") {
            reveal(*q, *quest, *o, *s, fx);
        } else if (type == "FailObjective") {
            fail(run, *q, *quest, *o, *s, fx, 0);
        } else {
            fx.said.push_back(type + " is not an objective action");
        }
        finish(run, fx);
        return fx;
    }
    /// An attunement at Emberspring `name` (config/world/embersprings.json's).
    StoryEffects attuned(const StoryRun& run, const std::string& name) {
        StoryEffects fx;
        each_counting(run, [&](StoryQuestInstance& q, const StoryQuest& quest, const StoryObjective& o,
                               StoryObjectiveState& s) {
            if (o.emberspring.empty() || o.emberspring != name) return;
            add(run, q, quest, o, s, o.target(), "attuned at " + name, fx);
        });
        finish(run, fx);
        return fx;
    }
    /// The character stands at (x, y, z): each counting GoTo objective whose
    /// area it is in succeeds.
    StoryEffects arrived(const StoryRun& run, double x, double y, double z) {
        StoryEffects fx;
        (void)z;
        each_counting(run, [&](StoryQuestInstance& q, const StoryQuest& quest, const StoryObjective& o,
                               StoryObjectiveState& s) {
            if (o.type != "GoTo") return;
            if (const auto d = goto_reached(o.goto_areas, x, y))
                add(run, q, quest, o, s, o.target(), fmt::format("reached its area ({:.0f} m in)", *d / 100.0), fx);
        });
        finish(run, fx);
        return fx;
    }
    /// A use of a quest object (world/quest_objects.h): each counting
    /// Interact objective that names its ICD, its InteractableActorDef or the
    /// instance itself among its trackers counts one -- Halbert's corpse for
    /// 1402's "Search for signs of Halbert", each corrupted root for 1405's
    /// three, each injured traveller for 1037's three.
    StoryEffects interacted(const StoryRun& run, uint64_t icd, uint64_t actor_def, uint64_t spawn) {
        StoryEffects fx;
        const auto names = [](const std::vector<uint64_t>& list, uint64_t id) {
            return id && std::find(list.begin(), list.end(), id) != list.end();
        };
        each_counting(run, [&](StoryQuestInstance& q, const StoryQuest& quest, const StoryObjective& o,
                               StoryObjectiveState& s) {
            if (o.type != "Interact" || !o.emberspring.empty()) return;
            const bool by_icd = names(o.interact_icds, icd), by_actor = names(o.interact_actor_defs, actor_def),
                       by_tracker = names(o.trackers, spawn);
            if (!by_icd && !by_actor && !by_tracker) return;
            add(run, q, quest, o, s, 1,
                fmt::format("used {} {:#x}", by_icd ? "an object of ICD" : by_actor ? "an object of actor def"
                                                                                   : "the tracked object",
                            by_icd ? icd : by_actor ? actor_def : spawn),
                fx);
        });
        finish(run, fx);
        return fx;
    }
    /// An objective action by the objective alone (a quest object's PID
    /// completing or revealing it, an action response advancing it): on the
    /// running quest that has it. Nothing said when none does.
    StoryEffects objective_action(const StoryRun& run, const std::string& type, uint64_t objective) {
        for (const auto& q : active_) {
            const auto* quest = run.catalog.quest(q.quest);
            if (quest && quest->objective(objective) && q.status == StoryQuestStatus::Active)
                return dialogue_action(run, type, q.quest, objective);
        }
        return {};
    }
    /// An event the client would notify (EPlayerEventNotifyType): a craft
    /// (SuccessfulCraft, with its recipe), a processing claim, a tool
    /// equipped, a recipe learned, materials acquired, an attunement. Each
    /// counting EventNotification objective of the type counts one -- of
    /// the recipe, when it names one.
    StoryEffects event(const StoryRun& run, const std::string& type, uint64_t recipe = 0) {
        StoryEffects fx;
        each_counting(run, [&](StoryQuestInstance& q, const StoryQuest& quest, const StoryObjective& o,
                               StoryObjectiveState& s) {
            if (o.type != "EventNotification" || o.event != type) return;
            if (o.event_recipe && o.event_recipe != recipe) return;
            add(run, q, quest, o, s, 1, recipe ? fmt::format("{} of recipe {:#x}", type, recipe) : type, fx);
        });
        finish(run, fx);
        return fx;
    }
    /// What the character holds: each counting Collect (InventoryUpdate)
    /// objective's count is how many of its items are held, up to its count;
    /// one filtered by tags counts every held item carrying one of them
    /// (`held_tagged`).
    StoryEffects holding(const StoryRun& run, const std::function<int64_t(uint64_t)>& held,
                         const std::function<int64_t(const std::string&)>& held_tagged = {}) {
        StoryEffects fx;
        each_counting(run, [&](StoryQuestInstance& q, const StoryQuest& quest, const StoryObjective& o,
                               StoryObjectiveState& s) {
            if (o.type != "Collect" || o.collect_type != "InventoryUpdate") return;
            if (o.collect_items.empty() && (o.collect_tags.empty() || !held_tagged)) return;
            int64_t n = 0;
            for (const auto item : o.collect_items) n += std::max<int64_t>(0, held(item));
            for (const auto& tag : o.collect_tags) n += std::max<int64_t>(0, held_tagged(tag));
            const auto now_count = static_cast<uint32_t>(std::min<int64_t>(n, o.target()));
            if (now_count == s.count) return;
            if (now_count > s.count) {
                add(run, q, quest, o, s, now_count - s.count, fmt::format("{} held", n), fx);
            } else {
                s.count = now_count;
                fx.changed.insert(q.quest);
                fx.said.push_back(fmt::format("{} {}: {}/{} ({} held)", quest.name, o.name, s.count, o.target(), n));
            }
        });
        finish(run, fx);
        return fx;
    }
    /// `!quest progress`: `n` more on one objective, whatever its type.
    StoryEffects progress(const StoryRun& run, uint64_t quest_id, uint64_t objective, uint32_t n) {
        StoryEffects fx;
        auto* q = find(quest_id);
        const auto* quest = run.catalog.quest(quest_id);
        const auto* o = quest ? quest->objective(objective) : nullptr;
        auto* s = q ? q->objective(objective) : nullptr;
        if (!q || !o || !s) {
            fx.said.push_back("no such running objective");
            return fx;
        }
        if (!s->counting()) {
            fx.said.push_back(o->name + " is not active");
            return fx;
        }
        add(run, *q, *quest, *o, *s, n, "a game master", fx);
        finish(run, fx);
        return fx;
    }

    // ---- ending ----------------------------------------------------------------------------------------
    /// Abandons it: out of the book, nothing remembered. Nothing when it is
    /// not running.
    std::optional<StoryQuestInstance> abandon(uint64_t quest) {
        for (auto it = active_.begin(); it != active_.end(); ++it) {
            if (it->quest != quest) continue;
            auto gone = *it;
            active_.erase(it);
            return gone;
        }
        return std::nullopt;
    }
    /// The quests an abandon of `quest` takes: `quest` first, then each
    /// running quest with a counting SubQuest objective that waits for one of
    /// them, and each running sub quest such an objective of one of them
    /// waits for. The sub quest starts once, as its objective activates, so
    /// the parent could never finish without it: the two go together, and
    /// the parent taken again from its giver starts the sub quest anew.
    /// Empty when `quest` is not in the book.
    std::vector<uint64_t> abandoned_with(const StoryQuestCatalog& catalog, uint64_t quest) const {
        std::vector<uint64_t> out;
        if (std::none_of(active_.begin(), active_.end(), [&](const auto& q) { return q.quest == quest; })) return out;
        out.push_back(quest);
        const auto add = [&](uint64_t id) {
            if (find(id) && std::find(out.begin(), out.end(), id) == out.end()) out.push_back(id);
        };
        for (size_t i = 0; i < out.size(); ++i)
            for (const auto& q : active_) {
                if (q.status != StoryQuestStatus::Active) continue;
                const auto* def = catalog.quest(q.quest);
                if (!def) continue;
                for (const auto& s : q.objectives) {
                    const auto* o = def->objective(s.objective);
                    if (!o || !o->sub_quest || !o->sub_wait || !s.counting()) continue;
                    if (o->sub_quest == out[i]) add(q.quest);
                    if (q.quest == out[i]) add(o->sub_quest);
                }
            }
        return out;
    }
    /// `!quest reset <name>`: forgotten, running or completed.
    void forget(uint64_t quest) {
        abandon(quest);
        completed_.erase(quest);
        failed_.erase(quest);
    }
    /// The instances completed or failed since the last sweep, for the
    /// store and the wire; `sweep` drops them from the running list.
    const std::vector<StoryQuestInstance>& ended() const { return ended_; }
    void take_ended(std::vector<StoryQuestInstance>& out) {
        out.insert(out.end(), ended_.begin(), ended_.end());
        ended_.clear();
    }

private:
    using Visit = std::function<void(StoryQuestInstance&, const StoryQuest&, const StoryObjective&,
                                     StoryObjectiveState&)>;

    void each_counting(const StoryRun& run, const Visit& visit) {
        // The objectives counting when the event happened, taken first: one a
        // visit's actions activate (the goblins' success waking the next
        // Kill) or a quest one starts is not moved by the same kill. The
        // list's elements and their objective vectors stay where they are
        // (push_back keeps a std::list's; an ended quest is swept afterwards).
        struct Counting {
            StoryQuestInstance* q;
            const StoryQuest* quest;
            size_t index;
        };
        std::vector<Counting> counting;
        for (auto& q : active_) {
            if (q.status != StoryQuestStatus::Active) continue;
            const auto* quest = run.catalog.quest(q.quest);
            if (!quest) continue;
            for (size_t i = 0; i < q.objectives.size(); ++i)
                if (q.objectives[i].counting()) counting.push_back({&q, quest, i});
        }
        for (const auto& c : counting) {
            if (c.q->status != StoryQuestStatus::Active) continue;
            auto& s = c.q->objectives[c.index];
            const auto* o = c.quest->objective(s.objective);
            if (o && s.counting()) visit(*c.q, *c.quest, *o, s);
        }
    }

    void start_into(const StoryRun& run, const StoryQuest& quest, const StoryGuid& instance,
                    const std::vector<StoryGuid>& guids, const StoryGuid& preview, StoryReward reward, StoryEffects& fx,
                    int depth) {
        StoryQuestInstance q;
        q.instance = instance;
        q.preview = preview;
        q.quest = quest.id;
        q.node = run.node;
        q.started_at = run.now;
        q.reward = std::move(reward);
        for (size_t i = 0; i < quest.objectives.size(); ++i) {
            StoryObjectiveState s;
            s.objective = quest.objectives[i].id;
            s.instance = i < guids.size() ? guids[i] : StoryGuid{};
            s.hidden = quest.objectives[i].hidden;
            q.objectives.push_back(s);
        }
        active_.push_back(std::move(q));
        auto& made = active_.back();
        fx.started.push_back(quest.id);
        started_now_.insert(quest.id);
        fx.changed.insert(quest.id);
        fx.said.push_back(fmt::format("{} \"{}\" starts", quest.name, quest.title));
        run_actions(run, made, quest, quest.on_start, fx, depth + 1);
        for (auto& s : made.objectives) {
            const auto* o = quest.objective(s.objective);
            if (o && o->awake && made.status == StoryQuestStatus::Active) activate(run, made, quest, *o, s, fx, depth + 1);
        }
        if (made.status == StoryQuestStatus::Active) {
            for (const auto& s : made.objectives) {
                const auto* o = quest.objective(s.objective);
                if (o && s.counting() && !s.hidden) reveal_orphan_turn_ins(made, quest, *o, &fx);
            }
        }
    }

    void activate(const StoryRun& run, StoryQuestInstance& q, const StoryQuest& quest, const StoryObjective& o,
                  StoryObjectiveState& s, StoryEffects& fx, int depth) {
        if (s.done()) return;
        const bool was = s.active;
        s.awake = true;
        s.active = true;
        if (s.started_at < 0) s.started_at = run.now;
        fx.changed.insert(q.quest);
        if (!was) fx.said.push_back(fmt::format("{} {} \"{}\" is active", quest.name, o.name, o.text));
        if (!s.started) {
            s.started = true;
            run_actions(run, q, quest, o.on_start, fx, depth + 1);
        }
        // A Custom objective whose rule already holds as it wakes.
        if (o.custom && s.counting()) check_customs(run, q, quest, fx, depth + 1);
        if (o.sub_quest && !was && s.counting()) start_sub_quest(run, q, quest, o, s, fx, depth + 1);
    }

    /// A SubQuest objective as it activates: its quest starts (AutoGrant) --
    /// unless it is running or done already, which a repeat of the
    /// activation must not restart -- and, when it has been completed
    /// before and the objective waits for it, the objective is done at once.
    void start_sub_quest(const StoryRun& run, StoryQuestInstance& q, const StoryQuest& quest, const StoryObjective& o,
                         StoryObjectiveState& s, StoryEffects& fx, int depth) {
        const auto* sub = run.catalog.quest(o.sub_quest);
        if (!sub) {
            fx.said.push_back(fmt::format("{} {}: its sub quest {:#x} is not a story quest here", quest.name, o.name,
                                          o.sub_quest));
            return;
        }
        if (was_completed(sub->id) && !sub->can_repeat()) {
            if (o.sub_wait) succeed(run, q, quest, o, s, sub->name + " is completed already", fx, depth + 1);
            return;
        }
        if (find(sub->id)) return;
        if (!run.new_guid) {
            fx.said.push_back(quest.name + " " + o.name + ": no way to make the instance of " + sub->name);
            return;
        }
        if (const auto why = start_refusal(run.catalog, *sub, run.player)) {
            fx.said.push_back(quest.name + " " + o.name + " starts " + sub->name + ": " + *why);
            return;
        }
        std::vector<StoryGuid> guids;
        for (size_t i = 0; i < sub->objectives.size(); ++i) guids.push_back(run.new_guid());
        fx.said.push_back(fmt::format("{} {} starts its sub quest {}", quest.name, o.name, sub->name));
        start_into(run, *sub, run.new_guid(), guids, StoryGuid{}, run.roll_reward ? run.roll_reward(*sub) : StoryReward{},
                   fx, depth + 1);
    }

    /// `done` has completed: each running quest's counting SubQuest objective
    /// that waits for it succeeds.
    void sub_quest_completed(const StoryRun& run, const StoryQuestInstance& done, StoryEffects& fx, int depth) {
        for (auto& parent : active_) {
            if (parent.status != StoryQuestStatus::Active) continue;
            const auto* quest = run.catalog.quest(parent.quest);
            if (!quest) continue;
            for (auto& s : parent.objectives) {
                const auto* o = quest->objective(s.objective);
                if (o && o->sub_quest == done.quest && o->sub_wait && s.counting())
                    succeed(run, parent, *quest, *o, s, fmt::format("its sub quest {} is completed", done.quest), fx,
                            depth + 1);
            }
        }
    }

    /// Each counting Custom objective with a LocalQuestVariable rule (1021's
    /// "CollectedFishing Gear" >= 2, 1421's evidenceFound, 1050's
    /// VeinbreakerOperations) succeeds once its variable passes it.
    void check_customs(const StoryRun& run, StoryQuestInstance& q, const StoryQuest& quest, StoryEffects& fx,
                       int depth) {
        if (q.status != StoryQuestStatus::Active) return;
        if (depth > kMaxDepth) {
            queued_.push_back({&q, &quest, nullptr, q.status});
            return;
        }
        for (auto& s : q.objectives) {
            const auto* o = quest.objective(s.objective);
            if (!o || !o->custom || !s.counting() || o->custom->kind != "LocalQuestVariable") continue;
            const auto it = q.locals.find(o->custom->variable);
            const int64_t value = it == q.locals.end() ? 0 : it->second;
            // Its counter is the variable against the rule's value: the journal draws such an objective as "n/3"
            // (Got Goblin Goods' CollectAllGoblinGoods, NumObjectiveCompletions >= 3), and read its Count variable
            // as 0 until the rule held (#89). INFERRED from the journal's own "0/3": no capture holds one of these
            // mid-way; retail's number could as well be the variable unclamped.
            if (o->custom->op == "GreaterThanOrEqual" || o->custom->op == "GreaterThan" || o->custom->op == "Equal") {
                const auto shown = static_cast<uint32_t>(std::clamp<int64_t>(value, 0, o->custom->value));
                if (shown != s.count) {
                    s.count = shown;
                    fx.changed.insert(q.quest);
                }
            }
            const auto passes = dialogue_compare(value, o->custom->op, o->custom->value);
            if (passes && *passes)
                succeed(run, q, quest, *o, s,
                        fmt::format("its rule {} {} {} holds ({})", o->custom->variable, o->custom->op,
                                    o->custom->value, value),
                        fx, depth + 1);
        }
    }

    void reveal_orphan_turn_ins(StoryQuestInstance& q, const StoryQuest& quest, const StoryObjective& parent,
                                StoryEffects* fx);

    void reveal(StoryQuestInstance& q, const StoryQuest& quest, const StoryObjective& o, StoryObjectiveState& s,
                StoryEffects& fx) {
        if (!s.hidden) return;
        s.hidden = false;
        fx.changed.insert(q.quest);
        fx.said.push_back(o.name + " is revealed");
        reveal_orphan_turn_ins(q, quest, o, &fx);
    }

    void add(const StoryRun& run, StoryQuestInstance& q, const StoryQuest& quest, const StoryObjective& o,
             StoryObjectiveState& s, uint32_t n, const std::string& why, StoryEffects& fx) {
        if (!s.counting() || !n) return;
        const uint32_t target = o.target();
        const uint32_t added = std::min(n, target - std::min(s.count, target));
        s.count += added;
        fx.changed.insert(q.quest);
        fx.said.push_back(fmt::format("{} {} {}/{} ({})", quest.name, o.name, s.count, target, why));
        if (s.count >= target) succeed(run, q, quest, o, s, why, fx, 0);
    }

    void succeed(const StoryRun& run, StoryQuestInstance& q, const StoryQuest& quest, const StoryObjective& o,
                 StoryObjectiveState& s, const std::string& why, StoryEffects& fx, int depth) {
        if (s.done() || q.status != StoryQuestStatus::Active) return;
        if (!ended_now_.insert({&q, o.id}).second) {
            fx.said.push_back(fmt::format("{} {}: a loop in its actions ends it again in one event; stopped",
                                          quest.name, o.name));
            return;
        }
        s.completed = s.succeeded = true;
        s.active = false;
        s.awake = true;
        if (s.started_at < 0) s.started_at = run.now;
        fx.changed.insert(q.quest);
        fx.objectives_succeeded.push_back({q.quest, o.id});
        fx.said.push_back(fmt::format("{} {} succeeds ({})", quest.name, o.name, why));
        for (const auto table : o.rewards)
            fx.grants.push_back({q.quest, o.id, table, o.name + "'s reward"});
        after_success(run, q, quest, o, fx, depth + 1);
    }

    /// What follows an objective's success, in this order: its on_success,
    /// then the quest's completion if that ends it -- queued behind whatever
    /// the on_success queued, so it still comes after it.
    void after_success(const StoryRun& run, StoryQuestInstance& q, const StoryQuest& quest, const StoryObjective& o,
                       StoryEffects& fx, int depth, bool completion_only = false) {
        if (!completion_only) {
            const auto before = queued_.size();
            run_actions(run, q, quest, o.on_success, fx, depth);
            if (queued_.size() > before && q.status == StoryQuestStatus::Active) {
                // Its on_success queued work: the completion waits behind it.
                queued_.push_back({&q, &quest, nullptr, q.status, &o});
                return;
            }
        }
        if (q.status != StoryQuestStatus::Active) return;
        if (o.completes_quest) {
            complete(run, q, quest, o.name + " completes it", fx, depth);
            return;
        }
        if (!quest.has_completing_objective()) {
            bool all = true;
            for (const auto& each : q.objectives) {
                const auto* d = quest.objective(each.objective);
                if (d && !d->optional && !each.succeeded) all = false;
            }
            if (all) complete(run, q, quest, "every objective it needs has succeeded", fx, depth);
        }
    }

    void fail(const StoryRun& run, StoryQuestInstance& q, const StoryQuest& quest, const StoryObjective& o,
              StoryObjectiveState& s, StoryEffects& fx, int depth) {
        if (s.done()) return;
        if (!ended_now_.insert({&q, o.id}).second) {
            fx.said.push_back(fmt::format("{} {}: a loop in its actions ends it again in one event; stopped",
                                          quest.name, o.name));
            return;
        }
        s.failed = true;
        s.active = false;
        s.completed = false;
        fx.changed.insert(q.quest);
        fx.said.push_back(fmt::format("{} {} fails", quest.name, o.name));
        run_actions(run, q, quest, o.on_failure, fx, depth + 1);
    }

    void complete(const StoryRun& run, StoryQuestInstance& q, const StoryQuest& quest, const std::string& why,
                  StoryEffects& fx, int depth) {
        if (q.status != StoryQuestStatus::Active) return;
        q.status = StoryQuestStatus::Completed;
        q.completed_at = run.now;
        completed_[q.quest] = run.now;
        fx.changed.insert(q.quest);
        fx.completed.push_back(q.quest);
        fx.said.push_back(fmt::format("{} \"{}\" is completed ({})", quest.name, quest.title, why));
        run_actions(run, q, quest, quest.on_success, fx, depth + 1);
        story_quest_items_leave(quest, "is completed", fx);
        sub_quest_completed(run, q, fx, depth + 1);
    }

    void fail_quest(const StoryRun& run, StoryQuestInstance& q, const StoryQuest& quest, StoryEffects& fx, int depth) {
        if (q.status != StoryQuestStatus::Active) return;
        q.status = StoryQuestStatus::Failed;
        q.completed_at = run.now;
        failed_[q.quest] = run.now;
        fx.changed.insert(q.quest);
        fx.failed.push_back(q.quest);
        fx.said.push_back(quest.name + " fails");
        run_actions(run, q, quest, quest.on_failure, fx, depth + 1);
        story_quest_items_leave(quest, "fails", fx);
    }

    /// EObjectiveAction, in order. What names another quest's objective
    /// acts on that quest's running instance.
    /// `ended`: a queued list drained after its own quest ended (see `finish`).
    void run_actions(const StoryRun& run, StoryQuestInstance& q, const StoryQuest& quest,
                     const std::vector<StoryAction>& list, StoryEffects& fx, int depth, bool ended = false) {
        if (list.empty()) return;
        if (depth > kMaxDepth) {
            queued_.push_back({&q, &quest, &list, q.status});
            fx.said.push_back(fmt::format("{}: actions nested {} deep; queued", quest.name, depth));
            return;
        }
        for (const auto& a : list) {
            if (a.condition) {
                DialogueContext asked = context(run.catalog, run.player ? *run.player : DialogueContext{});
                const auto passes = evaluate_requirements(a.condition->criteria, a.condition->tokens, asked);
                if (!passes || !*passes) {
                    fx.said.push_back(fmt::format("{} not done: its rule {} ({})", a.type,
                                                  passes ? "does not pass" : "cannot be answered",
                                                  a.condition->description));
                    continue;
                }
            }
            StoryQuestInstance* target = &q;
            const StoryQuest* target_quest = &quest;
            if (a.quest && a.quest != q.quest) {
                target = find(a.quest);
                target_quest = run.catalog.quest(a.quest);
            }
            const auto objective_of = [&]() -> std::pair<const StoryObjective*, StoryObjectiveState*> {
                if (!target || !target_quest || !a.objective) return {nullptr, nullptr};
                return {target_quest->objective(a.objective), target->objective(a.objective)};
            };
            const auto& t = a.type;
            if (ended && target == &q && acts_on_instance(t)) {
                fx.said.push_back(fmt::format("{}{}: {} ended before this queued action ran; skipped", t,
                                              a.objective_name.empty() ? "" : " " + a.objective_name, quest.name));
                continue;
            }
            if (t == "SetPlayerVariable" || t == "IncrementPlayerVariable" || t == "RemovePlayerVariable") {
                auto& value = variables_[a.variable];
                if (t == "SetPlayerVariable") value = a.value;
                else if (t == "IncrementPlayerVariable") value += a.value;
                else variables_.erase(a.variable);
                fx.variables.insert(a.variable);
                fx.said.push_back(fmt::format("{} {} = {}", t, a.variable, variable(a.variable)));
            } else if (t == "RevealObjective" || t == "HideObjective" || t == "ActivateObjective" ||
                       t == "WakeObjective" || t == "DeactivateObjective" || t == "SucceedObjective" ||
                       t == "FailObjective" || t == "ResetObjective") {
                const auto [o, s] = objective_of();
                if (!o || !s) {
                    fx.said.push_back(fmt::format("{} {}: not running", t, a.objective_name));
                    continue;
                }
                if (t == "RevealObjective") reveal(*target, *target_quest, *o, *s, fx);
                else if (t == "HideObjective") {
                    s->hidden = true;
                    fx.changed.insert(target->quest);
                } else if (t == "ActivateObjective") activate(run, *target, *target_quest, *o, *s, fx, depth + 1);
                else if (t == "WakeObjective") {
                    s->awake = true;
                    fx.changed.insert(target->quest);
                } else if (t == "DeactivateObjective") {
                    s->active = false;
                    fx.changed.insert(target->quest);
                } else if (t == "SucceedObjective") succeed(run, *target, *target_quest, *o, *s, "an action", fx, depth + 1);
                else if (t == "FailObjective") fail(run, *target, *target_quest, *o, *s, fx, depth + 1);
                else {
                    s->count = 0;
                    s->completed = s->succeeded = s->failed = false;
                    fx.changed.insert(target->quest);
                }
            } else if (t == "CompleteQuest") {
                if (target && target_quest) complete(run, *target, *target_quest, "an action", fx, depth + 1);
            } else if (t == "FailQuest") {
                if (target && target_quest) fail_quest(run, *target, *target_quest, fx, depth + 1);
            } else if (t == "ActivateQuest") {
                const auto* other = run.catalog.quest(a.quest);
                if (!other) fx.said.push_back(fmt::format("ActivateQuest {:#x}: not a story quest here", a.quest));
                else if (started_now_.count(other->id))
                    fx.said.push_back("ActivateQuest " + other->name +
                                      ": a loop in the actions starts it again in one event; stopped");
                else if (const auto why = start_refusal(run.catalog, *other, run.player))
                    fx.said.push_back("ActivateQuest " + other->name + ": " + *why);
                else if (run.new_guid) {
                    std::vector<StoryGuid> guids;
                    for (size_t i = 0; i < other->objectives.size(); ++i) guids.push_back(run.new_guid());
                    start_into(run, *other, run.new_guid(), guids, StoryGuid{},
                               run.roll_reward ? run.roll_reward(*other) : StoryReward{}, fx, depth + 1);
                }
            } else if (t == "GrantItem") {
                if (a.reward_table) fx.grants.push_back({q.quest, 0, a.reward_table, "GrantItem"});
            } else if (t == "RemoveItem") {
                for (const auto& r : a.remove) fx.removes.push_back({r.item, r.quantity, r.all, quest.name + "'s RemoveItem"});
                if (a.remove.empty()) fx.said.push_back("RemoveItem names no item");
            } else if (t == "IncrementQuestVariable" || t == "SetQuestVariable" || t == "RemoveQuestVariable") {
                // The quest's own variable, on the instance the action names.
                if (!target || !target_quest) {
                    fx.said.push_back(fmt::format("{} {}: the quest is not running", t, a.variable));
                    continue;
                }
                auto& value = target->locals[a.variable];
                if (t == "IncrementQuestVariable") value += a.value ? a.value : 1;
                else if (t == "SetQuestVariable") value = a.value;
                else target->locals.erase(a.variable);
                fx.changed.insert(target->quest);
                fx.said.push_back(fmt::format("{} {} {} = {}", target_quest->name, t, a.variable,
                                              target->locals.count(a.variable) ? target->locals[a.variable] : 0));
                check_customs(run, *target, *target_quest, fx, depth + 1);
            } else if (t == "Toast") {
                fx.toasts.push_back(a.toast);
                fx.said.push_back("Toast \"" + a.toast + "\"");
            } else if (t == "ActivateSpawns" || t == "DeactivateSpawns") {
                // The population sets the action names, in order, for world/quest_spawns.h: what stands for a set
                // is the caller's. The quest's name and the action are the reason in the log.
                // The objective's bInstancedSpawns rides on the action (StoryAction::instanced) and the book's character on
                // the run: whose set it is, for the caller (StorySpawnRequest::owner).
                for (const auto set : a.spawns)
                    fx.spawns.push_back({set, t == "ActivateSpawns", quest.name + "'s " + t, a.instanced, run.character});
                if (a.spawns.empty()) fx.said.push_back(t + " names no population set");
            } else {
                // Weather, effects, participation: the world here
                // has no such state; said, not done.
                fx.said.push_back(t + " not done here");
            }
        }
    }

    /// The end of an event: what waits in the queue runs, at the top of the
    /// stack and in the order it was queued, then ended instances leave.
    /// Queued work runs after what followed it on the stack, depth first:
    /// what an entry queues runs before the entries after it. The completion
    /// an objective's success brings waits behind whatever its on_success
    /// queued, so the two keep their order at any depth. Work that still
    /// finds its quest ended since it was queued (an action after it in its
    /// own list ended the quest), nested, would have run on the running
    /// quest: its actions on that instance are skipped and said, not done to
    /// the ended one -- with whatever they would have set off -- and the rest
    /// (another quest started, the player's variables, the bags) run as they
    /// would have. A Custom check stops on an ended quest itself.
    void finish(const StoryRun& run, StoryEffects& fx) {
        while (!queued_.empty()) {
            const auto next = queued_.front();
            queued_.pop_front();
            const bool ended = next.q->status != next.status;
            // Depth first, as nested: what this queues runs before the rest.
            auto rest = std::move(queued_);
            queued_.clear();
            if (next.succeeded)
                after_success(run, *next.q, *next.quest, *next.succeeded, fx, 0, true);
            else if (next.list) run_actions(run, *next.q, *next.quest, *next.list, fx, 0, ended);
            else check_customs(run, *next.q, *next.quest, fx, 0);
            for (auto& r : rest) queued_.push_back(r);
        }
        started_now_.clear();
        ended_now_.clear();
        sweep();
    }

    /// The actions that change the instance they name: its objectives, its
    /// variables, its end.
    static bool acts_on_instance(const std::string& t) {
        return t == "RevealObjective" || t == "HideObjective" || t == "ActivateObjective" || t == "WakeObjective" ||
               t == "DeactivateObjective" || t == "SucceedObjective" || t == "FailObjective" ||
               t == "ResetObjective" || t == "CompleteQuest" || t == "FailQuest" ||
               t == "IncrementQuestVariable" || t == "SetQuestVariable" || t == "RemoveQuestVariable";
    }

    /// Ended instances leave the running list (and are kept for the caller).
    void sweep() {
        for (auto it = active_.begin(); it != active_.end();) {
            if (it->status == StoryQuestStatus::Active) {
                ++it;
                continue;
            }
            ended_.push_back(*it);
            it = active_.erase(it);
        }
    }

    std::list<StoryQuestInstance> active_;
    /// One event's work: the action lists, the objectives' successes'
    /// actions and completions (`after_success`) or, with neither, the Custom
    /// rule checks that would have nested past kMaxDepth, and the quests
    /// started and objectives ended so far, for the loop checks. The
    /// instances are std::list nodes, which stay put until `sweep`.
    struct Queued {
        StoryQuestInstance* q = nullptr;
        const StoryQuest* quest = nullptr;
        const std::vector<StoryAction>* list = nullptr;
        StoryQuestStatus status = StoryQuestStatus::Active;   // the instance's as it was queued
        const StoryObjective* succeeded = nullptr;              // set: its completion, after its on_success
    };
    std::deque<Queued> queued_;
    std::set<uint64_t> started_now_;
    std::set<std::pair<const StoryQuestInstance*, uint64_t>> ended_now_;
    std::map<uint64_t, double> completed_, failed_;
    std::map<std::string, int64_t> variables_;
    std::vector<StoryQuestInstance> ended_;
};

// ---- F on a character ------------------------------------------------------------------------------------

/// Whether a quest may be offered at all: playable, or any with `offer_unplayable`.
/// The offer of a giver (story_offer_open) and the AcceptQuest node a walk
/// reaches (story_quests.inl queue_story_sub_dialogue) both ask it.
inline bool story_quest_offerable(const StoryQuest& quest, const StorySettings& settings) {
    return quest.playable || settings.offer_unplayable;
}

/// A quest a giver offers this player now: offerable (story_quest_offerable),
/// a side quest only with `side_quests`, an inferred giver's only with
/// `inferred_offers`, and its rule passing -- the offer F on the character
/// opens (story_talk), or its greeting's AcceptQuest node for a giver with no
/// node of its own.
inline bool story_offer_open(const StoryQuestBook& book, const StoryQuestCatalog& catalog, const StoryQuest& quest,
                             const StoryGiver& giver, const DialogueContext& player, const StorySettings& settings) {
    if (!story_quest_offerable(quest, settings)) return false;
    if (quest.side && !settings.side_quests) return false;
    if (giver.inferred && !settings.inferred_offers) return false;
    for (const auto done : giver.after)
        if (!book.was_completed(done)) return false;
    return !book.start_refusal(catalog, quest, &player);
}

/// What F on a starting-area character opens for a story quest, before its
/// greeting (net/game_server/story_quests.inl open_story_dialogue): the node
/// a counting talk objective or hand-over whose source it is opens on, else
/// the offer node of a quest it gives whose rule passes now.
struct StoryTalk {
    uint64_t node = 0, quest = 0;
    uint64_t objective = 0;       // the talk objective's; 0 for an offer
    bool offer = false;
    std::string why;              // "RVR_FTUE_QST_1402_...'s objective \"...\"", "the offer of ..."
};

/// A talk objective or a turn-in first -- one that counts and names `npc` as
/// its source, with a node the dialogues have -- in the book's order; else a
/// quest `npc` gives, in the catalog's order, whose rule passes for `player`:
/// only an offerable one (story_quest_offerable), an inferred giver's only
/// with `inferred_offers`, its offer node in the dialogues. An objective nothing
/// here moves (`handled()`) is no talk. Nothing when
/// neither: the character's own greeting opens.
inline std::optional<StoryTalk> story_talk(const StoryQuestBook& book, const StoryQuestCatalog& catalog,
                                           const DialogueCatalog& dialogues, uint64_t npc,
                                           const DialogueContext& player, const StorySettings& settings) {
    // A hand-over whose items the player holds (asked of `player`; unknown
    // without its item count).
    const auto holds = [&](const StoryObjective& o) {
        if (o.type != "TurnIn") return true;
        if (!player.item_count || o.turn_in_items.empty()) return false;
        int64_t n = 0;
        for (const auto item : o.turn_in_items) n += std::max<int64_t>(0, player.item_count(item).value_or(0));
        return n >= o.target();
    };
    // A talk objective or a hand-over that counts and that something here moves.
    const auto talks = [](const StoryObjective* o, const auto& state) {
        return o && state.counting() && o->handled() && (o->type == "Dialogue" || o->type == "TurnIn");
    };
    const auto label = [](const StoryQuest& quest, const StoryObjective& o) {
        return fmt::format("{}'s objective \"{}\"", quest.name, o.text.empty() ? o.name : o.text);
    };
    // When no offer is open (the quest offered here was already taken or completed), a talk objective done
    // behind that offer opens the offer's node as a talk, so the objective can still be completed (#672).
    // Such a source names no node of its own (`via` "offer" is written only on a row without one,
    // design generator offer_instead): the node is that of a quest the character gives.
    const auto via_offer_talk = [&]() -> std::optional<StoryTalk> {
        for (const auto& q : book.active()) {
            const auto* quest = catalog.quest(q.quest);
            if (!quest) continue;
            for (const auto& s : q.objectives) {
                const auto* o = quest->objective(s.objective);
                if (!talks(o, s)) continue;
                for (const auto& source : o->dialogue) {
                    if (source.npc != npc || !source.via_offer) continue;
                    for (const auto& [offered, giver] : catalog.offered_by(npc))
                        if (giver->node && dialogues.node(giver->node))
                            return StoryTalk{giver->node, q.quest, o->id, false, label(*quest, *o)};
                }
            }
        }
        return std::nullopt;
    };
    for (const auto& q : book.active()) {
        const auto* quest = catalog.quest(q.quest);
        if (!quest) continue;
        // This quest's talks with `npc`, in its order: the first, unless that
        // one completes the quest and a later one that does not is ready --
        // Soonu's optional Fishing Net before the gear that completes 1021
        // (its net node's OnSuccessNode leads on to the gear's), so the net's
        // bonus is not lost to the gear's completion.
        std::vector<std::pair<const StoryObjective*, StoryTalk>> found;
        bool greeting = false;
        for (const auto& s : q.objectives) {
            const auto* o = quest->objective(s.objective);
            // An objective nothing here moves does not hold the character's greeting or its offers back.
            if (!talks(o, s)) continue;
            for (const auto& source : o->dialogue) {
                // A talk objective done behind one of the character's offers (`via_offer`): the offer's own node opens,
                // below, and the objective moves when that dialogue ends. Opening the greeting here would hide the offer.
                if (source.via_offer) continue;
                // A talk objective done in the character's greeting (a legacy
                // quest's: its source names no node, or one that moves nothing,
                // make_story_quests.py greeting_instead): the greeting opens,
                // before any offer.
                if (source.npc == npc && !source.node) {
                    greeting = true;
                    break;
                }
                if (source.npc == npc && source.node && dialogues.node(source.node)) {
                    found.push_back({o, StoryTalk{source.node, q.quest, o->id, false, label(*quest, *o)}});
                    break;
                }
            }
            if (greeting) break;
        }
        if (found.empty()) {
            if (greeting) {
                if (const auto talk = via_offer_talk()) return talk;
                return std::nullopt;
            }
            continue;
        }
        if (found.front().first->completes_quest)
            for (const auto& [o, talk] : found)
                if (!o->completes_quest && holds(*o)) return talk;
        return found.front().second;
    }
    for (const auto& [quest, giver] : catalog.offered_by(npc)) {
        if (!story_offer_open(book, catalog, *quest, *giver, player, settings)) continue;
        if (!dialogues.node(giver->node)) continue;
        return StoryTalk{giver->node, quest->id, 0, true,
                         fmt::format("the offer of {} \"{}\"", quest->name, quest->title)};
    }
    if (const auto talk = via_offer_talk()) return talk;
    return std::nullopt;
}

// ---- the givers' markers (QuestConsumerComponent field 5) -------------------------------------------------

/// The marker over one quest giver: the FastMap key the client looks the
/// character up by (StoryGiver::marker), the quest it offers whose
/// MapRegistration record it shows, and that quest's flavour.
struct StoryGiverMark {
    uint64_t key = 0, key_type = 0;
    uint64_t quest = 0, map_registration = 0;
    uint8_t flavor = 0;
    std::string npc_name;
    bool operator==(const StoryGiverMark&) const = default;
};

/// Every giver that offers this player a quest now, by its marker key, as
/// retail fills QuestGiverInfos (the Emberspring revive's pkt476: one item a
/// giver, its population instance both key and QuestGiverId, flavour Quest,
/// the offered quest's QuestGiverMapRegistrationId): the first quest in the
/// catalog's order that is open (story_offer_open) and whose giver has a
/// node the dialogues hold or none (offered through its greeting). A giver
/// with no marker key, or a quest with no map registration, shows nothing.
inline std::map<uint64_t, StoryGiverMark> story_giver_marks(const StoryQuestBook& book, const StoryQuestCatalog& catalog,
                                                           const DialogueCatalog& dialogues,
                                                           const DialogueContext& player,
                                                           const StorySettings& settings) {
    std::map<uint64_t, StoryGiverMark> out;
    for (const auto* quest : catalog.quests()) {
        if (!quest->giver_map_registration) continue;
        for (const auto& g : quest->givers) {
            if (!g.marker || out.count(g.marker)) continue;
            if (g.node && !dialogues.node(g.node)) continue;
            if (!story_offer_open(book, catalog, *quest, g, player, settings)) continue;
            out.emplace(g.marker, StoryGiverMark{g.marker, g.marker_type, quest->id, quest->giver_map_registration,
                                                 quest->flavor, g.npc_name});
        }
    }
    return out;
}

/// What the client was last sent for one giver's key: its ReplicationID and
/// the mark, or none once it was taken down (an item with no map
/// registration: a delete would leave the marker standing, quest_codec.h).
struct StoryGiverSent {
    uint32_t id = 0;
    uint64_t key_type = 0;
    std::optional<StoryGiverMark> mark;
    std::string npc_name;
};

/// One item of field 5 to send: a giver's key, its ReplicationID, and its
/// mark or none (taken down). `then`: taken down only so that another
/// quest's mark can follow in the next block (story_giver_changes).
struct StoryGiverChange {
    uint64_t key = 0, key_type = 0;
    uint32_t id = 0;
    std::optional<StoryGiverMark> mark;
    std::string npc_name;
    std::optional<StoryGiverMark> then;
};

/// The items that bring the client from `sent` to `wanted`: a giver marked
/// now and not before sent whole (a new key takes the next ReplicationID);
/// one marked before and not now sent with none. A giver whose marker moves
/// to another map registration is taken down first, its `then` the new mark,
/// which the next call sends whole: the client adds a found item's
/// MapRegistrationId to the NPC's QuestMapRegistrationIds without dropping
/// the one there (exe protocol-ref, kind 2, an AddUnique: protocol-ref), and
/// only a zero one empties them (protocol-ref) -- sent straight from one to
/// the other, the first quest's would stay on the NPC and the map. One that
/// moves to another quest under the same map registration is sent whole.
/// Nothing when the two agree.
inline std::vector<StoryGiverChange> story_giver_changes(const std::map<uint64_t, StoryGiverSent>& sent,
                                                         const std::map<uint64_t, StoryGiverMark>& wanted,
                                                         uint32_t& next_id,
                                                         const std::set<uint64_t>* refresh = nullptr) {
    std::vector<StoryGiverChange> out;
    for (const auto& [key, mark] : wanted) {
        const auto it = sent.find(key);
        const bool forced_refresh = refresh && refresh->count(key) != 0;
        if (it != sent.end() && it->second.mark && *it->second.mark == mark && !forced_refresh) continue;
        if (it != sent.end() && it->second.mark && it->second.mark->map_registration != mark.map_registration) {
            out.push_back({key, it->second.key_type, it->second.id, std::nullopt, it->second.npc_name, mark});
            continue;
        }
        out.push_back({key, mark.key_type, it != sent.end() ? it->second.id : next_id++, mark, mark.npc_name});
    }
    for (const auto& [key, was] : sent)
        if (was.mark && !wanted.count(key))
            out.push_back({key, was.key_type, was.id, std::nullopt, was.npc_name, std::nullopt});
    return out;
}

/// `changes` taken as the client's now.
inline void story_giver_commit(std::map<uint64_t, StoryGiverSent>& sent, const std::vector<StoryGiverChange>& changes) {
    for (const auto& c : changes) sent[c.key] = StoryGiverSent{c.id, c.key_type, c.mark, c.npc_name};
}

/// One change as the field-5 item retail sends (pkt476): the key and
/// QuestGiverId both the giver's, the flavour and MapRegistrationId the
/// quest's -- or, taken down, the client's own default: flavour None and a
/// MapRegistrationId of 0.
inline protocol::emit::QuestGiverInfoWire story_giver_wire(const StoryGiverChange& change, const StoryTypes& types) {
    using Codec = protocol::emit::QuestCodec;
    protocol::emit::QuestGiverInfoWire out;
    out.key = {change.key, change.key_type, {}};
    out.giver = out.key;
    const uint64_t map_type = types.map_registration ? types.map_registration : Codec::kMapRegistrationType;
    if (change.mark) {
        out.flavor = change.mark->flavor;
        out.map_registration = {change.mark->map_registration, map_type, {}};
    } else {
        out.flavor = Codec::kFlavorNone;
        out.map_registration = {0, map_type, {}};
    }
    return out;
}

// ---- the wire --------------------------------------------------------------------------------------------

/// The FDesignDataObjectId an Adventuring XP line of an FRewardInstance
/// names (design/commissions.json's): the leveling type and its table.
struct StoryXpIds {
    uint64_t adventuring = 0x62d14d5b567aULL, leveling_type = 0x52923a2d78d37dafULL;
};

/// `definitions` gives each item the durability it will be made with
/// (`items::created_durability`); without it the preview shows 0, which is
/// what every preview showed until 2026-10-22 (#89: "reward preview shows no
/// durability", while the reward itself came full).
inline protocol::emit::RewardInstanceWire story_reward_wire(const StoryReward& reward, const StoryTypes& types,
                                                            const StoryGuid& seed, uint64_t ticks,
                                                            const items::ItemDefinitionCatalog* definitions = nullptr,
                                                            const StoryXpIds& ids = {}) {
    protocol::emit::RewardInstanceWire out;
    uint32_t index = 0;
    for (const auto& item : reward.items) {
        protocol::emit::PlainItemWireState wire;
        wire.instance.id = commission_guid_hex(commission_derived_guid(seed, index++));
        wire.instance.variant.item_id = item.item;
        wire.quantity = item.quantity;
        wire.quality = item.quality;
        wire.creation_time = ticks;
        if (definitions) wire.durability = items::created_durability(*definitions, item.item, item.quality);
        out.items.push_back(std::move(wire));
    }
    out.node_xp = reward.node_xp;
    const auto adventuring = reward.xp("Adventuring");
    if (adventuring > 0)
        out.experience.push_back({{ids.adventuring, ids.leveling_type}, static_cast<int32_t>(adventuring)});
    for (const auto table : reward.tables) out.source_tables.push_back({table, types.reward_table});
    return out;
}

/// A story quest as field 2 carries it: retail's RVR_FTUE_QST_1113 at world
/// entry (pkt476) -- no instigating item, no source actor, parent or preview
/// (1113 was accepted from Shaper Tova and carries none), every objective in
/// the quest's order with its InstanceGuid, record, StartTime (-1 before it
/// was activated), the zero location, bRewardAggregated once it succeeded;
/// the quest's StartTime, Local, its reward, the city node of the zone it
/// began in (Bonfire's, Verra_ANV_StartingArea_Nikua's), the zero marker.
inline protocol::emit::QuestInstanceWire story_quest_wire(const StoryQuestInstance& instance, const StoryQuest& quest,
                                                          const StoryTypes& types,
                                                          const items::ItemDefinitionCatalog* definitions = nullptr,
                                                          const StoryXpIds& ids = {}) {
    story_validate_treasure(instance, quest, types);
    protocol::emit::QuestInstanceWire q;
    q.instigator_item_type = types.item;
    if (instance.treasure) {
        const auto& t = *instance.treasure;
        q.instigator_item = t.map_item;
        q.instigator_item_type = t.map_type;
        q.instigator_guid = t.map_instance;
        q.instigator_rarity = static_cast<uint8_t>(t.rarity);
    }
    q.preview = instance.preview;
    for (const auto& o : quest.objectives) {
        const auto* s = instance.objective(o.id);
        protocol::emit::QuestObjectiveWire wire;
        wire.instance = s ? s->instance : StoryGuid{};
        wire.record = o.id;
        wire.start = s ? s->started_at : -1.0;
        wire.reward_aggregated = s && s->succeeded;
        if (instance.treasure && o.id == instance.treasure->objective) {
            const auto& p = instance.treasure->socket_position_cm;
            wire.location = protocol::emit::QuestCodec::quantize(p[0], p[1], p[2]);
        }
        q.objectives.push_back(wire);
    }
    q.start = instance.started_at;
    q.locality = 1;
    q.reward = story_reward_wire(instance.reward, types, instance.instance, commission_ticks(instance.started_at),
                                 definitions, ids);
    q.node = instance.node;
    q.instance = instance.instance;
    q.record = instance.quest;
    return q;
}

/// Its variables, as field 4 carries them: the quest's four, then each
/// objective's seven in the quest's order (pkt476's 1113: 46). Built by
/// QuestCodec::quest_variables, as a commission's are. The instance's `locals`
/// are not sent: retail sends a quest's local variables last (pkt2180), which
/// this does not yet.
inline protocol::emit::QuestVariablesWire story_variables_wire(const StoryQuestInstance& instance,
                                                               const StoryQuest& quest) {
    using protocol::emit::QuestCodec;
    protocol::emit::QuestFlags flags;
    flags.completed = instance.status == StoryQuestStatus::Completed;
    flags.active = instance.status == StoryQuestStatus::Active;
    flags.failed = instance.status == StoryQuestStatus::Failed;
    flags.paused = false;
    std::vector<protocol::emit::QuestObjectiveVariables> objectives;
    for (const auto& o : quest.objectives) {
        const auto* s = instance.objective(o.id);
        StoryObjectiveState none;
        const auto& v = s ? *s : none;
        protocol::emit::QuestObjectiveVariables each;
        each.id = o.id;
        each.flags.completed = v.completed;
        each.flags.active = v.active;
        each.flags.failed = v.failed;
        each.flags.succeeded = v.succeeded;
        each.flags.hidden = v.hidden;
        each.flags.count = static_cast<int32_t>(v.count);
        each.flags.awake = v.awake;
        objectives.push_back(each);
    }
    return QuestCodec::quest_variables(quest.id, flags, objectives, {}, instance.instance);
}

/// Whether an objective's markers belong on the map now: it counts and
/// shows.
inline bool story_marker_shown(const StoryObjectiveState& s, const StoryObjective& o) {
    return s.counting() && !s.hidden && !o.markers.empty();
}

/// One objective's field-3 item (as a commission's, docs/crafting.md C5c):
/// ContextGuid zero, the objective's record, its InstanceGuid as the
/// requester, each marker's center rounded as the wire carries it.
inline protocol::emit::QuestObjectiveMarkerWire story_marker_wire(const StoryObjectiveState& s,
                                                                  const StoryObjective& o) {
    protocol::emit::QuestObjectiveMarkerWire out;
    out.objective = o.id;
    out.requester = s.instance;
    for (const auto& m : o.markers) {
        protocol::emit::QuestMarkerCluster cluster;
        cluster.display = m.display;
        cluster.center = protocol::emit::QuestCodec::quantize(m.center[0], m.center[1], m.center[2]);
        cluster.radius = m.radius;
        cluster.completes_goto = true;
        out.locations.push_back(cluster);
    }
    return out;
}

// Instance-aware field-3 helpers. Treasure never mutates StoryObjective::markers.
// The old overloads remain unchanged for all existing non-treasure callers.
bool story_marker_shown(const StoryQuestInstance& instance, const StoryQuest& quest, uint64_t objective);
protocol::emit::QuestObjectiveMarkerWire story_marker_wire(const StoryQuestInstance& instance,
                                                           const StoryQuest& quest, uint64_t objective);

// ---- a turn-in -----------------------------------------------------------------------------------------------

/// A stack the character holds, for a turn-in to take from.
struct StoryHeldStack {
    std::string id;           // the stack's instance GUID
    uint64_t item = 0;
    uint32_t quantity = 0;
};

/// Whether a counting TurnIn objective of a running quest hands over every
/// one of `items`: a dialogue's RemoveItem action response that takes them
/// is that hand-over's own, and leaves them for it to take (Safe, Fast,
/// Sure's "SQ_Lionhold_Clotharmor_TakeArtifacts", on the Automatic node
/// before the parcels' TurnIn, would take every parcel first, and the
/// hand-over would find none). One that takes items no hand-over covers
/// whole -- Got Goblin Goods' six goblin goods, three of which Riddance to
/// Rubbish's trash hand-over also takes -- takes them.
inline bool story_turn_in_covers(const StoryQuestBook& book, const StoryQuestCatalog& catalog,
                                 const std::vector<uint64_t>& items) {
    if (items.empty()) return false;
    for (const auto& q : book.active()) {
        const auto* quest = catalog.quest(q.quest);
        if (!quest) continue;
        for (const auto& s : q.objectives) {
            const auto* o = quest->objective(s.objective);
            if (!o || !s.counting() || o->type != "TurnIn") continue;
            bool all = true;
            for (const auto item : items)
                all = all && std::find(o->turn_in_items.begin(), o->turn_in_items.end(), item) != o->turn_in_items.end();
            if (all) return true;
        }
    }
    return false;
}

/// `held` reordered for a hand-over of `objective`'s items: the stacks of an
/// item another running quest still asks for -- one of its Collect or TurnIn
/// objectives names it, done or not (Got Goblin Goods' Old Strip of Leather,
/// which Sir Riktor's "I have your artifacts" asks to be held) -- go last, so
/// a hand-over that takes any of several items (Riddance to Rubbish's twelve
/// of the goblin trash) spends the others first. Returns those items with
/// the most any such objective counts (one each for Got Goblin Goods): what
/// a hand-over of every one held leaves behind (`story_turn_in_takes`).
inline std::map<uint64_t, uint32_t> story_turn_in_spare_others(const StoryQuestBook& book, const StoryQuestCatalog& catalog,
                                                               uint64_t objective, std::vector<StoryHeldStack>& held) {
    std::map<uint64_t, uint32_t> asked;
    for (const auto& q : book.active()) {
        const auto* quest = catalog.quest(q.quest);
        if (!quest || quest->objective(objective)) continue;
        for (const auto& o : quest->objectives)
            for (const auto* items : {&o.collect_items, &o.turn_in_items})
                for (const auto item : *items) asked[item] = std::max<uint32_t>(asked[item], o.target());
    }
    if (asked.empty()) return asked;
    std::stable_partition(held.begin(), held.end(), [&](const StoryHeldStack& h) { return !asked.count(h.item); });
    return asked;
}

/// What handing objective `o`'s items over takes from `held`: the
/// objective's count of them (1407's three Heartwood roots) -- or every one
/// held when they are quest items (`turn_in_all`: 1036's three Heartstones
/// for a count of one) -- as (stack, quantity), first stacks first. Nothing
/// when fewer than the count are held: the turn-in is refused and nothing is
/// taken. `every_held` takes every one held as `turn_in_all` does: a
/// repeatable quest's hand-over (this server's rule, 2026-11-25 -- a hoard of
/// 1,862 goblin refuse handed "Riddance to Rubbish" in 155 times, 12 a time)
/// -- but `spared`, what another running quest still asks for, stays as long
/// as the count is met without it (#1848: Riddance to Rubbish took Got Goblin
/// Goods' Old Strip of Leather and Rump Scratcher, and Sir Riktor's "I have
/// your artifacts" never showed again).
inline std::optional<std::vector<std::pair<std::string, uint32_t>>> story_turn_in_takes(
    const StoryObjective& o, const std::vector<StoryHeldStack>& held, bool every_held = false,
    const std::map<uint64_t, uint32_t>& spared = {}) {
    const auto wanted = [&](uint64_t item) {
        return std::find(o.turn_in_items.begin(), o.turn_in_items.end(), item) != o.turn_in_items.end();
    };
    uint64_t total = 0;
    std::map<uint64_t, uint64_t> by_item;
    for (const auto& h : held)
        if (wanted(h.item)) { total += h.quantity; by_item[h.item] += h.quantity; }
    const uint32_t need = o.target();
    if (o.turn_in_items.empty() || total < need) return std::nullopt;
    uint64_t kept = 0;
    for (const auto& [item, n] : spared)
        if (const auto it = by_item.find(item); it != by_item.end()) kept += std::min<uint64_t>(it->second, n);
    uint64_t take = o.turn_in_all ? total : every_held ? std::max<uint64_t>(need, total - kept) : need;
    std::vector<std::pair<std::string, uint32_t>> out;
    for (const auto& h : held) {
        if (!take) break;
        if (!wanted(h.item) || !h.quantity) continue;
        const auto n = static_cast<uint32_t>(std::min<uint64_t>(h.quantity, take));
        out.push_back({h.id, n});
        take -= n;
    }
    return out;
}

// ---- the store's shape (storage/postgres/story_quest_store.h) ------------------------------------------

/// The objectives column: the objectives as an array -- or, once the quest
/// has variables of its own (IncrementQuestVariable), {"objectives": [...],
/// "variables": {...}}, so a quest without any is stored as it always was.
inline nlohmann::json story_objectives_json(const StoryQuestInstance& instance) {
    story_validate_treasure(instance);
    auto out = nlohmann::json::array();
    for (const auto& s : instance.objectives)
        out.push_back({{"objective", fmt::format("{:#x}", s.objective)}, {"instance", commission_guid_hex(s.instance)},
                       {"awake", s.awake}, {"active", s.active}, {"hidden", s.hidden}, {"completed", s.completed},
                       {"succeeded", s.succeeded}, {"failed", s.failed}, {"started", s.started}, {"count", s.count},
                       {"started_at", s.started_at}});
    if (instance.locals.empty() && !instance.treasure) return out;
    nlohmann::json variables = nlohmann::json::object();
    for (const auto& [name, value] : instance.locals) variables[name] = value;
    nlohmann::json envelope = {{"objectives", out}, {"variables", variables}};
    if (instance.treasure) {
        envelope["version"] = 1;
        envelope["treasure"] = story_treasure_json(instance);
    }
    return envelope;
}
/// The quest's own variables out of the objectives column (none in the
/// array form).
inline std::map<std::string, int64_t> story_locals_from_json(const nlohmann::json& column) {
    story_validate_objectives_envelope(column);
    std::map<std::string, int64_t> out;
    if (!column.is_object() || !column.contains("variables")) return out;
    // Bound, not a temporary: items() over a temporary hands back references
    // into something already destroyed (items/loot_tables.h).
    const auto& variables = column.at("variables");
    for (const auto& [name, value] : variables.items()) out[name] = value.get<int64_t>();
    return out;
}
inline std::vector<StoryObjectiveState> story_objectives_from_json(const nlohmann::json& column) {
    story_validate_objectives_envelope(column);
    std::vector<StoryObjectiveState> out;
    const auto& rows = column.is_object() ? column.at("objectives") : column;
    for (const auto& row : rows) {
        StoryObjectiveState s;
        s.objective = StoryQuestCatalog::id(row.at("objective"));
        const auto guid = commission_guid_of(row.at("instance").get<std::string>());
        if (!guid) throw std::runtime_error("a stored objective's GUID is not 32 hex digits");
        s.instance = *guid;
        s.awake = row.value("awake", false);
        s.active = row.value("active", false);
        s.hidden = row.value("hidden", false);
        s.completed = row.value("completed", false);
        s.succeeded = row.value("succeeded", false);
        s.failed = row.value("failed", false);
        s.started = row.value("started", false);
        s.count = row.value("count", 0u);
        s.started_at = row.value("started_at", -1.0);
        out.push_back(s);
    }
    return out;
}
inline nlohmann::json story_reward_json(const StoryReward& reward) {
    auto items = nlohmann::json::array(), xp = nlohmann::json::array(), tables = nlohmann::json::array();
    for (const auto& i : reward.items)
        items.push_back({{"item", fmt::format("{:#x}", i.item)}, {"quantity", i.quantity}, {"quality", i.quality}});
    for (const auto& x : reward.experience) xp.push_back({{"type", x.type}, {"amount", x.amount}});
    for (const auto t : reward.tables) tables.push_back(fmt::format("{:#x}", t));
    return {{"items", items}, {"experience", xp}, {"node_xp", reward.node_xp}, {"tables", tables}};
}
inline StoryReward story_reward_from_json(const nlohmann::json& row) {
    StoryReward out;
    for (const auto& i : row.value("items", nlohmann::json::array()))
        out.items.push_back({StoryQuestCatalog::id(i.at("item")), i.value("quantity", 1u), i.value("quality", 1u)});
    for (const auto& x : row.value("experience", nlohmann::json::array()))
        out.experience.push_back({x.value("type", std::string{}), x.value("amount", int64_t{0})});
    out.node_xp = row.value("node_xp", 0);
    for (const auto& t : row.value("tables", nlohmann::json::array())) out.tables.push_back(StoryQuestCatalog::id(t));
    return out;
}

}  // namespace aoc::world
