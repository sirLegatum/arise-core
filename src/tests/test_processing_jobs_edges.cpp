// The layout these edge cases run against is cited in src/tests/test_processing_jobs.cpp
// (docs/crafting-wire.md). The bit counts and values asserted below are this code's own
// output at the edges, pinned so that a change shows; they are not captured
// values, and where one disagrees with a capture the capture is right.

// Edge behaviors of a player's processing jobs: state machine transitions, queue bounds, clock edges, wire encoding, quality ceiling, and refusal paths.
#include "world/processing_jobs.h"
#include "protocol/emit/bunch_writer.h"
#include "protocol/wire/ue5_primitives.h"
#include "world/game_clock.h"
#include "world/recipe_craft.h"
#include <nlohmann/json.hpp>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <functional>
#include <iostream>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <variant>
#include <vector>

#undef NDEBUG
#include <cassert>

using namespace aoc::world;
using aoc::protocol::emit::BunchWriter;
using aoc::protocol::emit::CraftCost;
using aoc::protocol::emit::CraftStateCodec;
using aoc::protocol::emit::CraftTagSelection;
using aoc::protocol::emit::ItemStorageEventWire;
using aoc::protocol::emit::PlainItemWireState;
using aoc::protocol::emit::ProcessingJobStatus;
using aoc::protocol::emit::StationCraftItemState;
using aoc::protocol::emit::StationCraftResourceSelection;
using aoc::protocol::emit::StationCraftXpRoll;
using aoc::protocol::emit::StorageEventContainerWire;

namespace {

// Reads each field of an encoded FCraftItemState bit by bit with ue5::read_bits in exact writer order.
void verify_state_wire_encoding(const StationCraftItemState& state) {
    BunchWriter out;
    CraftStateCodec::write_state(out, state);
    const uint8_t* data = out.data();
    const size_t len = (out.bit_pos() + 7) / 8;
    size_t at = 0;

    assert((ue5::read_bits(data, len, at, 64) == state.recipe));
    assert((ue5::read_bits(data, len, at, 64) == state.sub_recipe));
    // StartTime on the client's clock (GameClock::to_client).
    assert((std::bit_cast<double>(ue5::read_bits(data, len, at, 64)) == GameClock::to_client(state.start_time)));
    assert((std::bit_cast<float>(static_cast<uint32_t>(ue5::read_bits(data, len, at, 32))) == state.duration));
    assert((static_cast<int32_t>(ue5::read_bits(data, len, at, 32)) == state.quantity));

    for (const auto* list : {&state.general, &state.flexible}) {
        const auto count = static_cast<int32_t>(ue5::read_bits(data, len, at, 32));
        assert((count == static_cast<int32_t>(list->size())));
        for (const auto& sel : *list) {
            assert((ue5::read_bits(data, len, at, 64) == sel.item));
            const auto cost_count = static_cast<int32_t>(ue5::read_bits(data, len, at, 32));
            assert((cost_count == static_cast<int32_t>(sel.costs.size())));
            for (const auto& c : sel.costs) {
                assert((static_cast<uint8_t>(ue5::read_bits(data, len, at, 8)) == c.rarity));
                assert((static_cast<int32_t>(ue5::read_bits(data, len, at, 32)) == c.count));
                assert((static_cast<uint32_t>(ue5::read_bits(data, len, at, 32)) == (c.from_warehouse ? 1u : 0u)));
            }
        }
    }

    const auto tag_count = static_cast<int32_t>(ue5::read_bits(data, len, at, 32));
    assert((tag_count == static_cast<int32_t>(state.tags.size())));
    for (const auto& tag : state.tags) {
        const auto res_count = static_cast<int32_t>(ue5::read_bits(data, len, at, 32));
        assert((res_count == static_cast<int32_t>(tag.resources.size())));
        for (const auto& sel : tag.resources) {
            assert((ue5::read_bits(data, len, at, 64) == sel.item));
            const auto cost_count = static_cast<int32_t>(ue5::read_bits(data, len, at, 32));
            assert((cost_count == static_cast<int32_t>(sel.costs.size())));
            for (const auto& c : sel.costs) {
                assert((static_cast<uint8_t>(ue5::read_bits(data, len, at, 8)) == c.rarity));
                assert((static_cast<int32_t>(ue5::read_bits(data, len, at, 32)) == c.count));
                assert((static_cast<uint32_t>(ue5::read_bits(data, len, at, 32)) == (c.from_warehouse ? 1u : 0u)));
            }
        }
        const auto str_count = static_cast<int32_t>(ue5::read_bits(data, len, at, 32));
        assert((str_count == static_cast<int32_t>(tag.tags.size())));
        for (const auto& text : tag.tags) {
            if (text.empty()) {
                assert((static_cast<int32_t>(ue5::read_bits(data, len, at, 32)) == 0));
            } else {
                const auto slen = static_cast<int32_t>(ue5::read_bits(data, len, at, 32));
                assert((slen == static_cast<int32_t>(text.size() + 1)));
                std::string read_str;
                for (size_t i = 0; i < text.size(); ++i) {
                    read_str.push_back(static_cast<char>(ue5::read_bits(data, len, at, 8)));
                }
                assert((read_str == text));
                assert((ue5::read_bits(data, len, at, 8) == 0));
            }
        }
    }

    for (const auto word : state.transaction) {
        assert((static_cast<uint32_t>(ue5::read_bits(data, len, at, 32)) == word));
    }
    for (const auto word : state.craft_id) {
        assert((static_cast<uint32_t>(ue5::read_bits(data, len, at, 32)) == word));
    }

    assert((static_cast<uint8_t>(ue5::read_bits(data, len, at, 8)) == state.status));

    const auto fuel_count = static_cast<int32_t>(ue5::read_bits(data, len, at, 32));
    assert((fuel_count == static_cast<int32_t>(state.fuel.size())));
    assert((fuel_count == 0));

    if (state.complete()) {
        const auto xp_count = static_cast<int32_t>(ue5::read_bits(data, len, at, 32));
        assert((xp_count == static_cast<int32_t>(state.xp_rolls.size())));
        for (const auto& roll : state.xp_rolls) {
            assert((ue5::read_bits(data, len, at, 64) == roll.xp_guid));
            assert((ue5::read_bits(data, len, at, 64) == roll.xp_type));
            assert((static_cast<int64_t>(ue5::read_bits(data, len, at, 64)) == roll.amount));
        }

        const auto item_count = static_cast<int32_t>(ue5::read_bits(data, len, at, 32));
        assert((item_count == static_cast<int32_t>(state.item_rolls.size())));
        assert((item_count == 0));

        assert((static_cast<int32_t>(ue5::read_bits(data, len, at, 32)) == state.node_xp));
        assert((static_cast<int32_t>(ue5::read_bits(data, len, at, 32)) == state.guild_xp));
        assert((static_cast<int32_t>(ue5::read_bits(data, len, at, 32)) == state.player_level_at_queue));
    }

    assert((static_cast<uint32_t>(ue5::read_bits(data, len, at, 32)) == state.uses_exact_items));
    assert((static_cast<uint8_t>(ue5::read_bits(data, len, at, 8)) == state.pad_b5));
    assert((at == out.bit_pos()));
}

}  // namespace

