#include "world/commission_state.h"

#include "items/durability.h"
#include "protocol/emit/commission_board_codec.h"
#include "protocol/emit/craft_state_codec.h"
#include "protocol/emit/quest_codec.h"
#include "world/commission_catalog.h"
#include "world/commission_steps.h"
#include "world/game_clock.h"
#include "world/goto_arrival.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace aoc::world {

const char* commission_status_name(CommissionStatus status) {
    switch (status) {
    case CommissionStatus::Active: return "Active";
    case CommissionStatus::Done: return "Done";
    case CommissionStatus::Completed: return "Completed";
    }
    return "Active";
}

std::string commission_guid_hex(const CommissionGuid& guid) {
    return protocol::emit::CraftStateCodec::guid_hex(guid);
}

std::optional<CommissionGuid> commission_guid_of(const std::string& hex) {
    return protocol::emit::CraftStateCodec::guid_words(hex);
}

uint32_t CommissionInstance::remaining() const {
    const auto& count_now = step() ? next->count : count;
    const auto& target_now = step() ? next->target : target;
    return target_now - std::min(count_now, target_now);
}

void CommissionBook::restore(std::vector<CommissionInstance> rows) {
    active_.clear();
    completed_.clear();
    completed_previews_.clear();
    for (auto& row : rows) {
        if (row.status == CommissionStatus::Completed) {
            auto& at = completed_[row.quest];
            at = std::max(at, row.completed_at);
            if (row.preview != CommissionGuid{}) completed_previews_.insert(row.preview);
        } else {
            row.status = row.done() ? CommissionStatus::Done : CommissionStatus::Active;
            active_.push_back(std::move(row));
        }
    }
}

CommissionInstance* CommissionBook::find(const CommissionGuid& instance) {
    for (auto& each : active_)
        if (each.instance == instance) return &each;
    return nullptr;
}

const CommissionInstance* CommissionBook::find(const CommissionGuid& instance) const {
    return const_cast<CommissionBook*>(this)->find(instance);
}

CommissionInstance* CommissionBook::find_quest(uint64_t quest) {
    for (auto& each : active_)
        if (each.quest == quest) return &each;
    return nullptr;
}

bool CommissionBook::completed_since(uint64_t quest, double refresh) const {
    const auto it = completed_.find(quest);
    return it != completed_.end() && it->second >= refresh;
}

std::optional<std::string> CommissionBook::accept_refusal(const Commission& commission, double refresh) const {
    for (const auto& each : active_)
        if (each.quest == commission.quest) return std::string("You have accepted this commission already.");
    if (completed_since(commission.quest, refresh))
        return std::string("You have completed this commission; the board offers it again at its refresh.");
    if (full()) return "You have " + std::to_string(kMaxActive) + " commissions already.";
    return std::nullopt;
}

CommissionInstance& CommissionBook::accept(const Commission& commission, const CommissionBoardRow& board,
                                           const CommissionGuid& instance, const CommissionGuid& objective_instance,
                                           const CommissionGuid& preview, double now,
                                           const CommissionGuid& next_instance) {
    CommissionInstance made;
    made.instance = instance;
    made.objective_instance = objective_instance;
    made.preview = preview;
    made.quest = commission.quest;
    made.objective = commission.objective;
    made.board = board.id;
    made.node = board.node;
    made.target = commission.count;
    made.accepted_at = now;
    if (commission.next) {
        made.next.emplace();
        made.next->instance = next_instance;
        made.next->objective = commission.next->objective;
        made.next->target = commission.next->count;
    }
    active_.push_back(made);
    return active_.back();
}

uint32_t CommissionBook::credit(CommissionInstance& commission, uint32_t n, double now) {
    if (commission.status != CommissionStatus::Active || !n) return 0;
    uint32_t& count = commission.step() ? commission.next->count : commission.count;
    const uint32_t target = commission.step() ? commission.next->target : commission.target;
    const uint32_t added = std::min(n, target - std::min(count, target));
    count += added;
    settle(commission, now);
    return added;
}

