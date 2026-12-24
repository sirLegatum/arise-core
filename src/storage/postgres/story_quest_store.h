#pragma once
// A character's story quests and player variables (docs/starter-quests.md
// "Story quests"; migration 45): world/story_quest_state.h's instances, one
// row per quest -- Active with where each objective stands, or Completed or
// Failed, kept for the prerequisites of the next -- and the variables its
// quests' actions set (1400's WelcomeToVerra, the fork's PickedLionhold).
// Read once a connection's character is in the world, written at every
// change, so a quest's progress survives a relog and a restart.
//
// The objectives and the rolled reward are jsonb in the state module's own
// shape (story_objectives_json, story_reward_json); the GUIDs are FGuids as
// 32 hex digits; the times Unix seconds (world/game_clock.h; migration 233).
#include "storage/postgres/connection.h"
#include "world/game_clock.h"
#include "world/story_quest_state.h"

#include <cstdio>
#include <map>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace aoc::storage::pg {

class StoryQuestStore {
public:
    explicit StoryQuestStore(Database& database) : database_(database) {}

    struct Loaded {
        std::vector<aoc::world::StoryQuestInstance> quests;
        std::map<std::string, int64_t> variables;
    };

    Loaded load(const std::string& character_id) {
        auto session = database_.session();
        return load(session, character_id);
    }

    /// The identical parser on the caller's session, including an inventory companion transaction.
    static Loaded load(Session& session, const std::string& character_id) {
        Loaded out;
        const auto rows = session.exec(
            "select quest_id, instance_guid, preview_guid, state, started_at, completed_at, objectives::text,"
            "       reward::text, node_id"
            "  from character_story_quests where character_id = $1 order by started_at, quest_id",
            {character_id});
        for (int row = 0; row < rows.rows(); ++row) {
            aoc::world::StoryQuestInstance q;
            q.quest = rows.identifier(row, 0);
            const auto guid = [&](int column) {
                const auto words = aoc::world::commission_guid_of(rows.text(row, column));
                if (!words) throw DatabaseError("A stored story quest's GUID is not 32 hex digits");
                return *words;
            };
            q.instance = guid(1);
            q.preview = guid(2);
            const auto state = rows.unsigned_integer(row, 3);
            if (state < 1 || state > 3) throw DatabaseError("A stored story quest is Active, Completed or Failed");
            q.status = static_cast<aoc::world::StoryQuestStatus>(state);
            q.started_at = rows.real(row, 4);
            q.completed_at = rows.null(row, 5) ? 0.0 : rows.real(row, 5);
            q.node = rows.identifier(row, 8);
            try {
                const auto objectives = nlohmann::json::parse(rows.text(row, 6));
                q.objectives = aoc::world::story_objectives_from_json(objectives);
                q.locals = aoc::world::story_locals_from_json(objectives);
                q.treasure = aoc::world::story_treasure_from_json(objectives, q);
                q.reward = aoc::world::story_reward_from_json(nlohmann::json::parse(rows.text(row, 7)));
            } catch (const std::exception& ex) {
                throw DatabaseError(std::string("A stored story quest does not read: ") + ex.what());
            }
            out.quests.push_back(std::move(q));
        }
        const auto vars = session.exec(
            "select name, value from character_quest_variables where character_id = $1 order by name", {character_id});
        for (int row = 0; row < vars.rows(); ++row) out.variables[vars.text(row, 0)] = vars.integer(row, 1);
        return out;
    }

    /// The quest as it is now: its row made or replaced.
    void save(const std::string& character_id, const aoc::world::StoryQuestInstance& q) {
        auto session = database_.session();
        save(session, character_id, q);
    }
    /// The same, in the caller's open transaction: a quest paid as it completes is stored as the companion of the reward's inventory
    /// save (PostgresInventoryRepository::with_companion, story_quests.inl), so the reward is given and the quest recorded, or neither.
    static void save(Session& session, const std::string& character_id, const aoc::world::StoryQuestInstance& q) {
        if (character_id.empty() || !q.quest) throw std::invalid_argument("A story quest needs its character");
        const bool ended = q.status != aoc::world::StoryQuestStatus::Active;
        // Migration 174: quest.story_quest_save.
        session.exec(
            "select quest.story_quest_save($1::text, $2::numeric, $3::text, $4::text, $5::smallint, $6::double precision, $7::double precision,"
            " $8::jsonb, $9::jsonb, $10::numeric)",
            {character_id, std::to_string(q.quest), aoc::world::commission_guid_hex(q.instance),
             aoc::world::commission_guid_hex(q.preview), std::to_string(static_cast<int>(q.status)),
             exact(q.started_at), ended ? Parameter(exact(q.completed_at)) : Parameter{},
             aoc::world::story_objectives_json(q).dump(), aoc::world::story_reward_json(q.reward).dump(),
             std::to_string(q.node)});
    }

    void save_variable(const std::string& character_id, const std::string& name, std::optional<int64_t> value) {
        auto session = database_.session();
        // Migration 174: quest.story_variable_set, a null value clearing the variable.
        session.exec("select quest.story_variable_set($1::text, $2::text, $3::bigint)",
                     {character_id, name, value ? Parameter(std::to_string(*value)) : Parameter{}});
    }

    /// An abandoned quest, or one `!quest reset` forgets.
    void remove(const std::string& character_id, uint64_t quest) {
        auto session = database_.session();
        session.exec("select quest.story_quest_delete($1::text, $2::numeric)", {character_id, std::to_string(quest)});
    }

    /// Every quest and variable of the character (`!quest reset all`); how
    /// many quest rows there were.
    int remove_all(const std::string& character_id) {
        auto session = database_.session();
        return static_cast<int>(session.exec("select quest.story_quests_delete_all($1::text)", {character_id}).integer(0, 0));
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