int main() {
    // ---- 1. ProcessingItemRoll and ProcessingTake defaults and equality ----------------------------------
    // Default constructor zero-initialization and quality 1 baseline
    const ProcessingItemRoll default_roll;
    assert((default_roll.item == 0ULL));
    assert((default_roll.quantity == 0u));
    assert((default_roll.quality == 1u));
    assert((default_roll.instance_id.empty()));
    assert((default_roll.created == 0ULL));

    const ProcessingTake default_take;
    assert((default_take.item == 0ULL));
    assert((default_take.quantity == 0u));
    assert((default_take.quality == 1u));

    // ProcessingItemRoll operator== distinguishes every distinct member
    const ProcessingItemRoll base_roll{0x100ULL, 5u, 2u, "abc", 123ULL};
    assert((base_roll == ProcessingItemRoll{0x100ULL, 5u, 2u, "abc", 123ULL}));
    assert((!(base_roll == ProcessingItemRoll{0x101ULL, 5u, 2u, "abc", 123ULL})));
    assert((!(base_roll == ProcessingItemRoll{0x100ULL, 6u, 2u, "abc", 123ULL})));
    assert((!(base_roll == ProcessingItemRoll{0x100ULL, 5u, 3u, "abc", 123ULL})));
    assert((!(base_roll == ProcessingItemRoll{0x100ULL, 5u, 2u, "def", 123ULL})));
    assert((!(base_roll == ProcessingItemRoll{0x100ULL, 5u, 2u, "abc", 124ULL})));

    // ProcessingTake operator== distinguishes every distinct member
    const ProcessingTake base_take{0x200ULL, 10u, 3u};
    assert((base_take == ProcessingTake{0x200ULL, 10u, 3u}));
    assert((!(base_take == ProcessingTake{0x201ULL, 10u, 3u})));
    assert((!(base_take == ProcessingTake{0x200ULL, 11u, 3u})));
    assert((!(base_take == ProcessingTake{0x200ULL, 10u, 4u})));

    // ---- 2. ProcessingJob end time, open state, and seconds left boundaries ------------------------------
    ProcessingJob job;
    job.start_time = 100.0;
    job.duration = 30.0f;
    assert((job.end_time() == 130.0));

    // open() is true for Pending, InProgress, Complete; false for Claimed, Cancelled, Reserved
    job.status = ProcessingJobStatus::Pending;
    assert((job.open() == true));
    job.status = ProcessingJobStatus::InProgress;
    assert((job.open() == true));
    job.status = ProcessingJobStatus::Complete;
    assert((job.open() == true));
    job.status = ProcessingJobStatus::Claimed;
    assert((job.open() == false));
    job.status = ProcessingJobStatus::Cancelled;
    assert((job.open() == false));
    job.status = ProcessingJobStatus::Reserved;
    assert((job.open() == false));

    // seconds_left: Pending always returns full duration regardless of clock
    job.status = ProcessingJobStatus::Pending;
    assert((job.seconds_left(50.0) == 30.0));
    assert((job.seconds_left(100.0) == 30.0));
    assert((job.seconds_left(130.0) == 30.0));
    assert((job.seconds_left(200.0) == 30.0));

    // seconds_left: Non-InProgress/Non-Pending (Complete, Claimed, Cancelled, Reserved) returns 0.0
    for (const auto st : {ProcessingJobStatus::Complete, ProcessingJobStatus::Claimed,
                          ProcessingJobStatus::Cancelled, ProcessingJobStatus::Reserved}) {
        job.status = st;
        assert((job.seconds_left(50.0) == 0.0));
        assert((job.seconds_left(100.0) == 0.0));
        assert((job.seconds_left(200.0) == 0.0));
    }

    // seconds_left: InProgress at start, intermediate, one tick before end, exactly at end, and past end
    job.status = ProcessingJobStatus::InProgress;
    assert((job.seconds_left(100.0) == 30.0));
    assert((job.seconds_left(120.0) == 10.0));
    assert((std::abs(job.seconds_left(129.999) - 0.001) < 1e-9));
    assert((job.seconds_left(130.0) == 0.0));
    assert((job.seconds_left(130.001) == 0.0));
    assert((job.seconds_left(150.0) == 0.0));

    // ---- 4. processing_station_key formatting -----------------------------------------------------------
    // Non-zero spawn record formatted as %#llx
    assert((processing_station_key("avens_end", 0x5429e91722330026ULL) == "avens_end:0x5429e91722330026"));
    // Zero spawn record: %#llx formats 0 as 0 without 0x prefix
    assert((processing_station_key("village", 0ULL) == "village:0"));
    assert((processing_station_key("forge", 0x1fULL) == "forge:0x1f"));

    // ---- 5. processing_status_name enum mappings --------------------------------------------------------
    assert((std::string(processing_status_name(ProcessingJobStatus::Reserved)) == "Reserved"));
    assert((std::string(processing_status_name(ProcessingJobStatus::Pending)) == "Pending"));
    assert((std::string(processing_status_name(ProcessingJobStatus::InProgress)) == "InProgress"));
    assert((std::string(processing_status_name(ProcessingJobStatus::Complete)) == "Complete"));
    assert((std::string(processing_status_name(ProcessingJobStatus::Claimed)) == "Claimed"));
    assert((std::string(processing_status_name(ProcessingJobStatus::Cancelled)) == "Cancelled"));
    assert((std::string(processing_status_name(static_cast<ProcessingJobStatus>(6))) == "unknown"));
    assert((std::string(processing_status_name(static_cast<ProcessingJobStatus>(255))) == "unknown"));

    // ---- 6. processing_duration scaling for Quantity 1 and large quantities -----------------------------
    CraftingStationRecipe duration_recipe;
    duration_recipe.base_duration_s = 60.0;
    // Quantity 1 with default scale 1.0
    assert((processing_duration(duration_recipe, 1u, 1.0, 1.0f) == 60.0f));
    // Large quantity: granite x138 cited in header (60 x 138 = 8280 s)
    assert((processing_duration(duration_recipe, 138u, 1.0, 1.0f) == 8280.0f));
    // Duration scaling factor
    assert((processing_duration(duration_recipe, 10u, 0.5, 1.0f) == 300.0f));
    // Zero units yields zero duration
    assert((processing_duration(duration_recipe, 0u, 1.0, 1.0f) == 0.0f));

    // ---- 7. roll_processing_items: All outputs, random outputs, distributions, and item merging ----------
    CraftingStationRecipe item_recipe;
    item_recipe.outputs.push_back(RecipeOutput{0x100ULL, "Ingot", 2u, "All"});
    item_recipe.outputs.push_back(RecipeOutput{0x201ULL, "SlagA", 1u, "PureRandom"});
    item_recipe.outputs.push_back(RecipeOutput{0x202ULL, "SlagB", 1u, "PureRandom"});
    RecipeDistribution dist;
    dist.weights = {1.0, 3.0};
    dist.entries = {{{0x100ULL, "ExtraIngot", 1u}}, {{0x300ULL, "Dust", 2u}}};
    item_recipe.distribution = dist;

    // Fixed uniform draw of 0.1 picks SlagA (0.1 * 2 < 1) and ExtraIngot (0.1 * 4 < 1)
    auto draw_01 = []() { return 0.1; };
    unsigned id_counter = 0;
    auto gen_id = [&]() { return "guid_" + std::to_string(++id_counter); };
    const auto rolls_1 = roll_processing_items(item_recipe, 2u, 3u, draw_01, gen_id, 1000ULL);

    // Ingot (0x100ULL): All outputs (2 x 2 = 4) + distribution (1 x 2 = 2) merged into one roll of 6
    assert((rolls_1.size() == 2u));
    assert((rolls_1[0].item == 0x100ULL));
    assert((rolls_1[0].quantity == 6u));
    assert((rolls_1[0].quality == 3u));
    assert((rolls_1[0].instance_id == "guid_1"));
    assert((rolls_1[0].created == 1000ULL));

    // SlagA (0x201ULL): one reward pick, scaled by the job's 2 units
    assert((rolls_1[1].item == 0x201ULL));
    assert((rolls_1[1].quantity == 2u));
    assert((rolls_1[1].instance_id == "guid_2"));

    // Draw clamping: negative value clamped to 0.0, >= 1.0 clamped to nextafter(1.0, 0.0)
    auto draw_neg = []() { return -0.5; };
    const auto rolls_neg = roll_processing_items(item_recipe, 1u, 1u, draw_neg, nullptr, 0ULL);
    assert((rolls_neg.size() == 2u));
    assert((rolls_neg[1].item == 0x201ULL)); // 0.0 picks index 0 (SlagA)

    auto draw_high = []() { return 1.5; };
    const auto rolls_high = roll_processing_items(item_recipe, 1u, 1u, draw_high, nullptr, 0ULL);
    assert((rolls_high.size() == 3u));
    assert((rolls_high[1].item == 0x202ULL)); // clamped near 1.0 picks index 1 (SlagB)
    assert((rolls_high[2].item == 0x300ULL)); // clamped near 1.0 picks distribution entry 1 (Dust)

    // Null uniform draw defaults to 0.0
    const auto rolls_null_uniform = roll_processing_items(item_recipe, 1u, 1u, nullptr, nullptr, 0ULL);
    assert((rolls_null_uniform.size() == 2u));
    assert((rolls_null_uniform[1].item == 0x201ULL));

    // Recipe with zero weights skips distribution
    CraftingStationRecipe zero_weight_recipe;
    zero_weight_recipe.outputs.push_back(RecipeOutput{0x400ULL, "Item", 1u, "All"});
    RecipeDistribution zero_dist;
    zero_dist.weights = {0.0, -1.0};
    zero_dist.entries = {{{0x401ULL, "X", 1u}}, {{0x402ULL, "Y", 1u}}};
    zero_weight_recipe.distribution = zero_dist;
    const auto zero_rolls = roll_processing_items(zero_weight_recipe, 5u, 1u, draw_01, nullptr, 0ULL);
    assert((zero_rolls.size() == 1u));
    assert((zero_rolls[0].item == 0x400ULL));
    assert((zero_rolls[0].quantity == 5u));

    // Zero item ID or zero count output is ignored
    CraftingStationRecipe empty_output_recipe;
    empty_output_recipe.outputs.push_back(RecipeOutput{0ULL, "None", 5u, "All"});
    empty_output_recipe.outputs.push_back(RecipeOutput{0x500ULL, "ZeroCount", 0u, "All"});
    const auto empty_rolls = roll_processing_items(empty_output_recipe, 1u, 1u, nullptr, nullptr, 0ULL);
    assert((empty_rolls.empty()));

    // ---- 8. roll_processing_xp: quality rarity bands, profession scaling, and adventuring activity -------
    CraftingStationRecipe xp_recipe;
    xp_recipe.profession_id = 0x1234ULL;
    RecipeXp rxp;
    rxp.profession = {50.0}; // Base 50 profession Common XP
    rxp.adventuring_formula = "Adventuring_Processing_BaseXP";
    xp_recipe.xp = rxp;

    // Quality bands (xp_rarity_of_quality): 5 -> 0, 6 -> 1, 16 -> 2, 31 -> 3, 51 -> 4, 71 -> 5
    // Profession multiplier: {1, 1.5, 2, 2.5, 3, 3.5, 4}
    // Adventuring factor: Process = 0.2, tier = 1.0, base_kill_xp = 1000.0, rarity mult = {1, 1.4, 2, 4, 8, 20}
    const struct {
        uint32_t quality;
        int64_t expected_prof;
        int64_t expected_adv;
    } kXpCases[] = {
        {1u,  50,   200},  // Rarity 0: 50 * 1, 1000 * 0.2 * 1.0 * 1
        {5u,  50,   200},  // Rarity 0 upper boundary
        {6u,  75,   280},  // Rarity 1 lower boundary: 50 * 1.5, 1000 * 0.2 * 1.0 * 1.4
        {15u, 75,   280},  // Rarity 1 upper boundary
        {16u, 100,  400},  // Rarity 2 lower boundary: 50 * 2, 1000 * 0.2 * 1.0 * 2
        {30u, 100,  400},  // Rarity 2 upper boundary
        {31u, 125,  800},  // Rarity 3 lower boundary: 50 * 2.5, 1000 * 0.2 * 1.0 * 4
        {50u, 125,  800},  // Rarity 3 upper boundary
        {51u, 150,  1600}, // Rarity 4 lower boundary: 50 * 3, 1000 * 0.2 * 1.0 * 8
        {70u, 150,  1600}, // Rarity 4 upper boundary
        {71u, 175,  4000}, // Rarity 5 lower boundary: 50 * 3.5, 1000 * 0.2 * 1.0 * 20
        {100u, 175, 4000}, // Rarity 5 above boundary
    };

    for (const auto& c : kXpCases) {
        const auto xp_rolls = roll_processing_xp(xp_recipe, 1u, c.quality, 1000.0, 1.0);
        assert((xp_rolls.size() == 2u));
        assert((xp_rolls[0].xp_guid == 0x1234ULL));
        assert((xp_rolls[0].xp_type == CraftStateCodec::kProfessionXpType));
        assert((xp_rolls[0].amount == c.expected_prof));

        assert((xp_rolls[1].xp_guid == CraftStateCodec::kAdventuringXpGuid));
        assert((xp_rolls[1].xp_type == CraftStateCodec::kAdventuringXpType));
        assert((xp_rolls[1].amount == c.expected_adv));
    }

    // Units multiplier scaling on XP rolls (Quantity 1 vs 25)
    const auto xp_rolls_qty25 = roll_processing_xp(xp_recipe, 25u, 6u, 1000.0, 1.0);
    assert((xp_rolls_qty25[0].amount == 25 * 75));
    assert((xp_rolls_qty25[1].amount == 25 * 280));

    // Adventuring formula activity factor: Crafting formula gives 0.5 factor (vs Process 0.2)
    CraftingStationRecipe craft_xp_recipe = xp_recipe;
    craft_xp_recipe.xp->adventuring_formula = "Adventuring_Crafting_BaseXP";
    const auto craft_rolls = roll_processing_xp(craft_xp_recipe, 1u, 1u, 1000.0, 1.0);
    assert((craft_rolls[1].amount == 500)); // 1000 * 0.5 * 1.0 * 1

    // Gathering formula activity factor: Gathering formula gives 0.2 factor
    CraftingStationRecipe gather_xp_recipe = xp_recipe;
    gather_xp_recipe.xp->adventuring_formula = "Adventuring_Gathering_BaseXP";
    const auto gather_rolls = roll_processing_xp(gather_xp_recipe, 1u, 1u, 1000.0, 1.0);
    assert((gather_rolls[1].amount == 200)); // 1000 * 0.2 * 1.0 * 1

    // Zero base kill XP omits adventuring roll
    const auto no_kill_xp = roll_processing_xp(xp_recipe, 1u, 1u, 0.0, 1.0);
    assert((no_kill_xp.size() == 1u));
    assert((no_kill_xp[0].xp_guid == 0x1234ULL));

    // Missing profession_id or zero profession common XP omits profession roll
    CraftingStationRecipe no_prof_recipe = xp_recipe;
    no_prof_recipe.profession_id = 0ULL;
    assert((roll_processing_xp(no_prof_recipe, 1u, 1u, 1000.0, 1.0).size() == 1u));
    no_prof_recipe.profession_id = 0x1234ULL;
    no_prof_recipe.xp->profession = {0.0};
    assert((roll_processing_xp(no_prof_recipe, 1u, 1u, 1000.0, 1.0).size() == 1u));

    // Recipe without xp block returns empty vector
    CraftingStationRecipe bare_recipe;
    assert((roll_processing_xp(bare_recipe, 1u, 1u, 1000.0, 1.0).empty()));

    // ---- 9. claim_xp_grants routing, leveling type lookup, and non-positive filtering -------------------
    const nlohmann::json recipe_catalog_doc = {
        {"recipes", nlohmann::json::array({
            {
                {"id", "0x5429e3ea2aea0000"},
                {"name", "TestRecipe"},
                {"profession_id", "0x1234"},
                {"outputs", nlohmann::json::array({{{"item", "0x100"}, {"count", 1}}})},
                {"xp", {
                    {"leveling_type", "0x5678"},
                    {"profession", nlohmann::json::array({50.0})}
                }}
            }
        })},
        {"definitions", nlohmann::json::array()}
    };
    const auto recipe_catalog = CraftingRecipes::from_json(recipe_catalog_doc);
    assert((recipe_catalog.leveling_type_of(0x1234ULL) == 0x5678ULL));
    assert((recipe_catalog.leveling_type_of(0x9999ULL) == 0ULL));

    const std::vector<StationCraftXpRoll> test_xp_rolls = {
        {CraftStateCodec::kAdventuringXpGuid, CraftStateCodec::kAdventuringXpType, 500},
        {0x1234ULL, CraftStateCodec::kProfessionXpType, 300},
        {0x9999ULL, CraftStateCodec::kProfessionXpType, 200}, // profession without known leveling type
        {0x1234ULL, CraftStateCodec::kProfessionXpType, 0},   // zero amount filtered
        {0x1234ULL, CraftStateCodec::kProfessionXpType, -50}  // negative amount filtered
    };
    const auto grants = claim_xp_grants(test_xp_rolls, recipe_catalog);
    assert((grants.size() == 3u));

    // Grant 0: Adventuring
    assert((grants[0].adventuring == true));
    assert((grants[0].profession == 0ULL));
    assert((grants[0].leveling_type == 0ULL));
    assert((grants[0].amount == 500));

    // Grant 1: Profession with known leveling type
    assert((grants[1].adventuring == false));
    assert((grants[1].profession == 0x1234ULL));
    assert((grants[1].leveling_type == 0x5678ULL));
    assert((grants[1].amount == 300));

    // Grant 2: Profession without leveling type
    assert((grants[2].adventuring == false));
    assert((grants[2].profession == 0x9999ULL));
    assert((grants[2].leveling_type == 0ULL));
    assert((grants[2].amount == 200));

    // ---- 10. processing_claim_batches reverse roll ordering and container partitioning ------------------
    const std::vector<uint32_t> batch_rolls = {10u, 20u};
    const std::vector<std::pair<std::string, uint32_t>> made_stacks = {
        {"stack_a", 10u}, // Fills roll 0
        {"stack_b", 15u}, // Fills roll 1 partial
        {"stack_c", 5u}   // Fills roll 1 remainder
    };

    auto make_event = [](const std::string& id, uint64_t container_id) {
        ItemStorageEventWire ev;
        PlainItemWireState item_state;
        item_state.instance.id = id;
        ev.item = item_state;
        if (container_id != 0ULL) {
            StorageEventContainerWire tgt;
            tgt.storage.ObjectId = container_id;
            ev.targets.push_back(tgt);
        }
        return ev;
    };

    std::vector<ItemStorageEventWire> events = {
        make_event("stack_a", 100ULL),
        make_event("stack_b", 100ULL),
        make_event("stack_c", 200ULL),
        make_event("stack_unknown", 100ULL), // Unknown instance ID skipped
        ItemStorageEventWire{}               // Event with !item skipped
    };

    const auto batches = processing_claim_batches(events, made_stacks, batch_rolls);
    // Reverse order: Roll 1 batches first (container 100 then container 200), then Roll 0 batch (container 100)
    assert((batches.size() == 3u));
    assert((batches[0].size() == 1u));
    assert((batches[0][0].item->instance.id == "stack_b"));
    assert((batches[0][0].targets[0].storage.ObjectId == 100ULL));

    assert((batches[1].size() == 1u));
    assert((batches[1][0].item->instance.id == "stack_c"));
    assert((batches[1][0].targets[0].storage.ObjectId == 200ULL));

    assert((batches[2].size() == 1u));
    assert((batches[2][0].item->instance.id == "stack_a"));
    assert((batches[2][0].targets[0].storage.ObjectId == 100ULL));

    // Empty rolls or events yields empty batches
    assert((processing_claim_batches({}, made_stacks, batch_rolls).empty()));

    // ---- 11. ProcessingQueue admits: queue bounds at each side -------------------------------------------
    ProcessingQueue pqueue;
    // Empty station: admits allowed
    assert((!pqueue.admits("stationA", 1u).has_value()));

    // One InProgress job enqueued: running is not counted, 0 pending < 1 allowed
    ProcessingJob qj1;
    qj1.craft_id = "job1";
    qj1.station = "stationA";
    qj1.duration = 10.0f;
    pqueue.enqueue(qj1, 100.0);
    assert((pqueue.count("stationA", ProcessingJobStatus::InProgress) == 1u));
    assert((pqueue.count("stationA", ProcessingJobStatus::Pending) == 0u));
    assert((!pqueue.admits("stationA", 1u).has_value()));

    // Second job enqueued: becomes Pending
    ProcessingJob qj2;
    qj2.craft_id = "job2";
    qj2.station = "stationA";
    qj2.duration = 5.0f;
    pqueue.enqueue(qj2, 100.001);
    assert((pqueue.count("stationA", ProcessingJobStatus::InProgress) == 1u));
    assert((pqueue.count("stationA", ProcessingJobStatus::Pending) == 1u));

    // Boundary: running && pending (1) >= queue_size (1) -> refused
    const auto full_refusal_1 = pqueue.admits("stationA", 1u);
    assert((full_refusal_1.has_value()));
    assert((full_refusal_1->callout == "This station's queue is full."));
    assert((full_refusal_1->why == "one job runs and 1 wait at stationA, the station's queue_size is 1"));

    // Boundary: running && pending (1) < queue_size (2) -> allowed
    assert((!pqueue.admits("stationA", 2u).has_value()));

    // Third job enqueued: pending becomes 2
    ProcessingJob qj3;
    qj3.craft_id = "job3";
    qj3.station = "stationA";
    qj3.duration = 5.0f;
    pqueue.enqueue(qj3, 101.0);
    assert((pqueue.count("stationA", ProcessingJobStatus::Pending) == 2u));
    const auto full_refusal_2 = pqueue.admits("stationA", 2u);
    assert((full_refusal_2.has_value()));
    assert((full_refusal_2->why == "one job runs and 2 wait at stationA, the station's queue_size is 2"));

    // Station with 0 running jobs admits even if pending >= queue_size
    ProcessingQueue idle_queue;
    ProcessingJob idle_pending;
    idle_pending.craft_id = "idle1";
    idle_pending.station = "stationIdle";
    idle_pending.status = ProcessingJobStatus::Pending;
    idle_queue.restore(std::vector<ProcessingJob>{idle_pending});
    assert((idle_queue.count("stationIdle", ProcessingJobStatus::InProgress) == 0u));
    assert((idle_queue.count("stationIdle", ProcessingJobStatus::Pending) == 1u));
    assert((!idle_queue.admits("stationIdle", 1u).has_value()));

    // ---- 12. ProcessingQueue enqueue: whole-second vs fractional queue moments ---------------------------
    ProcessingQueue time_queue;
    ProcessingJob tj1;
    tj1.craft_id = "tj1";
    tj1.station = "stationT";
    tj1.duration = 10.0f;
    // Exactly at whole second 100.0: start_time = ceil(100.0) = 100.0
    const auto& enqueued_1 = time_queue.enqueue(tj1, 100.0);
    assert((enqueued_1.start_time == 100.0));
    assert((enqueued_1.status == ProcessingJobStatus::InProgress));

    ProcessingJob tj2;
    tj2.craft_id = "tj2";
    tj2.station = "stationT";
    tj2.duration = 10.0f;
    // A hair after whole second 100.001: start_time = ceil(100.001) = 101.0
    const auto& enqueued_2 = time_queue.enqueue(tj2, 100.001);
    assert((enqueued_2.start_time == 101.0));
    assert((enqueued_2.status == ProcessingJobStatus::Pending));

    ProcessingJob tj3;
    tj3.craft_id = "tj3";
    tj3.station = "stationT2";
    tj3.duration = 10.0f;
    // Fraction 99.9: ceil(99.9) = 100.0
    const auto& enqueued_3 = time_queue.enqueue(tj3, 99.9);
    assert((enqueued_3.start_time == 100.0));
    assert((enqueued_3.status == ProcessingJobStatus::InProgress));

    // ---- 13. ProcessingQueue advance: tick boundaries and cascading transitions --------------------------
    ProcessingQueue adv_queue;
    ProcessingJob aj1;
    aj1.craft_id = "aj1";
    aj1.station = "stationAdv";
    aj1.duration = 10.0f;
    adv_queue.enqueue(aj1, 100.0); // start = 100.0, end = 110.0

    ProcessingJob aj2;
    aj2.craft_id = "aj2";
    aj2.station = "stationAdv";
    aj2.duration = 5.0f;
    adv_queue.enqueue(aj2, 100.0); // Pending behind aj1

    ProcessingJob aj3;
    aj3.craft_id = "aj3";
    aj3.station = "stationAdv";
    aj3.duration = 5.0f;
    adv_queue.enqueue(aj3, 100.0); // Pending behind aj2

    // One tick before job1's end: no advancement
    auto t_before = adv_queue.advance(109.999);
    assert((t_before.empty()));
    assert((adv_queue.find("aj1")->status == ProcessingJobStatus::InProgress));

    // Exactly at job1's end (110.0): job1 completes, job2 promoted to InProgress with start_time = 110.0
    auto t_end = adv_queue.advance(110.0);
    assert((t_end.size() == 2u));
    assert((t_end[0].craft_id == "aj1"));
    assert((t_end[0].from == ProcessingJobStatus::InProgress && t_end[0].to == ProcessingJobStatus::Complete));
    assert((t_end[1].craft_id == "aj2"));
    assert((t_end[1].from == ProcessingJobStatus::Pending && t_end[1].to == ProcessingJobStatus::InProgress));
    assert((adv_queue.find("aj1")->status == ProcessingJobStatus::Complete));
    assert((adv_queue.find("aj2")->status == ProcessingJobStatus::InProgress));
    assert((adv_queue.find("aj2")->start_time == 110.0));
    assert((adv_queue.find("aj2")->end_time() == 115.0));

    // Cascading advancement: advance to 125.0 finishes job2 (115.0), promotes job3 to InProgress at 115.0,
    // and finishes job3 (120.0) in the same call
    auto t_cascade = adv_queue.advance(125.0);
    assert((t_cascade.size() == 3u));
    assert((t_cascade[0].craft_id == "aj2" && t_cascade[0].to == ProcessingJobStatus::Complete));
    assert((t_cascade[1].craft_id == "aj3" && t_cascade[1].to == ProcessingJobStatus::InProgress));
    assert((t_cascade[2].craft_id == "aj3" && t_cascade[2].to == ProcessingJobStatus::Complete));
    assert((adv_queue.find("aj3")->status == ProcessingJobStatus::Complete));

    // Second loop of advance: station with no running job and waiting pending starts at ceil(now)
    ProcessingQueue idle_adv_queue;
    ProcessingJob idle_job;
    idle_job.craft_id = "idle_job";
    idle_job.station = "stationIdleAdv";
    idle_job.status = ProcessingJobStatus::Pending;
    idle_job.duration = 10.0f;
    idle_adv_queue.restore(std::vector<ProcessingJob>{idle_job});
    auto t_idle = idle_adv_queue.advance(150.3);
    assert((t_idle.size() == 1u));
    assert((t_idle[0].craft_id == "idle_job"));
    assert((t_idle[0].from == ProcessingJobStatus::Pending && t_idle[0].to == ProcessingJobStatus::InProgress));
    assert((idle_adv_queue.find("idle_job")->status == ProcessingJobStatus::InProgress));
    assert((idle_adv_queue.find("idle_job")->start_time == 151.0)); // ceil(150.3)

    // ---- 14. ProcessingQueue claimable and claim: refusal on incomplete, wrong station/txn, and claim twice
    ProcessingQueue claim_queue;
    ProcessingJob cj_done;
    cj_done.craft_id = "cj_done";
    cj_done.transaction = "txn_done";
    cj_done.station = "stationClaim";
    cj_done.duration = 10.0f;
    cj_done.item_rolls.push_back(ProcessingItemRoll{0x777ULL, 5u, 1u, "roll_guid", 0ULL});
    claim_queue.enqueue(cj_done, 100.0);
    claim_queue.advance(110.0);
    assert((claim_queue.find("cj_done")->status == ProcessingJobStatus::Complete));

    ProcessingJob cj_run;
    cj_run.craft_id = "cj_run";
    cj_run.transaction = "txn_run";
    cj_run.station = "stationClaim";
    cj_run.duration = 10.0f;
    claim_queue.enqueue(cj_run, 110.0);
    assert((claim_queue.find("cj_run")->status == ProcessingJobStatus::InProgress));

    ProcessingJob cj_pend;
    cj_pend.craft_id = "cj_pend";
    cj_pend.transaction = "txn_pend";
    cj_pend.station = "stationClaim";
    cj_pend.duration = 10.0f;
    claim_queue.enqueue(cj_pend, 110.0);
    assert((claim_queue.find("cj_pend")->status == ProcessingJobStatus::Pending));

    // Refusal: job not queued
    const auto ref_unknown = claim_queue.claimable("nonexistent", "txn_done", "stationClaim");
    assert((ref_unknown.has_value()));
    assert((ref_unknown->callout == "That job is not yours to claim."));
    assert((ref_unknown->why == "no job nonexistent is queued"));

    // Refusal: wrong transaction
    const auto ref_txn = claim_queue.claimable("cj_done", "wrong_txn", "stationClaim");
    assert((ref_txn.has_value()));
    assert((ref_txn->callout == "That job is not yours to claim."));
    assert((ref_txn->why.find("the 842 names wrong_txn") != std::string::npos));

    // Refusal: wrong station
    const auto ref_station = claim_queue.claimable("cj_done", "txn_done", "otherStation");
    assert((ref_station.has_value()));
    assert((ref_station->callout == "That job was queued at another station."));
    assert((ref_station->why.find("the 842 names otherStation") != std::string::npos));

    // Refusal: InProgress job is not Complete
    const auto ref_run = claim_queue.claimable("cj_run", "txn_run", "stationClaim");
    assert((ref_run.has_value()));
    assert((ref_run->callout == "That job is not done yet."));
    assert((ref_run->why == "job cj_run is InProgress"));

    // Refusal: Pending job is not Complete
    const auto ref_pend = claim_queue.claimable("cj_pend", "txn_pend", "stationClaim");
    assert((ref_pend.has_value()));
    assert((ref_pend->callout == "That job is not done yet."));
    assert((ref_pend->why == "job cj_pend is Pending"));

    // Successful claim of Complete job removes it from the queue and returns it
    assert((!claim_queue.claimable("cj_done", "txn_done", "stationClaim").has_value()));
    const auto claimed_res = claim_queue.claim("cj_done", "txn_done", "stationClaim");
    assert((std::holds_alternative<ProcessingJob>(claimed_res)));
    assert((std::get<ProcessingJob>(claimed_res).craft_id == "cj_done"));
    assert((std::get<ProcessingJob>(claimed_res).item_rolls.size() == 1u));
    assert((claim_queue.find("cj_done") == nullptr));

    // Claim twice: second claim fails with refusal because job is already gone
    const auto claim_twice = claim_queue.claim("cj_done", "txn_done", "stationClaim");
    assert((std::holds_alternative<ProcessingRefusal>(claim_twice)));
    assert((std::get<ProcessingRefusal>(claim_twice).callout == "That job is not yours to claim."));
    assert((std::get<ProcessingRefusal>(claim_twice).why == "no job cj_done is queued"));

    // ---- 15. ProcessingQueue cancellable and cancel across statuses -------------------------------------
    ProcessingQueue cancel_queue;
    ProcessingJob can_done;
    can_done.craft_id = "can_done";
    can_done.station = "stationCancel";
    can_done.duration = 10.0f;
    cancel_queue.enqueue(can_done, 100.0);
    cancel_queue.advance(110.0);
    assert((cancel_queue.find("can_done")->status == ProcessingJobStatus::Complete));

    ProcessingJob can_run;
    can_run.craft_id = "can_run";
    can_run.station = "stationCancel";
    can_run.duration = 10.0f;
    cancel_queue.enqueue(can_run, 110.0);
    assert((cancel_queue.find("can_run")->status == ProcessingJobStatus::InProgress));

    ProcessingJob can_pend;
    can_pend.craft_id = "can_pend";
    can_pend.station = "stationCancel";
    can_pend.duration = 10.0f;
    cancel_queue.enqueue(can_pend, 110.0);
    assert((cancel_queue.find("can_pend")->status == ProcessingJobStatus::Pending));

    // Cancel at Complete: refused with callout to claim instead
    const auto can_ref_done = cancel_queue.cancellable("can_done", "", "stationCancel");
    assert((can_ref_done.has_value()));
    assert((can_ref_done->callout == "That job is done: claim it instead."));
    assert((can_ref_done->why == "job can_done is Complete"));

    // Cancel at unknown or wrong station
    assert((cancel_queue.cancellable("nonexistent", "", "stationCancel").has_value()));
    assert((cancel_queue.cancellable("can_run", "", "wrongStation").has_value()));

    // Cancel at InProgress: allowed, removes job, promotes next pending starting at ceil(now)
    std::vector<ProcessingQueue::Transition> promoted;
    const auto can_res_run = cancel_queue.cancel("can_run", "", "stationCancel", 114.2, &promoted);
    assert((std::holds_alternative<ProcessingJob>(can_res_run)));
    assert((std::get<ProcessingJob>(can_res_run).craft_id == "can_run"));
    assert((cancel_queue.find("can_run") == nullptr));
    assert((promoted.size() == 1u));
    assert((promoted[0].craft_id == "can_pend"));
    assert((promoted[0].from == ProcessingJobStatus::Pending && promoted[0].to == ProcessingJobStatus::InProgress));
    assert((cancel_queue.find("can_pend")->status == ProcessingJobStatus::InProgress));
    assert((cancel_queue.find("can_pend")->start_time == 115.0)); // ceil(114.2)

    // Cancel at Pending: allowed, removes job, running job remains running untouched with no promotion
    ProcessingJob can_pend2;
    can_pend2.craft_id = "can_pend2";
    can_pend2.station = "stationCancel";
    can_pend2.duration = 10.0f;
    cancel_queue.enqueue(can_pend2, 115.0);
    assert((cancel_queue.find("can_pend2")->status == ProcessingJobStatus::Pending));

    promoted.clear();
    const auto can_res_pend = cancel_queue.cancel("can_pend2", "", "stationCancel", 116.0, &promoted);
    assert((std::holds_alternative<ProcessingJob>(can_res_pend)));
    assert((std::get<ProcessingJob>(can_res_pend).craft_id == "can_pend2"));
    assert((cancel_queue.find("can_pend2") == nullptr));
    assert((promoted.empty()));
    assert((cancel_queue.find("can_pend")->status == ProcessingJobStatus::InProgress));

    // Cancel with nullptr promoted pointer
    ProcessingJob can_pend3;
    can_pend3.craft_id = "can_pend3";
    can_pend3.station = "stationCancel";
    can_pend3.duration = 10.0f;
    cancel_queue.enqueue(can_pend3, 116.0);
    const auto can_null_promoted = cancel_queue.cancel("can_pend", "", "stationCancel", 117.0, nullptr);
    assert((std::holds_alternative<ProcessingJob>(can_null_promoted)));
    assert((cancel_queue.find("can_pend3")->status == ProcessingJobStatus::InProgress));

    // ---- 16. ProcessingQueue cancelled_job, finish_all, remove, and at -----------------------------------
    ProcessingQueue misc_queue;
    ProcessingJob mj1;
    mj1.craft_id = "mj1_id";
    mj1.transaction = "mj1_txn";
    mj1.station = "stationMisc";
    mj1.duration = 20.0f;
    misc_queue.enqueue(mj1, 100.0);

    ProcessingJob mj2;
    mj2.craft_id = "mj2_id";
    mj2.transaction = "mj2_txn";
    mj2.station = "stationMisc";
    mj2.duration = 30.0f;
    misc_queue.enqueue(mj2, 100.0);

    // cancelled_job lookup: by craft_id, by transaction, by transaction fallback when craft_id absent
    assert((misc_queue.cancelled_job("mj1_id", "") != nullptr));
    assert((misc_queue.cancelled_job("", "mj1_txn") != nullptr));
    assert((misc_queue.cancelled_job("wrong_id", "mj1_txn") != nullptr));
    assert((misc_queue.cancelled_job("wrong_id", "wrong_txn") == nullptr));
    assert((misc_queue.cancelled_job("", "") == nullptr));

    // find and find_transaction
    assert((misc_queue.find("mj1_id") != nullptr));
    assert((misc_queue.find("absent") == nullptr));
    assert((misc_queue.find_transaction("mj2_txn") != nullptr));
    assert((misc_queue.find_transaction("absent") == nullptr));

    // finish_all: InProgress and Pending made Complete now, start_time moved back so it ends now
    const auto fa_transitions = misc_queue.finish_all(250.0);
    assert((fa_transitions.size() == 2u));
    assert((misc_queue.find("mj1_id")->status == ProcessingJobStatus::Complete));
    assert((misc_queue.find("mj1_id")->start_time == 230.0)); // 250 - 20
    assert((misc_queue.find("mj1_id")->end_time() == 250.0));
    assert((misc_queue.find("mj2_id")->status == ProcessingJobStatus::Complete));
    assert((misc_queue.find("mj2_id")->start_time == 220.0)); // 250 - 30
    assert((misc_queue.find("mj2_id")->end_time() == 250.0));

    // remove(): removes job regardless of status
    const auto rem_job = misc_queue.remove("mj1_id");
    assert((rem_job.has_value()));
    assert((rem_job->craft_id == "mj1_id"));
    assert((misc_queue.find("mj1_id") == nullptr));
    assert((!misc_queue.remove("mj1_id").has_value()));

    // at(): filters only open jobs at the requested station
    assert((misc_queue.at("stationMisc").size() == 1u));
    assert((misc_queue.at("stationMisc")[0]->craft_id == "mj2_id"));
    assert((misc_queue.at("otherStation").empty()));

    // restore and clear
    misc_queue.restore(std::vector<ProcessingJob>{mj1, mj2});
    assert((misc_queue.jobs().size() == 2u));
    assert((!misc_queue.empty()));
    misc_queue.clear();
    assert((misc_queue.empty()));
    assert((misc_queue.jobs().empty()));

    // ---- 17. JSON serialization round trips and throw paths ---------------------------------------------
    ProcessingJob json_job;
    json_job.general.push_back(StationCraftResourceSelection{0x10ULL, {{0u, 5, false}}});
    json_job.flexible.push_back(StationCraftResourceSelection{0x20ULL, {{1u, 2, true}}});
    CraftTagSelection tag_sel;
    tag_sel.resources.push_back(StationCraftResourceSelection{0x30ULL, {{2u, 1, false}}});
    tag_sel.tags = {"tagA", "tagB"};
    json_job.tags.push_back(tag_sel);
    json_job.taken.push_back(ProcessingTake{0x40ULL, 3u, 2u});
    json_job.uses_exact_items = false;

    // Selections JSON round trip
    const auto sel_json = processing_selections_json(json_job);
    ProcessingJob read_sel_job;
    read_processing_selections(read_sel_job, sel_json);
    assert((read_sel_job.general == json_job.general));
    assert((read_sel_job.flexible == json_job.flexible));
    assert((read_sel_job.tags == json_job.tags));
    assert((read_sel_job.taken == json_job.taken));
    assert((read_sel_job.uses_exact_items == json_job.uses_exact_items));

    // Item rolls JSON round trip
    json_job.item_rolls.push_back(ProcessingItemRoll{0x50ULL, 12u, 3u, "guid_hex", 123456ULL});
    const auto rolls_json = processing_item_rolls_json(json_job);
    ProcessingJob read_rolls_job;
    read_processing_item_rolls(read_rolls_job, rolls_json);
    assert((read_rolls_job.item_rolls == json_job.item_rolls));

    // Item roll throw when item is 0
    bool threw_zero_item = false;
    try {
        ProcessingJob bad_item_job;
        const nlohmann::json bad_doc = nlohmann::json::array({{{"item", "0"}, {"quantity", 5}}});
        read_processing_item_rolls(bad_item_job, bad_doc);
    } catch (const std::invalid_argument& e) {
        threw_zero_item = (std::string(e.what()) == "An item roll names an item and a count");
    }
    assert(threw_zero_item);

    // Item roll throw when quantity is 0
    bool threw_zero_qty = false;
    try {
        ProcessingJob bad_qty_job;
        const nlohmann::json bad_doc = nlohmann::json::array({{{"item", "0x50"}, {"quantity", 0}}});
        read_processing_item_rolls(bad_qty_job, bad_doc);
    } catch (const std::invalid_argument& e) {
        threw_zero_qty = (std::string(e.what()) == "An item roll names an item and a count");
    }
    assert(threw_zero_qty);

    // Value just inside limit (item 1, quantity 1) does not throw
    ProcessingJob edge_roll_job;
    const nlohmann::json edge_doc = nlohmann::json::array({{{"item", "0x1"}, {"quantity", 1}}});
    read_processing_item_rolls(edge_roll_job, edge_doc);
    assert((edge_roll_job.item_rolls.size() == 1u));
    assert((edge_roll_job.item_rolls[0].item == 1ULL));
    assert((edge_roll_job.item_rolls[0].quantity == 1u));

    // XP rolls JSON round trip
    json_job.xp_rolls.push_back(StationCraftXpRoll{0x1000ULL, 0x2000ULL, 750});
    const auto xp_json = processing_xp_rolls_json(json_job);
    ProcessingJob read_xp_job;
    read_processing_xp_rolls(read_xp_job, xp_json);
    assert((read_xp_job.xp_rolls == json_job.xp_rolls));

    // ---- 18. craft_base_quality whole-number vs fractional mean ceiling ----------------------------------
    // Empty lines yields minimum quality 1
    assert((craft_base_quality(std::vector<std::vector<std::pair<uint32_t, uint32_t>>>{}) == 1u));

    // Line with count == 0 is skipped in mean calculation
    assert((craft_base_quality(std::vector<std::vector<std::pair<uint32_t, uint32_t>>>{{{5u, 0u}}}) == 1u));

    // Mean is an exact whole number: ceil(5.0 - 1e-9) = 5
    const std::vector<std::vector<std::pair<uint32_t, uint32_t>>> whole_lines = {{{4u, 1u}}, {{6u, 1u}}};
    assert((craft_base_quality(whole_lines) == 5u));

    // Single item quality 1: ceil(1.0 - 1e-9) = 1
    assert((craft_base_quality(std::vector<std::vector<std::pair<uint32_t, uint32_t>>>{{{1u, 1u}}}) == 1u));

    // Weighted line whole number: (2 * 9 + 12 * 1) / 10 = 30 / 10 = 3.0 -> ceil = 3
    const std::vector<std::vector<std::pair<uint32_t, uint32_t>>> weighted_whole = {{{2u, 9u}, {12u, 1u}}};
    assert((craft_base_quality(weighted_whole) == 3u));

    // Fractional mean: (4 + 5) / 2 = 4.5 -> ceil(4.5 - 1e-9) = 5
    const std::vector<std::vector<std::pair<uint32_t, uint32_t>>> frac_lines_1 = {{{4u, 1u}}, {{5u, 1u}}};
    assert((craft_base_quality(frac_lines_1) == 5u));

    // Fractional mean: (2 + 3) / 2 = 2.5 -> ceil(2.5 - 1e-9) = 3
    const std::vector<std::vector<std::pair<uint32_t, uint32_t>>> frac_lines_2 = {{{2u, 1u}}, {{3u, 1u}}};
    assert((craft_base_quality(frac_lines_2) == 3u));

    // Weighted fractional mean: (2 * 8 + 12 * 1) / 9 = 28 / 9 = 3.111 -> ceil = 4
    const std::vector<std::vector<std::pair<uint32_t, uint32_t>>> weighted_frac = {{{2u, 8u}, {12u, 1u}}};
    assert((craft_base_quality(weighted_frac) == 4u));

    // ---- 19. craft_item_state mapping and wire encoding bit-by-bit reading with ue5::read_bits -----------
    ProcessingJob wire_job;
    wire_job.recipe = 0x5429e3ea2aea0000ULL;
    wire_job.start_time = 15000.0;
    wire_job.duration = 600.0f;
    wire_job.quantity = 10u;
    wire_job.general.push_back(StationCraftResourceSelection{0x111ULL, {{1u, 5, false}}});
    wire_job.flexible.push_back(StationCraftResourceSelection{0x222ULL, {{0u, 2, true}}});
    CraftTagSelection wire_tag;
    wire_tag.resources.push_back(StationCraftResourceSelection{0x333ULL, {{0u, 10, false}}});
    wire_tag.tags = {"Item.Resource.Raw.Wood"};
    wire_job.tags.push_back(wire_tag);
    wire_job.transaction = "00000001000000020000000300000004";
    wire_job.craft_id = "00000005000000060000000700000008";
    wire_job.status = ProcessingJobStatus::Complete;
    wire_job.xp_rolls = {{0x444ULL, CraftStateCodec::kProfessionXpType, 750}};
    wire_job.node_xp = 100;
    wire_job.guild_xp = 50;
    wire_job.player_level = 15;
    wire_job.uses_exact_items = true;

    // Complete state carries xp rolls and metadata
    const auto state_complete = craft_item_state(wire_job);
    assert((state_complete.complete() == true));
    assert((state_complete.status == static_cast<uint8_t>(ProcessingJobStatus::Complete)));
    assert((state_complete.xp_rolls.size() == 1u));
    assert((state_complete.node_xp == 100));
    assert((state_complete.guild_xp == 50));
    assert((state_complete.player_level_at_queue == 15));
    assert((state_complete.uses_exact_items == 1u));
    assert((state_complete.transaction == (std::array<uint32_t, 4>{1u, 2u, 3u, 4u})));
    assert((state_complete.craft_id == (std::array<uint32_t, 4>{5u, 6u, 7u, 8u})));

    // Wire verification: decode Complete state bit by bit
    verify_state_wire_encoding(state_complete);

    // InProgress state omits rolls
    wire_job.status = ProcessingJobStatus::InProgress;
    const auto state_inprogress = craft_item_state(wire_job);
    assert((state_inprogress.complete() == false));
    assert((state_inprogress.xp_rolls.empty()));
    assert((state_inprogress.item_rolls.empty()));
    assert((state_inprogress.node_xp == 0));
    assert((state_inprogress.guild_xp == 0));
    assert((state_inprogress.player_level_at_queue == 0));
    verify_state_wire_encoding(state_inprogress);

    // Overriding 'as': Complete job overridden to Claimed drops rolls
    wire_job.status = ProcessingJobStatus::Complete;
    const auto state_as_claimed = craft_item_state(wire_job, ProcessingJobStatus::Claimed);
    assert((state_as_claimed.status == static_cast<uint8_t>(ProcessingJobStatus::Claimed)));
    assert((state_as_claimed.complete() == false));
    assert((state_as_claimed.xp_rolls.empty()));
    assert((state_as_claimed.item_rolls.empty()));
    verify_state_wire_encoding(state_as_claimed);

    // Overriding 'as': InProgress job overridden to Complete includes rolls
    wire_job.status = ProcessingJobStatus::InProgress;
    const auto state_as_complete = craft_item_state(wire_job, ProcessingJobStatus::Complete);
    assert((state_as_complete.status == static_cast<uint8_t>(ProcessingJobStatus::Complete)));
    assert((state_as_complete.complete() == true));
    assert((state_as_complete.xp_rolls.size() == 1u));
    verify_state_wire_encoding(state_as_complete);

    // uses_exact_items boolean mapping to 1 vs 0
    wire_job.uses_exact_items = false;
    assert((craft_item_state(wire_job).uses_exact_items == 0u));
    wire_job.uses_exact_items = true;
    assert((craft_item_state(wire_job).uses_exact_items == 1u));

    // Full round trip through CraftStateCodec::read_state with item rolls
    ProcessingJob codec_roundtrip_job;
    codec_roundtrip_job.recipe = 0x5429ULL;
    codec_roundtrip_job.quantity = 2u;
    codec_roundtrip_job.status = ProcessingJobStatus::Complete;
    codec_roundtrip_job.transaction = "00000001000000020000000300000004";
    codec_roundtrip_job.craft_id = "00000005000000060000000700000008";
    codec_roundtrip_job.item_rolls.push_back(ProcessingItemRoll{0x555ULL, 2u, 3u, "000000090000000a0000000b0000000c", 999ULL});
    const auto codec_state = craft_item_state(codec_roundtrip_job);
    BunchWriter codec_out;
    CraftStateCodec::write_state(codec_out, codec_state);
    aoc::protocol::emit::craft_wire::Reader reader{codec_out.data(), (codec_out.bit_pos() + 7) / 8, 0, codec_out.bit_pos()};
    const auto codec_back = CraftStateCodec::read_state(reader);
    assert((codec_back.has_value()));
    assert((reader.pos == codec_out.bit_pos()));
    assert((codec_back->item_rolls.size() == 1u));
    assert((codec_back->item_rolls[0].instance.variant.item_id == 0x555ULL));
    assert((codec_back->item_rolls[0].quantity == 2u));
    assert((codec_back->item_rolls[0].quality == 3u));

    std::cout << "test_processing_jobs_edges: ok\n";
    return 0;
}