bool CommissionBook::hold(CommissionInstance& commission, uint32_t held, double now) {
    if (commission.status != CommissionStatus::Active) return false;
    uint32_t& count = commission.step() ? commission.next->count : commission.count;
    const uint32_t target = commission.step() ? commission.next->target : commission.target;
    const uint32_t held_now = std::min(held, target);
    if (held_now == count) return false;
    count = held_now;
    settle(commission, now);
    return true;
}

std::optional<CommissionInstance> CommissionBook::complete(const CommissionGuid& instance, double now) {
    for (auto it = active_.begin(); it != active_.end(); ++it) {
        if (it->instance != instance) continue;
        CommissionInstance done = *it;
        done.status = CommissionStatus::Completed;
        done.completed_at = now;
        active_.erase(it);
        completed_[done.quest] = now;
        if (done.preview != CommissionGuid{}) completed_previews_.insert(done.preview);
        return done;
    }
    return std::nullopt;
}

std::optional<CommissionInstance> CommissionBook::abandon(const CommissionGuid& instance) {
    for (auto it = active_.begin(); it != active_.end(); ++it) {
        if (it->instance != instance) continue;
        CommissionInstance gone = *it;
        active_.erase(it);
        return gone;
    }
    return std::nullopt;
}

void CommissionBook::clear() {
    active_.clear();
    completed_.clear();
    completed_previews_.clear();
}

std::vector<CommissionInstance*> CommissionBook::crediting_kill(const CommissionCatalog& catalog, uint64_t spawn_record,
                                                                 uint64_t asset) {
    std::vector<CommissionInstance*> out;
    for (auto& each : active_) {
        const auto* commission = catalog.commission(each.quest);
        if (commission && each.status == CommissionStatus::Active && commission->credits_kill_of(spawn_record, asset))
            out.push_back(&each);
    }
    return out;
}

std::vector<CommissionInstance*> CommissionBook::crediting_harvest(const CommissionCatalog& catalog,
                                                                    uint64_t interaction) {
    std::vector<CommissionInstance*> out;
    for (auto& each : active_) {
        const auto* commission = catalog.commission(each.quest);
        if (commission && each.status == CommissionStatus::Active && commission->credits_harvest(interaction))
            out.push_back(&each);
    }
    return out;
}

std::vector<CommissionInstance*> CommissionBook::collecting(const CommissionCatalog& catalog) {
    std::vector<CommissionInstance*> out;
    for (auto& each : active_) {
        const auto* commission = catalog.commission(each.quest);
        if (commission && each.status == CommissionStatus::Active &&
            commission->type_at(each.step()) == CommissionObjectiveType::Collect)
            out.push_back(&each);
    }
    return out;
}

std::vector<CommissionArrival> CommissionBook::arriving(const CommissionCatalog& catalog, double x, double y) {
    std::vector<CommissionArrival> out;
    for (auto& each : active_) {
        if (each.status != CommissionStatus::Active) continue;
        const auto* commission = catalog.commission(each.quest);
        if (!commission) continue;
        if (commission->type == CommissionObjectiveType::GoTo) {
            if (const auto distance = goto_reached(commission->goto_areas, x, y)) {
                CommissionArrival arrival;
                arrival.instance = &each;
                arrival.distance_cm = *distance;
                out.push_back(std::move(arrival));
            }
        } else if (commission->has_steps()) {
            // An Interact point has no area and is reached by `interacting`.
            // The goto area of each active point, never its circle (see the header). All that hold, from the points active now.
            CommissionArrival arrival;
            arrival.instance = &each;
            for (uint32_t k = 0; k < commission->steps.size(); ++k) {
                if (!commission_step_active(commission->steps, each.steps_done, k)) continue;
                const auto distance = goto_reached(commission->steps[k].goto_areas, x, y);
                if (!distance) continue;
                if (arrival.steps.empty()) arrival.distance_cm = *distance;
                arrival.steps.push_back(k);
            }
            if (!arrival.steps.empty()) out.push_back(std::move(arrival));
        }
    }
    return out;
}

