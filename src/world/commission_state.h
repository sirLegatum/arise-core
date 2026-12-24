#pragma once
// A character's commissions (docs/crafting.md C5b-d): what it has accepted
// at a board, how far each objective is, which it has completed since the
// board last refreshed -- and how each goes on the wire, as the
// QuestConsumerComponent's FNarrativeQuestInstance (field 2), its map
// markers (field 3) and its eleven variables (field 4), and as the board
// list's FQuestPreview (handle 56).
// Pure: no clock (the synchronized seconds are passed in), no GUIDs of its
// own making (the server mints them), no store.
//
// The rules:
//  * a commission is accepted once at a time, and not again once completed
//    until the board refreshes (every `refresh_minutes`, on the hour: the
//    list's TimeOfLastRefresh); at most `kMaxActive` at once;
//  * a Kill objective counts a kill of a creature spawned from its target
//    sets, and for a node board's kill only one of its assets
//    (world/commission_catalog.h `credits_kill_of`), a TurnIn objective
//    what the 994 delivers, a GoTo objective its holder standing in one of
//    its areas (`arriving`; world/goto_arrival.h), a Gather objective one
//    per harvest that `credits_harvest` names, a Collect objective how many
//    of its items the character holds (`hold`); the count stops at the
//    objective's;
//  * a GoToSteps commission (the five SAN go-tos of several points, docs/crafting.md 2.4) is asked point by point: its holder
//    standing in the area of a point that is awake and not yet reached (`arriving`, which names the points) reaches it
//    (`reach_steps`): the point's bit in CommissionInstance::steps_done is set, the points it wakes are awake from then on
//    (world/commission_steps.h), and one is counted for each, so the commission is done at the number of its points; a game master's
//    `!commission progress` reaches the lowest active point (`lowest_active_step`) instead of crediting a count its points do not make;
//  * a commission may have a second objective (`CommissionInstance::next`:
//    the TurnIn after a fishing commission's Collect). It sleeps until the
//    first is done and then counts; the commission is done when both are.
//    Credit goes to the current objective only (`step`) and does not spill
//    over;
//  * at the count the objective is done: the variables say q.Completed 1,
//    o.Completed 1, o.Succeeded 1, o.Active 0, and field 2's objective
//    bRewardAggregated 1 -- retail's for a completed objective (unstuck
//    pkt3152's Iguana 20/20); bPendingCompletion stays 0;
//  * 719 completes a done commission: its rewards are paid, it leaves the
//    cache, and it is remembered as completed (bCompletedAlready);
//  * 374 abandons one: it leaves the cache and may be accepted again.
#include "items/durability.h"
#include "protocol/emit/commission_board_codec.h"
#include "protocol/emit/quest_codec.h"
#include "world/commission_catalog.h"
#include "world/game_clock.h"
#include "world/goto_arrival.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace aoc::world {

/// How a stored commission stands: accepted and counting, its objective
/// done (ready to complete at the board), or completed (kept for
/// bCompletedAlready).
enum class CommissionStatus : int { Active = 1, Done = 2, Completed = 3 };

const char* commission_status_name(CommissionStatus status);

using CommissionGuid = std::array<uint32_t, 4>;

/// An FGuid as 32 lowercase hex digits (craft_state_codec.h's), and back.
std::string commission_guid_hex(const CommissionGuid& guid);
std::optional<CommissionGuid> commission_guid_of(const std::string& hex);

/// The second objective of a two-objective commission (CommissionNextObjective) as it stands. It sleeps --
/// started_at -1, as retail's StartTime of an objective not yet activated (pkt476's -1.0, story_quest_wire) --
/// until the first objective is done.
struct CommissionStep {
    CommissionGuid instance{};   // the objective's InstanceGuid
    uint64_t objective = 0;      // t366
    uint32_t count = 0, target = 1;
    double started_at = -1;      // synchronized seconds it woke; -1 asleep
    bool done() const { return count >= target; }
};

struct CommissionInstance {
    CommissionGuid instance{};            // the quest's InstanceGuid: 719's, 374's, field 4's key
    CommissionGuid objective_instance{};  // the objective's InstanceGuid
    CommissionGuid preview{};             // the board list's preview InstanceGuid, 718's
    uint64_t quest = 0, objective = 0;
    std::string board;                    // the board's id: a C5 row's "<place>:<kind>", a node board's "plot:" + spawn key
    uint64_t node = 0;                    // its node: the quest's NodeId
    uint32_t count = 0, target = 1;
    /// A multi-step go-to's reached points: bit k is set once point k (Commission::steps[k]) is done, in the quest's order.
    /// Stored in character_quests.steps (migration 107); 0 for every other kind. A GoToSteps commission has no `next`, and
    /// no other commission has steps_done: `next` and step() are the second objective of a two-objective commission (the
    /// TurnIn after a fishing Collect), `steps_done` the points of a go-to of several. Both live on the one struct, and no
    /// row uses both.
    uint32_t steps_done = 0;
    CommissionStatus status = CommissionStatus::Active;
    double accepted_at = 0;               // synchronized seconds (world/game_clock.h): StartTime
    double completed_at = 0;              // synchronized seconds, once Completed
    std::optional<CommissionStep> next;   // the second objective, if the commission has one

    /// Which objective counts now: 0, or 1 once the first is done and a second follows.
    int step() const { return next && count >= target ? 1 : 0; }
    /// How many the current objective still needs.
    uint32_t remaining() const;
    /// Every objective is done.
    bool done() const { return count >= target && (!next || next->done()); }
};

/// A go-to commission whose holder stands in its area: the instance, and the
/// distance in cm from the holder to the center of the area that holds it. For a multi-step go-to (GoToSteps) `steps` names the
/// points the holder stands in the area of (indices into Commission::steps, in the quest's order) and `distance_cm` is the
/// distance to the first of them; a single go-to names none.
struct CommissionArrival {
    CommissionInstance* instance = nullptr;
    double distance_cm = 0;
    std::vector<uint32_t> steps;
};

/// One character's commissions.
class CommissionBook {
public:
    /// How many commissions a character holds at once: retail's limit, 30. It is
    /// EGameConstant::ASHES_MAX_ACTIVE_QUEST_QUANTITY, constant 190
    /// (client type layout); its value, 30.0, and the client's use of it
    /// are in docs/crafting.md, C5 "A character's commissions". The most a retail character is seen
    /// holding is 21, a data point and not the limit: 19 board commissions (zLegacy_Com_*) and 2
    /// zLegacy_MCOM_*, in the quest cache of the unstuck capture's pkt3152 (24
    /// quests, 3 of them no commissions; decoded_quests in
    /// design generator).
    static constexpr size_t kMaxActive = 30;

    /// What the store held: Active, Done and Completed rows.
    void restore(std::vector<CommissionInstance> rows);

    const std::vector<CommissionInstance>& active() const { return active_; }
    /// The book holds kMaxActive, and the client's card takes no click (docs/crafting.md, C5 "A character's commissions").
    bool full() const { return active_.size() >= kMaxActive; }
    const std::map<uint64_t, double>& completed() const { return completed_; }
    bool empty() const { return active_.empty() && completed_.empty(); }

    CommissionInstance* find(const CommissionGuid& instance);
    const CommissionInstance* find(const CommissionGuid& instance) const;
    CommissionInstance* find_quest(uint64_t quest);

    /// Whether `quest` was completed since the board's last refresh.
    bool completed_since(uint64_t quest, double refresh) const;

    /// Whether a commission taken under `preview` was completed: the preview a 718 named, or for a mayoral commission the bought
    /// commission's CommissionInstanceGuid (382), which is that one purchase at that one node. A zero preview is none.
    bool completed_preview(const CommissionGuid& preview) const {
        return preview != CommissionGuid{} && completed_previews_.count(preview) != 0;
    }

    /// Why `commission` cannot be accepted now; nothing when it can.
    std::optional<std::string> accept_refusal(const Commission& commission, double refresh) const;