std::vector<CommissionArrival> CommissionBook::interacting(const CommissionCatalog& catalog, uint64_t actor_def) {
    std::vector<CommissionArrival> out;
    if (actor_def == 0) return out;
    for (auto& each : active_) {
        if (each.status != CommissionStatus::Active) continue;
        const auto* commission = catalog.commission(each.quest);
        if (!commission || commission->type != CommissionObjectiveType::InteractSteps) continue;
        CommissionArrival arrival;
        arrival.instance = &each;
        for (uint32_t k = 0; k < commission->steps.size(); ++k)
            if (commission->steps[k].interact == actor_def && commission_step_active(commission->steps, each.steps_done, k))
                arrival.steps.push_back(k);
        if (!arrival.steps.empty()) out.push_back(std::move(arrival));
    }
    return out;
}

bool CommissionBook::interact_spent(const CommissionCatalog& catalog, uint64_t actor_def) const {
    if (actor_def == 0) return false;
    bool reached = false;
    for (const auto& each : active_) {
        if (each.status != CommissionStatus::Active && each.status != CommissionStatus::Done) continue;
        const auto* commission = catalog.commission(each.quest);
        if (!commission || commission->type != CommissionObjectiveType::InteractSteps) continue;
        for (uint32_t k = 0; k < commission->steps.size(); ++k) {
            if (commission->steps[k].interact != actor_def) continue;
            // A point still active on an Active row is a use to come: the clue is not spent for that row.
            if (each.status == CommissionStatus::Active && commission_step_active(commission->steps, each.steps_done, k)) return false;
            if ((each.steps_done & (uint32_t{1} << k)) != 0) reached = true;
        }
    }
    return reached;
}

uint32_t CommissionBook::reach_steps(const CommissionCatalog& catalog, CommissionInstance& instance,
                                     const std::vector<uint32_t>& steps) {
    if (instance.status != CommissionStatus::Active) return 0;
    const auto* commission = catalog.commission(instance.quest);
    if (!commission || !commission->has_steps()) return 0;
    // The points that count are those active when this was asked, as arriving() names them: a point that one of `steps` wakes is not
    // reached by the same call, whatever the order of the list.
    const uint32_t asked = instance.steps_done;
    uint32_t reached = 0;
    for (const auto step : steps) {
        // Active is false for an index past the commission's points, so the shift stays inside the 32-bit mask.
        if (!commission_step_active(commission->steps, asked, step)) continue;
        const uint32_t bit = uint32_t{1} << step;
        if ((instance.steps_done & bit) != 0) continue;  // the same point twice in one list counts once
        instance.steps_done |= bit;
        ++reached;
    }
    credit(instance, reached);
    return reached;
}

std::optional<uint32_t> CommissionBook::lowest_active_step(const CommissionCatalog& catalog,
                                                           const CommissionInstance& instance) const {
    if (instance.status != CommissionStatus::Active) return std::nullopt;
    const auto* commission = catalog.commission(instance.quest);
    if (!commission || !commission->has_steps()) return std::nullopt;
    for (uint32_t k = 0; k < commission->steps.size(); ++k)
        if (commission_step_active(commission->steps, instance.steps_done, k)) return k;
    return std::nullopt;
}

void CommissionBook::settle(CommissionInstance& commission, double now) {
    if (commission.next && commission.count >= commission.target && commission.next->started_at < 0)
        commission.next->started_at = now;
    if (commission.done()) commission.status = CommissionStatus::Done;
}

double commission_refresh_time(double now, uint32_t refresh_minutes) {
    const double period = std::max<uint32_t>(1, refresh_minutes) * 60.0;
    return std::floor(now / period) * period;
}

uint64_t commission_ticks(double seconds) {
    constexpr uint64_t kUnixEpochTicks = 621355968000000000ULL;
    return kUnixEpochTicks + static_cast<uint64_t>(std::llround(std::max(0.0, seconds) * 1000.0)) * 10000ULL;
}

CommissionGuid commission_derived_guid(const CommissionGuid& seed, uint32_t index) {
    CommissionGuid out{};
    uint64_t state = (static_cast<uint64_t>(seed[0]) << 32 | seed[1]) ^
                     ((static_cast<uint64_t>(seed[2]) << 32 | seed[3]) * 0x9E3779B97F4A7C15ULL) ^
                     (static_cast<uint64_t>(index + 1) * 0xD1B54A32D192ED03ULL);
    for (size_t i = 0; i < 4; i += 2) {
        uint64_t z = (state += 0x9E3779B97F4A7C15ULL);
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
        z ^= z >> 31;
        out[i] = static_cast<uint32_t>(z);
        out[i + 1] = static_cast<uint32_t>(z >> 32);
    }
    if (!(out[0] | out[1] | out[2] | out[3])) out[0] = 1;
    return out;
}

CommissionGuid commission_step_guid(const CommissionGuid& objective_instance, uint32_t step) {
    return commission_derived_guid(objective_instance, step);
}

protocol::emit::RewardInstanceWire commission_reward_wire(const Commission& commission,
                                                          const CommissionTypes& types,
                                                          const CommissionGuid& seed, uint64_t ticks,
                                                          const items::ItemDefinitionCatalog* definitions,
                                                          const std::optional<CommissionPayee>& payee,
                                                          const CommissionXpScale& xp_scale) {
    protocol::emit::RewardInstanceWire out;
    uint32_t index = 0;
    for (const auto& item : commission.reward.items) {
        protocol::emit::PlainItemWireState wire;
        wire.instance.id = commission_guid_hex(commission_derived_guid(seed, index++));
        wire.instance.variant.item_id = item.item;
        wire.quantity = item.count;
        wire.quality = item.quality;
        wire.creation_time = ticks;
        if (definitions) wire.durability = items::created_durability(*definitions, item.item, item.quality);
        out.items.push_back(std::move(wire));
    }
    out.node_xp = xp_scale.node_xp ? xp_scale.node_xp(commission.reward.node_xp) : commission.reward.node_xp;
    constexpr uint64_t kAdventuringLevelingType = 0x62d14d5b567aULL;
    for (const auto& xp : commission.reward.experience) {
        const double mult = (xp.leveling_type == kAdventuringLevelingType) ? xp_scale.adventuring : xp_scale.profession;
        int32_t amount = xp.amount;
        if (xp.amount > 0 && mult > 0.0 && mult != 1.0) {
            const auto scaled = static_cast<int64_t>(std::llround(static_cast<double>(xp.amount) * mult));
            amount = static_cast<int32_t>(std::clamp<int64_t>(std::max<int64_t>(1, scaled), 1,
                                                              std::numeric_limits<int32_t>::max()));
        }
        out.experience.push_back({{xp.id, xp.type}, amount});
    }
    if (payee)
        for (const auto& paid : commission_currency_paid(commission.reward, *payee))
            out.currency.push_back({{paid.currency, paid.type}, paid.amount});
    for (const auto& [table, name] : commission.reward.tables) out.source_tables.push_back({table, types.reward_table});
    return out;
}

protocol::emit::QuestInstanceWire commission_quest_wire(const CommissionInstance& instance,
                                                        const Commission& commission,
                                                        const CommissionTypes& types,
                                                        const items::ItemDefinitionCatalog* definitions,
                                                        const std::optional<CommissionPayee>& payee,
                                                        const CommissionXpScale& xp_scale) {
    protocol::emit::QuestInstanceWire q;
    q.instigator_item_type = types.item;
    q.preview = instance.preview;
    if (commission.has_steps()) {
        // The GoTo points in the quest's order, the Custom after them below. A point not awake has no StartTime (-1.0), an
        // awake one the commission's (inferred for one woken later), a reached one is aggregated (see the header).
        for (uint32_t k = 0; k < commission.steps.size(); ++k) {
            protocol::emit::QuestObjectiveWire point;
            point.instance = commission_step_guid(instance.objective_instance, k);
            point.record = commission.steps[k].objective;
            point.start = commission_step_awake(commission.steps, instance.steps_done, k) ? instance.accepted_at : -1.0;
            point.reward_aggregated = commission_step_reached(instance.steps_done, k);
            q.objectives.push_back(point);
        }
    }
    protocol::emit::QuestObjectiveWire objective;
    objective.instance = instance.objective_instance;
    objective.record = instance.objective;
    objective.start = instance.accepted_at;
    objective.reward_aggregated = instance.count >= instance.target;
    q.objectives.push_back(objective);
    if (instance.next) {
        // A second objective follows story_quest_wire's: its own InstanceGuid, StartTime -1 until it woke,
        // bRewardAggregated once done. No capture holds a commission with two objectives; this is 1113's shape
        // (pkt476) and so inferred.
        protocol::emit::QuestObjectiveWire second;
        second.instance = instance.next->instance;
        second.record = instance.next->objective;
        second.start = instance.next->started_at;
        second.reward_aggregated = instance.next->done();
        q.objectives.push_back(second);
    }
    q.start = instance.accepted_at;
    q.locality = 1;
    q.reward = commission_reward_wire(commission, types, instance.instance, commission_ticks(instance.accepted_at),
                                      definitions, payee, xp_scale);
    q.node = instance.node;
    q.instance = instance.instance;
    q.record = instance.quest;
    return q;
}