    /// Accepts it: a new instance, Active at 0. A second objective, if the commission has one, sleeps under
    /// `next_instance`.
    CommissionInstance& accept(const Commission& commission, const CommissionBoardRow& board,
                               const CommissionGuid& instance, const CommissionGuid& objective_instance,
                               const CommissionGuid& preview, double now, const CommissionGuid& next_instance = {});

    /// Adds `n` to an Active commission's current objective, stopping at its target; how many were added. What
    /// is over does not go to the next objective. When the first objective reaches its target the second wakes
    /// (started_at = `now`); the commission is Done when every objective is. `now` is the synchronized clock; a
    /// one-objective commission never reads it.
    uint32_t credit(CommissionInstance& commission, uint32_t n, double now = 0);

    /// A Collect objective's count: how many of its items the character holds, up to the target. It goes down
    /// as well as up while the objective counts, and is frozen once it is done (the story rule,
    /// story_quest_state.h `holding`; the commission data does not say, so this is this server's inference).
    /// Whether the count changed. The caller has checked that the current objective is a Collect (`collecting`).
    bool hold(CommissionInstance& commission, uint32_t held, double now = 0);

    /// The commission completed at the board: out of the active list, and
    /// remembered. The completed instance, as it now stands.
    std::optional<CommissionInstance> complete(const CommissionGuid& instance, double now);

    /// Abandoned: out of the active list, nothing remembered.
    std::optional<CommissionInstance> abandon(const CommissionGuid& instance);

    /// `!commission reset`: everything forgotten.
    void clear();

    /// The Active kill commissions a creature spawned from `spawn_record` as
    /// the asset `asset` counts toward (Commission::credits_kill_of).
    std::vector<CommissionInstance*> crediting_kill(const CommissionCatalog& catalog, uint64_t spawn_record, uint64_t asset);

    /// The Active commissions one harvest counts toward (`Commission::credits_harvest`).
    std::vector<CommissionInstance*> crediting_harvest(const CommissionCatalog& catalog, uint64_t interaction);

    /// The Active commissions whose current objective is a Collect: the ones `hold` sets.
    std::vector<CommissionInstance*> collecting(const CommissionCatalog& catalog);

    /// The Active go-to commissions whose areas hold the point (x, y) in cm
    /// (world/goto_arrival.h `goto_reached`: an area's radius and kGoToSlackCm
    /// more, on the ground plane), each with its distance. A Done one is not
    /// returned again, and a Kill or a TurnIn never is.
    /// A multi-step go-to (GoToSteps) is asked for each of its ACTIVE points (awake and not reached, commission_step_active), on the
    /// point's goto AREA through the same goto_reached, and not on its marker circle: the area is what the quest data decides arrival
    /// on, the circle is what the map draws, and the two differ for Shortfang's point of TwoTotems (its circle stands 25 m on the
    /// ground, 44.8 m in 3-D, off its r500 area's centre). A row is returned once, with ALL the points whose areas hold the point
    /// (x, y), taken from the points that were active when this was asked: a point that one of them wakes is asked at the next call,
    /// as the story quests ask it (StoryQuestState::arrived succeeds every counting GoTo objective whose area holds the character,
    /// story_quest_state.h:488-500). Whether retail marks one or all of two overlapping points is not known (no capture holds a
    /// multi-step commission), and no shipped row has two active areas that overlap: TwoTotems' two are 494 m apart, a path has one
    /// point active at a time.
    std::vector<CommissionArrival> arriving(const CommissionCatalog& catalog, double x, double y);

    /// The Active InteractSteps commissions that have a point awake and not yet reached naming `actor_def` (CommissionGoToPoint::interact),
    /// each once with the indices of those points (distance_cm 0). A hidden point counts: its own success reveals it. Nothing for
    /// actor def 0, a GoToSteps row, a row that is not Active or a point already reached. The caller reaches them with
    /// `reach_steps`; that is how the use of a clue is credited (the V2 Interact objective names the clue's InteractableActorDef,
    /// docs/crafting.md "The five SAN Investigate commissions"; that retail credits the use so is inferred, the plan's HIGH risk).
    std::vector<CommissionArrival> interacting(const CommissionCatalog& catalog, uint64_t actor_def);