namespace {

/// One objective's field-3 item: the circles of `markers`, each center rounded as the wire carries it, for the objective
/// `objective` whose InstanceGuid is `requester`.
protocol::emit::QuestObjectiveMarkerWire marker_item(uint64_t objective, const CommissionGuid& requester,
                                                     const std::vector<CommissionMarker>& markers) {
    protocol::emit::QuestObjectiveMarkerWire out;
    out.objective = objective;
    out.requester = requester;
    for (const auto& marker : markers) {
        protocol::emit::QuestMarkerCluster cluster;
        cluster.display = marker.display;
        cluster.center = protocol::emit::QuestCodec::quantize(marker.center[0], marker.center[1], marker.center[2]);
        cluster.radius = marker.radius;
        cluster.completes_goto = true;
        out.locations.push_back(cluster);
    }
    return out;
}

}  // namespace

protocol::emit::QuestObjectiveMarkerWire commission_marker_wire(const CommissionInstance& instance,
                                                                const Commission& commission) {
    return marker_item(instance.objective, instance.objective_instance, commission.markers);
}

protocol::emit::QuestObjectiveMarkerWire commission_step_marker_wire(const CommissionInstance& instance,
                                                                     const Commission& commission, uint32_t step) {
    if (step >= commission.steps.size()) return {};
    return marker_item(commission.steps[step].objective, commission_step_guid(instance.objective_instance, step),
                       commission.steps[step].markers);
}

protocol::emit::QuestVariablesWire commission_variables_wire(const CommissionInstance& instance,
                                                             const Commission* commission) {
    protocol::emit::QuestFlags quest;
    quest.completed = instance.done();
    std::vector<protocol::emit::QuestObjectiveVariables> objectives;
    if (commission && commission->has_steps()) {
        // The GoTo points in the quest's order. A reached one is done with its single count; an awake one waits; one still asleep is
        // neither awake nor active and hidden until its predecessor reveals it.
        for (uint32_t k = 0; k < commission->steps.size(); ++k) {
            protocol::emit::QuestObjectiveVariables point;
            point.id = commission->steps[k].objective;
            if (commission_step_reached(instance.steps_done, k)) {
                point.flags.completed = point.flags.succeeded = true;
                point.flags.active = false;
                point.flags.count = 1;
            } else if (commission_step_awake(commission->steps, instance.steps_done, k)) {
                point.flags.count = 0;
                // An Interact clue is awake and Hidden until its own success reveals it (Reveal(self) in its OnSuccess): Awake,
                // Active, Hidden, Count 0. INFERRED, no capture holds the variables of a hidden awake objective (plan's MEDIUM risk).
                if (commission->steps[k].hidden) point.flags.hidden = true;
            } else {
                point.flags.active = false;
                point.flags.awake = false;
                point.flags.hidden = true;
            }
            objectives.push_back(point);
        }
        // The Custom last: the other kinds' objective, counting the points reached, and the quest's local counter of the same.
        // The Count as the points reached is INFERRED by analogy, no capture holds this Custom (docs/crafting.md, "Wire,
        // inferred" of the five SAN go-tos of several steps: BuyOrder_03's Custom counts past its CompletionCount in pkt2180).
        const auto reached = static_cast<int32_t>(std::min(instance.count, instance.target));
        protocol::emit::QuestObjectiveVariables custom;
        custom.id = instance.objective;
        custom.flags.count = reached;
        if (instance.done()) {
            custom.flags.completed = custom.flags.succeeded = true;
            custom.flags.active = false;
        }
        objectives.push_back(custom);
        protocol::emit::QuestLocalVariable counter;
        counter.name = commission->name + "." + commission->objective_name + ".NumObjectiveCompletions";
        counter.value = reached;
        return protocol::emit::QuestCodec::quest_variables(instance.quest, quest, objectives,
                                                           std::vector<protocol::emit::QuestLocalVariable>{counter},
                                                           instance.instance);
    }
    protocol::emit::QuestObjectiveVariables first;
    first.id = instance.objective;
    first.flags.count = static_cast<int32_t>(std::min(instance.count, instance.target));
    if (instance.count >= instance.target) {
        first.flags.completed = first.flags.succeeded = true;
        first.flags.active = false;
    }
    objectives.push_back(first);
    if (instance.next) {
        protocol::emit::QuestObjectiveVariables second;
        second.id = instance.next->objective;
        second.flags.count = static_cast<int32_t>(std::min(instance.next->count, instance.next->target));
        if (instance.next->done()) {
            second.flags.completed = second.flags.succeeded = true;
            second.flags.active = false;
        } else if (instance.next->started_at < 0) {
            second.flags.active = false;
            second.flags.awake = commission && commission->next ? commission->next->default_awake : true;
        }
        objectives.push_back(second);
    }
    return protocol::emit::QuestCodec::quest_variables(instance.quest, quest, objectives, {}, instance.instance);
}

protocol::emit::CommissionBoardListWire commission_board_list(
        const CommissionCatalog& catalog, const CommissionBoardRow& board, const CommissionGuid& board_guid,
        const std::map<uint64_t, CommissionGuid>& previews, const CommissionBook* book, double refresh,
        const items::ItemDefinitionCatalog* definitions, const CommissionXpScale& xp_scale) {
    protocol::emit::CommissionBoardListWire list;
    list.node = board.node;
    list.guid = board_guid;
    list.time_of_last_refresh = refresh;
    list.board_record = board.definition;
    for (const auto quest : board.commissions) {
        const auto* commission = catalog.commission(quest);
        const auto preview = previews.find(quest);
        if (!commission || preview == previews.end()) continue;
        protocol::emit::QuestPreviewWire p;
        p.quest = quest;
        p.objectives = {commission->objective};
        if (commission->next) p.objectives.push_back(commission->next->objective);
        if (commission->has_steps()) {
            // The points awake and visible at the start, not the Custom: an INFERENCE (see the header; no capture holds one).
            // An InteractSteps row has none (its clues start hidden), so it shows the Custom alone: INFERRED too (plan's MEDIUM risk).
            p.objectives.clear();
            for (const auto& point : commission->steps)
                if (point.starts && !point.hidden) p.objectives.push_back(point.objective);
            if (commission->type == CommissionObjectiveType::InteractSteps) p.objectives.push_back(commission->objective);
        }
        p.reward = commission_reward_wire(*commission, catalog.types(), preview->second, commission_ticks(refresh),
                                          definitions, std::nullopt, xp_scale);
        p.node = board.node;
        p.instance = preview->second;
        p.completed_already = book && book->completed_since(quest, refresh);
        list.previews.push_back(std::move(p));
    }
    return list;
}

void keep_held_previews(const CommissionBook& book, std::map<uint64_t, CommissionGuid>& previews) {
    for (const auto& held : book.active()) {
        const auto card = previews.find(held.quest);
        if (card != previews.end() && held.preview != CommissionGuid{}) card->second = held.preview;
    }
}

}  // namespace aoc::world