    /// Whether the clue `actor_def` is used up for this character: an Active or Done InteractSteps row has a REACHED point naming it
    /// (its bit in `steps_done`), and no Active row has a point naming it that is still active (`interacting` would be empty). Read from
    /// the masks alone. False for actor def 0, with no such row, and once the row leaves the book: `complete` moves it out and keeps
    /// no mask, `abandon` drops it, and the same commission taken again needs its clues. That the clue is hidden from the one who used
    /// it is this server's choice (docs/crafting.md choice 8b); retail's IAD/PID never deletes it.
    bool interact_spent(const CommissionCatalog& catalog, uint64_t actor_def) const;

    /// Marks the points `steps` (indices into Commission::steps) of an Active multi-step go-to reached: each that was active when
    /// this was called (awake and not reached; a point that another of `steps` wakes is not, whatever the order of the list) has its
    /// bit in `steps_done` set, and one is counted for it (`credit`, which stops at the target and makes the row Done at it). The
    /// points it wakes are not stored: awake is derived from the mask (commission_step_awake). A point that is asleep, one reached
    /// already (the same point twice counts once), an index the commission does not have, a row of another kind and a row that is not
    /// Active do nothing. How many points were marked.
    uint32_t reach_steps(const CommissionCatalog& catalog, CommissionInstance& instance, const std::vector<uint32_t>& steps);

    /// The lowest-indexed point of an Active multi-step go-to that can be reached now (awake and not reached,
    /// commission_step_active), the one `reach_steps` marks first; nothing for a row of another kind, a row that is not Active, a
    /// quest the catalog does not list, or a row with every point reached. A point that a reach wakes is asked at the next call.
    std::optional<uint32_t> lowest_active_step(const CommissionCatalog& catalog, const CommissionInstance& instance) const;

private:
    /// After a count moved: the second objective wakes once the first is done, and the commission is Done once
    /// every objective is.
    static void settle(CommissionInstance& commission, double now);

    std::vector<CommissionInstance> active_;
    std::map<uint64_t, double> completed_;
    std::set<CommissionGuid> completed_previews_;   // the previews of the completed rows (completed_preview)
};

/// A mayoral commission's repeat rule (C3; docs/mayor-commissions.md "The Mayoral board"): the character completed THIS bought
/// commission -- the one under `instance`, its CommissionInstanceGuid, which a taken mayoral quest keeps as its preview -- and its
/// record allows one completion (AllowMultipleCompletion false). What the 229 card's bPlayerAlreadyCompleted says and what a 382
/// is refused for. Per bought commission, not per record: the same once-only record bought at another node, or bought again
/// after this one ran out, is a commission of its own (retail keeps the completions per bought commission: the 228's active
/// entry carries its own CharactersCompleted). The store keeps one Completed row per quest and node (QuestStore::save), so a
/// node's running purchase survives a restart: a node runs one purchase of a record at a time (MayorCommissions).
inline bool mayoral_completed_already(const CommissionBook& book, const Commission& commission, const CommissionGuid& instance) {
    return commission.mayoral && !commission.mayoral->allow_multiple_completion && book.completed_preview(instance);
}

/// When the board last refreshed: the start of the current refresh period,
/// on the hour for retail's 60 minutes.
/// `now` is the synchronized clock (world/game_clock.h, Unix seconds), so a
/// board refreshes on the hour of the wall clock.
double commission_refresh_time(double now, uint32_t refresh_minutes);

/// FDateTime ticks of a synchronized second (Unix seconds): the wall-clock date.
uint64_t commission_ticks(double seconds);

/// A GUID made from another and an index, stable: the reward items'
/// FItemInstance GUIDs, which must be the same every time a quest or a
/// preview is sent. Never zero.
CommissionGuid commission_derived_guid(const CommissionGuid& seed, uint32_t index);

/// The InstanceGuid of point `step` (0-based, Commission::steps' order) of a multi-step go-to: derived from the Custom
/// objective's own (`CommissionInstance::objective_instance`) and the point's index, so it is the same every time the quest is
/// sent and needs no storage. THIS SERVER'S CHOICE, inferred: no capture holds a multi-step commission, so how retail names the
/// instances of its objectives is not known. Not `objective_instance` itself, which stays the Custom's.
CommissionGuid commission_step_guid(const CommissionGuid& objective_instance, uint32_t step);

/// The FRewardInstance a commission shows and pays: its sample items (each
/// an FItemInstance with a GUID made from `seed`, created at `ticks`), node
/// XP, its XP and its reward tables.
/// `definitions` gives each item the durability it will be made with, as
/// `story_reward_wire` does.
/// `payee` is who is shown it: its Currency is what commission_currency_paid pays them (a mayoral row's reputation and scrip,
/// docs/mayor-commissions.md "Currency"). nullopt shows no Currency, the FRewardInstance every other path sends.
/// Runtime XP multipliers applied when a commission is completed (adventuring/profession live rates and player
/// modifiers, plus node XP scaling), so commission board and journal previews match the actual XP granted (#1995).
struct CommissionXpScale {
    double adventuring = 1.0;
    double profession = 1.0;
    std::function<int32_t(int32_t)> node_xp;
};

protocol::emit::RewardInstanceWire commission_reward_wire(const Commission& commission,
                                                          const CommissionTypes& types,
                                                          const CommissionGuid& seed, uint64_t ticks,
                                                          const items::ItemDefinitionCatalog* definitions = nullptr,
                                                          const std::optional<CommissionPayee>& payee = std::nullopt,
                                                          const CommissionXpScale& xp_scale = {});

/// A commission as field 2 carries it: retail's accepted commission
/// (rottenrogues pkt202; Bonfire's in the Emberspring revive pkt476) -- no
/// instigating item, the 718's guid as QuestPreviewGuid, one objective at
/// the zero vector, Local, the reward, the board's node, the zero marker
/// that completes a GoTo; a done objective has bRewardAggregated.
/// A multi-step go-to lists every objective of the quest in its order, the GoTo points and the Custom last (as field 2 lists a
/// multi-objective quest, 1113's six in pkt476 and Daragal's eleven in unstuck pkt3152): a point reached is aggregated (Daragal's
/// Goto1-4 done: 1), the Custom as the one objective of the other kinds; a point not awake yet has no StartTime (-1.0, pkt2180's
/// not-activated objective), one that is has the commission's. The StartTime of a point woken later is INFERRED as the quest's: no
/// capture holds a multi-step commission, and the instance does not keep when a point was woken.
/// `payee` is the holder at the commission's node (commission_reward_wire).
protocol::emit::QuestInstanceWire commission_quest_wire(const CommissionInstance& instance,
                                                        const Commission& commission,
                                                        const CommissionTypes& types,
                                                        const items::ItemDefinitionCatalog* definitions = nullptr,
                                                        const std::optional<CommissionPayee>& payee = std::nullopt,
                                                        const CommissionXpScale& xp_scale = {});

/// Its map markers, as field 3 carries them (docs/crafting.md C5c): retail's
/// item for an accepted commission (rottenrogues pkt202, the Emberspring
/// revive's Bonfire three in pkt476) -- ContextGuid zero, the objective's
/// record, the objective's InstanceGuid as RequesterContextGuid (the client
/// draws the item on the objective both name), and each marker with its
/// center rounded as the wire carries it, a GoTo that completes, no
/// location, no override. The client drops it once the objective is no
/// longer Active (exe protocol-ref).
/// A go-to commission's markers are its override's circles, which the client
/// draws; the area it is done in is `goto_areas`, not drawn. No capture holds
/// a go-to commission, so its item is built on the form above and is not
/// pinned to the bit. Retail's story GoTo items carry the quest's InstanceGuid
/// as ContextGuid (unstuck pkt3152, design generator/
/// questcomp_field3_worldentry_unstuck_tank_pkt3152); ours stay zero, as a
/// story quest's do (story_quest_state.h `story_marker_wire`).
protocol::emit::QuestObjectiveMarkerWire commission_marker_wire(const CommissionInstance& instance,
                                                                const Commission& commission);

/// The map markers of point `step` of a multi-step go-to, as field 3 carries them: `commission_marker_wire`'s item for the point's
/// objective -- its record, the circles of the point, and the point's own InstanceGuid (`commission_step_guid`) as the requester. The
/// client draws the item on the objective it names while that objective is Active, so the caller sends it for an active point only
/// (commission_step_active) and takes it back once the point is reached. Not pinned to a capture: no capture holds a multi-step
/// commission. An empty item for a point the commission does not have.
protocol::emit::QuestObjectiveMarkerWire commission_step_marker_wire(const CommissionInstance& instance,
                                                                     const Commission& commission, uint32_t step);

/// Its variables, as field 4 carries them: the quest's four and the first objective's seven (eleven), then the
/// second objective's seven if there is one -- story_variables_wire's order (pkt476's 1113: 4 + 7 per objective), both built by
/// QuestCodec::quest_variables.
/// The quest is Completed when every objective is. A sleeping second objective is not Active and is Awake as its
/// bDefaultAwake says (`commission`, for the catalog row's; true without it). No capture holds a two-objective
/// commission's variables: the shape is 1113's, and inferred.
/// A multi-step go-to (docs/crafting.md 2.4; `commission` given, as every caller that holds the row does) is the quest's four, seven for
/// each of its GoTo points in the quest's order, seven for the Custom objective last, and the quest's local variable `<quest
/// name>.<custom name>.NumObjectiveCompletions` -- 4 + 7 x (N + 1) + 1, the shape of pkt2180's DutyPatrol (26: 3 objectives and a local),
/// built by the same QuestCodec::quest_variables. A point reached is Completed, Succeeded, not Active, Count 1; an awake one that is not
/// is Active; one still asleep is not Awake and is Hidden, as the story engine leaves an objective its predecessor has not revealed
/// (story_quest_state.h `start_into`, `reveal`, `activate`). The Custom's count and the local are the number of points reached
/// (`instance.count`, capped at the target); that the local is raised by the points' OnSuccess is the quest data's
/// (node_commissions_cachedb.json), when and how retail sends it is not captured.
protocol::emit::QuestVariablesWire commission_variables_wire(const CommissionInstance& instance,
                                                             const Commission* commission = nullptr);

/// The board's list for a character: each commission the board offers,
/// under the preview InstanceGuid `previews` holds for it, with
/// bCompletedAlready for those completed since the refresh. A multi-step go-to previews the points awake at the start
/// (InitialObjectives: TwoTotems' two, a path's first), not the Custom -- an INFERENCE: the only captured preview holds one
/// objective (src/protocol/tools/captured_subdialogue_quest_accept_treasuremap_pkt63.meta.txt:14), and the client round or a capture of the board
/// decides it.
protocol::emit::CommissionBoardListWire commission_board_list(
        const CommissionCatalog& catalog, const CommissionBoardRow& board, const CommissionGuid& board_guid,
        const std::map<uint64_t, CommissionGuid>& previews, const CommissionBook* book, double refresh,
        const items::ItemDefinitionCatalog* definitions = nullptr,
        const CommissionXpScale& xp_scale = {});

/// Puts back, over the window's new guid in `previews`, the preview each commission `book` holds was taken under,
/// whichever board it was taken from, so its card shows it held: the client finds a card's quest by QuestPreviewGuid ==
/// the card's guid (docs/crafting.md, "Node boards"). Two boards that list the same commission (Hammer Rest's and Hammer's
/// Rest Outpost's, #1152) both show it held. A commission taken under no preview leaves the window's guid.
void keep_held_previews(const CommissionBook& book, std::map<uint64_t, CommissionGuid>& previews);

}  // namespace aoc::world
