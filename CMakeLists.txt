cmake_minimum_required(VERSION 3.22)
project(AshesOfCreation VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)

# A warning that would have caught a live crash. Adding a statement under an
# unbraced `if` puts it outside the condition while it reads as inside, and
# that is exactly how `cs.facing_deg = position_moves.back().yaw_deg` came to
# run on an empty vector for every packet that carried no movement -- which is
# every packet of a login. The compiler can see it; it simply was not asked.
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    add_compile_options(-Wmisleading-indentation -Wdangling-else)
endif()
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

set_property(GLOBAL PROPERTY USE_FOLDERS ON)

# ── Sanitizers ──────────────────────────────────────────────────────────────
# AddressSanitizer and UndefinedBehaviorSanitizer on every target of this tree, compile and link, for the
# linux:sanitize CI job (.gitlab-ci.yml), which builds and runs the light wire reader and codec tests
# (`aoc_sanitize_tests`, at the end of this file). A plain build of those tests only shows that no reader throws
# and that what one returns looks right; this one also that none reads past its buffer or computes anything
# undefined (#1416). -fno-sanitize-recover makes undefined behaviour abort the test instead of printing a line in a
# green run. GCC and Clang only; vcpkg's libraries are not instrumented.
option(AOC_SANITIZE "Build every target with -fsanitize=address,undefined (GCC/Clang)" OFF)
if(AOC_SANITIZE)
    if(NOT CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        message(FATAL_ERROR "AOC_SANITIZE needs GCC or Clang, not ${CMAKE_CXX_COMPILER_ID}")
    endif()
    set(_aoc_sanitize_flags -fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=undefined)
    add_compile_options(${_aoc_sanitize_flags})
    add_link_options(${_aoc_sanitize_flags})
    message(STATUS "AOC_SANITIZE: ${_aoc_sanitize_flags}")
endif()

# ── Testing ─────────────────────────────────────────────────────────────────
# Enable CTest so every test_* executable can be registered with add_test()
# and driven by `ctest` (and by scripts/build.ps1 -Test).
enable_testing()

# ── Output directory ────────────────────────────────────────────────────────
set(AOC_DIST_ROOT "${CMAKE_SOURCE_DIR}/dist" CACHE PATH
    "Canonical output root: binaries land in <AOC_DIST_ROOT>/<config>/")
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY_DEBUG          "${AOC_DIST_ROOT}/Debug")
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY_RELEASE        "${AOC_DIST_ROOT}/Release")
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY_RELWITHDEBINFO "${AOC_DIST_ROOT}/RelWithDebInfo")
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY_MINSIZEREL     "${AOC_DIST_ROOT}/MinSizeRel")
message(STATUS "AshesOfCreation dist/ root: ${AOC_DIST_ROOT}")

# ── Dependencies ────────────────────────────────────────────────────────────
find_package(Protobuf CONFIG REQUIRED)
find_package(gRPC CONFIG REQUIRED)
find_package(OpenSSL REQUIRED)
find_package(spdlog CONFIG REQUIRED)
find_package(nlohmann_json CONFIG REQUIRED)
find_package(CLI11 CONFIG REQUIRED)
# Character data lives in Postgres (docs/persistence.md). libpq is the C
# client; the server wraps it in src/storage/postgres and never uses it raw.
find_package(PostgreSQL REQUIRED)
# Recast builds the navmesh offline (tools/navbuild) and Detour walks it in the server (src/world/nav_mesh):
# the client ships no navmesh, so creatures and pets path over one we build from its collision shapes
# (docs/navmesh.md).
find_package(recastnavigation CONFIG REQUIRED)

find_program(GRPC_CPP_PLUGIN grpc_cpp_plugin)
if(NOT GRPC_CPP_PLUGIN)
    message(FATAL_ERROR "grpc_cpp_plugin not found (install via vcpkg grpc)")
endif()
find_program(PROTOC protoc)
if(NOT PROTOC)
    message(FATAL_ERROR "protoc not found (install via vcpkg protobuf)")
endif()

# ── Proto codegen ───────────────────────────────────────────────────────────
set(PROTO_DIR "${CMAKE_CURRENT_SOURCE_DIR}/proto")
set(PROTO_GEN_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated")
file(MAKE_DIRECTORY ${PROTO_GEN_DIR})

set(PROTO_FILES
    ${PROTO_DIR}/ics_common.proto
    ${PROTO_DIR}/ics_auth.proto
    ${PROTO_DIR}/ics_launcher.proto
    ${PROTO_DIR}/ics_patcher.proto
    ${PROTO_DIR}/ics_patcher_v2.proto
    ${PROTO_DIR}/ics_tether.proto
    ${PROTO_DIR}/ics_xclient.proto
    ${PROTO_DIR}/arise_tunnel.proto
)

set(PROTO_GENERATED_SRCS "")
set(PROTO_GENERATED_HDRS "")

foreach(PROTO_FILE ${PROTO_FILES})
    get_filename_component(PROTO_NAME ${PROTO_FILE} NAME_WE)
    set(PB_CC   "${PROTO_GEN_DIR}/${PROTO_NAME}.pb.cc")
    set(PB_H    "${PROTO_GEN_DIR}/${PROTO_NAME}.pb.h")
    set(GRPC_CC "${PROTO_GEN_DIR}/${PROTO_NAME}.grpc.pb.cc")
    set(GRPC_H  "${PROTO_GEN_DIR}/${PROTO_NAME}.grpc.pb.h")
    add_custom_command(
        OUTPUT ${PB_CC} ${PB_H} ${GRPC_CC} ${GRPC_H}
        COMMAND ${PROTOC}
            --proto_path=${PROTO_DIR}
            --cpp_out=${PROTO_GEN_DIR}
            --grpc_out=${PROTO_GEN_DIR}
            --plugin=protoc-gen-grpc=${GRPC_CPP_PLUGIN}
            ${PROTO_FILE}
        DEPENDS ${PROTO_FILE}
        COMMENT "Generating protobuf/gRPC stubs for ${PROTO_NAME}"
    )
    list(APPEND PROTO_GENERATED_SRCS ${PB_CC} ${GRPC_CC})
    list(APPEND PROTO_GENERATED_HDRS ${PB_H}  ${GRPC_H})
endforeach()

add_library(ics_protos STATIC ${PROTO_GENERATED_SRCS} ${PROTO_GENERATED_HDRS})
target_include_directories(ics_protos PUBLIC ${PROTO_GEN_DIR})
target_link_libraries(ics_protos PUBLIC protobuf::libprotobuf gRPC::grpc++)
if(MSVC)
    target_compile_options(ics_protos PRIVATE /W0)
else()
    target_compile_options(ics_protos PRIVATE -w)
endif()

# ── Server executable ───────────────────────────────────────────────────────
set(SERVER_SOURCES
    src/protocol/tools/replay_property_patcher.cpp
    # GameServer's bodies: net/game_server/game_server.cpp compiled as four TUs (each part defines
    # AOC_GS_PART and includes it; the header comment there says why), plus the feature relay files.
    # The large TUs cost several GB to compile, so parallelism is bounded by available RAM.
    # They inherit /bigobj; main.cpp only sees game_server_control.h.
    src/net/game_server/game_server_part1.cpp
    src/net/game_server/game_server_part2.cpp
    src/net/game_server/game_server_part3.cpp
    src/net/game_server/game_server_part4.cpp
    src/features/combat/net/game_server_combat.cpp
    src/features/combat/net/game_server_actor_visibility.cpp
    src/features/combat/net/game_server_hit_follow.cpp
    src/features/combat/net/game_server_hit_recipients.cpp
    src/features/combat/net/game_server_hit_sight.cpp
    src/features/combat/net/game_server_pet_hits.cpp
    src/features/combat/net/game_server_contact_windows.cpp
    src/features/combat/net/game_server_held_effect_delivery.cpp
    src/features/combat/net/game_server_intercept_travel.cpp
    src/features/combat/net/game_server_weapon_hit_transaction.cpp
    src/features/combat/net/game_server_reflect_transaction.cpp
    src/features/combat/net/game_server_native_player_death.cpp
    src/features/telemetry/net/game_server_telemetry.cpp
    # These adapters call EffectEngine/WorldState, which are server bodies.
    # Keep them out of the standalone aoc_abilities archive.
    src/features/combat/net/hit_pricing.cpp
    src/features/combat/net/native_player_death_batch.cpp
    src/features/combat/net/native_death_effects.cpp
    src/features/combat/net/effect_application.cpp
    src/features/combat/net/native_field_hit.cpp
    src/features/combat/net/game_server_prepared_immunity.cpp
    src/features/combat/net/game_server_pet_effects.cpp
    src/features/pvp/net/game_server_pair_permissions.cpp
    src/features/pvp/net/game_server_pvp_hostility.cpp
    src/features/combat/net/game_server_experience_debt.cpp
    src/features/combat/net/game_server_target_geometry.cpp
    src/features/combat/net/game_server_cast_targets.cpp
    src/features/combat/net/game_server_mount_effects.cpp
    # The road buff: a mount on a road holds Road_Tn_Speed_Mount and runs faster (docs/mounts.md "Roads").
    src/features/roads/net/game_server_roads.cpp
    # Underwater breath: BreathRelay (the sink of BreathService) and the calls that feed it (docs/breath.md).
    src/features/players/net/game_server_breath.cpp
    # Lava and the kill floors: the world's Env_Hit_Volume_C clocks and their hits (docs/env-hit-volumes.md).
    src/features/players/net/game_server_env_hits.cpp
    # Duels: DuelRelay (the sink of DuelService) and the calls that feed it (features/duels/README.md, docs/duels.md).
    src/features/duels/net/game_server_duels.cpp
    # Node wars: what a change of a connection's war flags sends (docs/node-wars.md).
    src/features/wars/net/game_server_node_wars.cpp
    src/features/combat/net/cast_target_capsules.cpp
    src/features/combat/net/mount_status_effect_view.cpp
    src/features/combat/net/pet_actor_view.cpp
    src/net/boats/ship_view.cpp
    src/net/boats/parked_ships.cpp
    src/features/combat/net/companion_effect_defense.cpp
    src/features/combat/net/pet_effect_world.cpp
    src/features/combat/net/npc_effect_defense.cpp
    src/features/combat/net/friendly_heal_chain.cpp
    src/features/combat/net/friendly_target_order.cpp
    src/features/combat/data/marker_toggle.cpp
    src/features/combat/data/cast_move_cancel.cpp
    src/features/combat/net/zone_hit_budget.cpp
    src/features/combat/net/resurrection_service.cpp
    src/features/combat/wire/resurrection_codec.cpp
    src/net/game_server/game_server_inbound.cpp
    src/net/game_server/game_server_replay.cpp
    src/net/game_server/processing_jobs.cpp
    src/net/game_server/crate_drop.cpp
    src/net/game_server/dynamic_events.cpp
    src/net/game_server/sport_fishing.cpp
    src/net/game_server/boats.cpp
    src/net/game_server/crafting_stations.cpp
    src/net/game_server/game_server_world_entry.cpp
    src/net/game_server/harbours.cpp
    src/net/game_server/fishing.cpp
    src/net/game_server/loot_piles.cpp
    src/net/game_server/npc_attacks.cpp
    src/net/game_server/npc_movement.cpp
    src/net/game_server/story_quests.cpp
    src/net/game_server/treasure_maps.cpp
    src/net/game_server/game_server_console.cpp
    src/net/game_server/commissions.cpp
    src/net/game_server/game_server_abilities.cpp
    src/net/game_server/monster_population.cpp
    src/net/game_server/mob_loot.cpp
    src/net/game_server/game_server_gathering.cpp
    src/net/game_server/trading.cpp
    src/net/game_server/quest_objects.cpp
    src/net/game_server/game_server_receive.cpp
    src/net/game_server/consumables.cpp
    src/net/game_server/parked_effects_persist.cpp
    src/net/game_server/vendors.cpp
    src/net/game_server/caravans.cpp
    src/net/game_server/npc_guards.cpp
    src/net/game_server/dynamic_event_chests.cpp
    src/net/game_server/marketplace.cpp
    src/net/game_server/ship_views.cpp
    src/net/game_server/ship_damage.cpp
    src/net/game_server/ship_weapons.cpp
    src/net/game_server/game_server_send.cpp
    src/net/game_server/dialogue.cpp
    src/net/game_server/starter_npcs.cpp
    src/net/game_server/elevators.cpp
    src/net/game_server/caravan_master.cpp
    src/net/game_server/artisan_xp.cpp
    src/net/game_server/world_time.cpp
    src/net/game_server/pvp.cpp
    src/net/game_server/mail.cpp
    src/net/game_server/game_server_bootstrap.cpp
    src/net/game_server/npc_navmesh.cpp
    src/net/game_server/crate_sales.cpp
    src/net/game_server/resource_nodes.cpp
    src/net/game_server/elections.cpp
    src/net/game_server/item_actions.cpp
    src/net/game_server/world_objects.cpp
    src/net/game_server/world_props.cpp
    src/net/game_server/citizenship.cpp
    src/net/game_server/npc_sight.cpp
    src/net/game_server/buy_orders.cpp
    src/net/game_server/node_foliage.cpp
    src/net/game_server/quest_spawns.cpp
    src/net/game_server/certifications.cpp
    src/net/game_server/creature_adds.cpp
    src/net/game_server/caravan_deploy.cpp
    src/net/game_server/game_server_dev_api.cpp
    src/features/inventory/net/game_server_inventory.cpp
    src/features/inventory/net/storage_event_items.cpp
    src/services/auth/auth_service.cpp
    src/services/launcher/launcher_service.cpp
    src/services/tether/tether_service.cpp
    src/services/xclient/xclient_service.cpp
    src/protocol/bootstrap/bootstrap_sequence.cpp
    src/protocol/bootstrap/pc_spawn_parser.cpp
    src/protocol/actors/player_controller.cpp
    # packet_parser.cpp is aoc_connection's (sc_bunch_parser.cpp calls its parse_bunch_header, #1429).
    src/protocol/wire/bunch_reassembler.cpp
    src/protocol/schema/actor_schema.cpp
    src/protocol/schema/schema_registry.cpp
    src/protocol/schema/pc_schema.cpp
    src/protocol/schema/pawn_schema.cpp
    src/protocol/schema/player_state_schema.cpp
    src/protocol/emit/actor_builder.cpp
    # Phase II — RepLayout synthesizer (Option D / DtRE)
    src/protocol/emit/replayout/catalog.cpp
    src/protocol/emit/replayout/encoder.cpp
    src/protocol/emit/replayout/decoder.cpp
    src/protocol/emit/replayout/encoders/fstring_codec.cpp
    src/protocol/emit/replayout/encoders/scalar_codec.cpp
    src/protocol/emit/replayout/encoders/fobject_codec.cpp
    src/protocol/emit/replayout/encoders/fstruct_codec.cpp
    # Phase II — replay mutator (rewrites captured bunches with live state)
    src/protocol/emit/replay_mutator.cpp
    # Phase III M1 — native property-update bunch emission
    src/protocol/emit/property_update_bunch_builder.cpp
    # Path B — authoritative-server connect sequencer (M1.0 scaffolding)
    src/net/connection/native_connect_sequencer.cpp
    # The connection driver: the sequencer plus its map-loaded flag.
    src/net/connection/connection_drivers.cpp
    # The question every move of a player asks of the restricted volumes, and the log line of its refusal (net/connection/volume_question.h).
    src/net/connection/volume_question.cpp
    # Path B — M1.1 bootstrap emitter (ch=0 control bunches before PC spawn)
    src/net/emitters/bootstrap_emitter.cpp
    # Path B — M1.2 PC emitter (PlayerController ActorOpen + props)
    src/net/emitters/pc_emitter.cpp
    # Path B — M1.4.b Pawn emitter (spliced captured pkt#78 bunch stream)
    src/net/emitters/pawn_emitter.cpp
    # PM39 (2026-04-30) — Path C Phase 2: native player Pawn ActorOpen
    src/net/emitters/player_pawn_emitter.cpp
    src/net/npc/npc_emitter.cpp
    src/net/emitters/emberspring_emitter.cpp
    src/net/emitters/crafting_station_emitter.cpp
    src/net/emitters/commission_board_emitter.cpp
    src/net/emitters/turn_in_box_emitter.cpp
    src/net/emitters/mailbox_emitter.cpp
    src/net/emitters/cargo_actor_emitter.cpp
    src/net/emitters/pickup_emitter.cpp
    src/net/emitters/quest_object_emitter.cpp
    # A world event's reward chest (features/dynamic_events/README.md, M3).
    src/net/emitters/event_chest_emitter.cpp
    # The DuelCenter's open and updates (features/duels/README.md); compiled with the emitters because it calls NpcEmitter.
    src/features/duels/wire/duel_center_emitter.cpp
    # The lift shafts' open (docs/elevators.md "The lifts").
    src/net/emitters/elevator_shaft_emitter.cpp
    # FreeholdOpenCodec calls the NpcEmitter, PickupEmitter and QuestObjectEmitter above, so it is built with them and
    # not in aoc_node_layouts; test_freehold_open_codec compiles the same emitters in, as test_quest_objects does.
    # FreeholdBuildings calls the codec and two of the emitters, so it is built here as well; test_freehold_buildings compiles them in
    src/features/freeholds/wire/freehold_open_codec.cpp
    src/features/freeholds/net/freehold_buildings.cpp
    # FreeholdPlanting reads the 735 into the caravans' DeployStateChange (aoc_caravans) and writes the 286 and the 136 with DeployableCodec
    # (aoc_stabled_vehicles); aoc_node_layouts links neither, so it is built here, as FreeholdBuildings above, and test_freehold_planting compiles it in.
    src/features/freeholds/net/freehold_planting.cpp
    src/features/plots/wire/plot_actor_emitter.cpp
    # NMT_Login's UniqueId for the device ban (PacketReader is linked here, not in aoc_accounts)
    src/features/accounts/wire/nmt_login.cpp
    src/features/crafting/net/station_craft.cpp
    src/features/crafting/net/craft_experience.cpp
    src/features/crafting/net/processing_jobs.cpp
    src/features/crafting/net/station_interaction.cpp
    src/features/commissions/net/node_board_interaction.cpp
    src/net/emberspring_service.cpp
    src/net/durability_service.cpp
    src/net/npc/npc_root_motion_feed.cpp
    src/net/npc/npc_spawn_service.cpp
    # PM106 (2026-05-04) — Phase D Step 2.2: pkt#78 verbatim splice for
    # 8-subobject PlayerPawn ActorOpen (alongside synthetic emit_open)
    src/net/emitters/player_pawn_splicer.cpp
    # Phase D Step 2 (2026-05-04) — Appearance property update emitter
    src/net/emitters/appearance_emitter.cpp
    # Phase D Step 2.1 (2026-05-05) — Customization JSON parser + UE5 wire serializer
    # Uses schema layout SDK layout to produce the exact bytes the client's
    # OnRep_CharacterCustomization expects.
    src/net/character/appearance_data.cpp
    # Phase D Step 3 (2026-05-05) — PlayerState ActorOpen emitter
    # Carries character identity (PlayerName/Archetype) so mesh assembler
    # has the data it needs.  Probe-gated, default disabled.
    src/net/emitters/player_state_emitter.cpp
    # Road A — Phase B.0: WorldBootstrapEmitter — single driver of the
    # post-NMT bootstrap stream (replaces the hybrid+native parallel-thread
    # model with one ordered plan that mixes splice + native emission).
    src/net/emitters/world_bootstrap_emitter.cpp
    src/net/emitters/world_bootstrap_walk.cpp
    src/net/world_bootstrap_plan.cpp
    src/net/design_library.cpp
    src/storage/postgres/node_level_store.cpp
    src/storage/postgres/population_respawn_store.cpp
    # city_node_catalog.cpp and name_match.cpp are aoc_node_layouts' (and
    # aoc_embersprings') now, and playtest's protocol/emit/node_table_codec.cpp
    # copy is replaced by develop's features/nodes/wire/node_table_codec.cpp in
    # aoc_node_layouts: listing them here linked them twice. playtest's own
    # node-table send (trade_node_table.cpp) and captured 530 answer
    # (node_tax_table_codec.cpp) are gone: develop's NodeLevelService sends the
    # one node table (with the crate bounty) and NodeTaxes answers 530.
    # Path B — M2 bootstrap framework (CharacterProfile + NetGUIDAllocator + PacketRecipe)
    src/net/bootstrap/packet_recipe.cpp
    # Path B — M2 live server state: WorldState is aoc_world_state's (defined
    # after aoc_world_data), which aoc_connection and aoc_player_life link.
    src/world/events/world_events.cpp
    src/world/simulation/actor_registry.cpp
    src/world/replication/visibility_manager.cpp
    src/world/replication/broadcast_manager.cpp
    # A creature's short, fast walk through a montage's own VelocityToLocation
    # window (docs/creature-lunges.md), built on world/npc_walk.h.
    src/world/npc_lunge.cpp
    src/world/npc_walk_detour.cpp
    # The whole-creature leash: the point a fight begins at, the triggers
    # that end it, and no re-engaging on the way home (docs/creature-leash.md).
    src/world/npc_leash.cpp
    # What a fight asks of a creature on a tick: who it is aimed at, and
    # whether the leash takes it home (docs/creature-leash.md).
    src/world/npc_fight_course.cpp
    # Tank Grapple's pull: the struck creature stood in front of the tank in
    # one step, facing it (docs/grapple-pull.md).
    src/world/npc_teleport.cpp
    # This server's own creature AI switches (config/creature-ai.json,
    # docs/creature-ai.md): grounded chase, trail chase, 3D reach, evade.
    src/world/creature_ai_tuning.cpp
    # Where a chasing creature walks, and at what height, on ground a player
    # walked (docs/creature-ai.md).
    src/world/npc_ground_chase.cpp
    # What the creatures cost the server (docs/monster-ai-cost-results.md): a
    # fight's walk thinned of moving updates that say nothing new.
    src/world/move_thin.cpp
    src/world/mob_spawn.cpp
    # A pet's stance remembered per pet kind, and the Passive stop after a commanded skill.
    src/world/pet_stance.cpp
    # GM chat-command mount query resolution (`!mounts`, `!givemount`, `!summonmount`).
    src/world/mount_query_resolver.cpp
    # Zero-allocation stealth/camouflage probe for upkeep replication.
    src/world/stealth_state_probe.cpp
    # Session E — session layer
    src/net/connection/session_registry.cpp
    src/net/connection/opcode_dispatcher.cpp
    # Session F — live-world integration shim
    src/net/emitters/udp_packet_emitter.cpp
    src/net/live_world.cpp
    src/net/effect_engine.cpp
    src/features/combat/net/effect_instance.cpp
    # What one impact lands on one enemy: the one builder strike_volume,
    # sweep_tick and queue_landings share.
    src/abilities/impact_landing.cpp
    # A cooldown pool's spend and its spent count (`replicate_cooldown`).
    src/abilities/charged_cooldown.cpp
    # What a press puts on its caster (`press_effects`).
    src/abilities/effect_lifetime.cpp
    # The untagged switches a skill refund takes off (`end_refunded_toggles`, #1608).
    src/abilities/refunded_switches.cpp
    # The `[Timing]` lines' own text, and the volume sweep's containment
    # check and window interval.
    src/abilities/timing_log.cpp
    src/abilities/volume_sweep.cpp
    # The `[Ability]` lines' text (net/ability_trace.h).
    src/net/ability_trace.cpp
    # `!cast`: a game master's press made by the server (net/cast_command.h).
    src/net/cast_command.cpp
    # A use the server started, animated as retail's are (net/server_cast.h).
    src/net/server_cast.cpp
    # The party frame: ClientUpdateGroup and when it is sent (net/party_frame.h).
    src/protocol/emit/group_update_codec.cpp
    src/net/party_frame.cpp
    src/net/party_frame_tick_gate.cpp
    # A test bot's body drawn as another player (net/npc/player_body.h).
    src/net/npc/player_body.cpp
    # `!where`, `!worldfeed`, `!face` and the `[World]` line (net/world_view.h).
    src/net/world_view.cpp
    # `!bot` and `!party`: stand-in players and the server's party (net/test_bots.h).
    src/net/test_bots.cpp
    # `!reset`, `!clear`, `!arena`: a clean stage between test items (net/test_stage.h).
    src/net/test_stage.cpp
    # `!bot login|logout|list`: a GM character with no client behind it (net/test_player.h).
    src/net/test_player.cpp
    # `!skill`: a game master sets their own skill ranks (net/skill_command.h).
    src/net/skill_command.cpp
    # The `[Event]` lines and `!events` (net/event_log.h).
    src/net/event_log.cpp
    # The combat jsonl a script reads (net/combat_log.h).
    src/net/combat_log.cpp
    src/net/combat_log_events.cpp
    # A weapon combo's finisher press, for the combat log (abilities/combo_chain.h).
    src/abilities/combo_chain.cpp
    # A test bot's in-memory inventory (items/transient_inventory_repository.h).
    src/items/transient_inventory_repository.cpp
    # The ';' line splitter shared by chat and the command inbox (the inbox
    # itself is dev tooling: aoc_devtools below).
)

set(SERVER_HEADERS
    src/net/game_server/game_server_replay.inl
    src/services/auth/auth_service.h
    src/services/launcher/launcher_service.h
    src/services/tether/tether_service.h
    src/services/xclient/xclient_service.h
    src/net/game_server/game_server.h
    src/net/bunch_generator.h
    src/generators/generators.h
    src/data/bootstrap_data.h
    src/util/host_port.h
    src/util/proxy_logger.h
    src/protocol/bootstrap/bootstrap_sequence.h
    src/protocol/bootstrap/bootstrap_data.h
    src/protocol/actors/actor_base.h
    src/protocol/actors/player_controller.h
    # Orphan actor metadata headers removed from CMake (audit Finding 3):
    #   characters.h, npcs.h, game_state.h, interactables.h
    # These were declared but never included by any .cpp.  They still exist
    # on disk as design references for the future actor builders (Session B+);
    # re-add them here once corresponding .cpp implementations land.
    src/protocol/character_profile.h
    src/protocol/bunch_builder.h
    src/protocol/net_guid_allocator.h
    src/protocol/wire/ue5_primitives.h
    src/protocol/wire/bit_copy.h
    src/protocol/wire/packet_reader.h
    src/protocol/wire/bunch_types.h
    src/protocol/wire/packet_parser.h
    src/protocol/wire/bunch_reassembler.h
    src/protocol/schema/actor_schema.h
    src/protocol/schema/schema_registry.h
    src/protocol/emit/bunch_writer.h
    src/protocol/emit/schema_value.h
    src/protocol/emit/actor_builder.h
    src/protocol/emit/replayout/property_type.h
    src/protocol/emit/replayout/property_value.h
    src/protocol/emit/replayout/catalog.h
    src/protocol/emit/replayout/encoder.h
    src/protocol/emit/replayout/decoder.h
    src/protocol/emit/replayout/encoders/fstring_codec.h
    src/protocol/emit/replayout/encoders/scalar_codec.h
    src/protocol/emit/replayout/encoders/fobject_codec.h
    src/protocol/emit/replayout/encoders/fstruct_codec.h
    src/protocol/emit/replay_mutator.h
    src/world/events/world_events.h
    src/world/simulation/world_clock.h
    src/world/simulation/simulation_actor.h
    src/world/simulation/actor_registry.h
    src/world/replication/packet_emitter.h
    src/world/replication/visibility_manager.h
    src/world/replication/broadcast_manager.h
    src/world/mob_spawn.h
    # Session E — session layer
    src/net/connection/client_session.h
    src/net/connection/session_registry.h
    src/net/connection/opcode_dispatcher.h
    # The connection driver's own header (see SERVER_SOURCES)
    src/net/connection/connection_drivers.h
    # Session F — live-world integration shim
    src/net/emitters/udp_packet_emitter.h
    src/net/live_world.h
)

# The legacy replay driver, the generator and V3 probes and the verbose
# bunch audit (src/net/game_server/game_server_replay.inl). OFF leaves them out of the
# binary; the runtime never enters them (`--native --no-replay-loop`).
option(AOC_REPLAY_TOOLS "Compile the replay and probe tooling into aoc_server" ON)

# The test and dev-console tooling (src/devtools/: the GM command inbox and
# server_status.json; docs/gm-mode.md, "Dev tools"). ON for every dev and CI
# build; a live build is configured with -DAOC_DEV_TOOLS=OFF
# (scripts/build.ps1 -Live), which leaves every src/devtools/ source and
# test out, and GameServer's hooks compile to nothing. Even ON, the tools run
# only on an instance started with AOC_DEV_TOOLS=1 (docs/dev-settings.md).
option(AOC_DEV_TOOLS "Compile the test and dev-console tooling into aoc_server" ON)

# The dev API on a live server (docs/live-dev-api-design.md): with
# -DAOC_DEV_TOOLS=OFF, ON still compiles the dev API (aoc_devtools) into
# aoc_server behind its loopback door (src/devtools/live/), which stays shut
# until its key file exists; the file inbox and the status file stay out of
# use. CI's build-live job and scripts/build.ps1 -Live configure it ON; OFF
# is the live build without any dev code. A dev build (AOC_DEV_TOOLS ON)
# compiles and tests the door in aoc_devtools either way and wires it into
# aoc_server only when this is ON as well.
option(AOC_DEV_API_LIVE "Compile the dev API and its loopback door into a live aoc_server" OFF)

# Stage 2 of rare gatherable spawns' own index/spawner/worker/applier split
# (src/world/gathering/gatherable_spawn_index.h, src/world/gathering/
# gatherable_spawner.h, src/net/gathering/gatherable_spawns.h) -- a static
# library rather than sources aoc_server compiles directly, so a change to
# any one of their own logic relinks this one library instead of
# recompiling every TU that includes game_server.h (main.cpp among them,
# already the one ~2.6 GB TU). The only place their .cpp files are
# compiled; nothing else lists them as a source.
add_library(aoc_gathering STATIC
    src/world/gathering/gatherable_spawn_index.cpp
    src/world/gathering/gatherable_spawner.cpp
    src/world/gathering/gatherable_ground.cpp
    src/world/gathering/dynamic_gathering.cpp
    src/net/gathering/gatherable_spawns.cpp
    src/net/gathering/resource_controls.cpp
    src/storage/postgres/gatherable_spawn_store.cpp
    src/world/gathering/foliage_cells.cpp
    src/world/gathering/foliage_regrowth_index.cpp
    src/world/gathering/gatherable_actor_pids.cpp
    src/world/gathering/gathering.cpp
    src/world/gathering/gathering_tuning.cpp
    src/world/gathering/node_spawn_zones.cpp
    src/world/gathering/hunting_interactions.cpp
    src/net/gathering/gatherable_actors.cpp
    src/world/durability_settings.cpp
    src/world/durability_wear.cpp
)
target_include_directories(aoc_gathering PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
# PostgreSQL::PostgreSQL: gatherable_spawns.cpp's own layer L7 persistence
# (storage/postgres/gatherable_spawn_store.h) includes connection.h --
# PUBLIC so every consumer of this library (aoc_server, the gatherable
# tests) gets libpq's own include/link flags along with it, the same as
# spdlog/nlohmann_json already do below.
target_link_libraries(aoc_gathering PUBLIC spdlog::spdlog nlohmann_json::nlohmann_json PostgreSQL::PostgreSQL)
target_compile_features(aoc_gathering PUBLIC cxx_std_20)
# aoc_util: GatherableActors serves its connections on a util::TickWorkers pool when one is set.
target_link_libraries(aoc_gathering PUBLIC aoc_items aoc_postgres_connection aoc_connection aoc_emit_codecs aoc_net_guids aoc_util)

# AFK fishing (docs/fishing.md): design/fishing.json's catalog and the session's clock -- pure, no GameServer;
# src/net/game_server/fishing.inl drives them. config/fishing.json's switches are header-only
# (world/fishing/fishing_settings.h).
add_library(aoc_fishing STATIC
    src/world/fishing/fishing_catalog.cpp
    src/world/fishing/fishing_session.cpp
    # Where a hooked sport fish and its corpse may be: in the water, over the floor (world/fishing/sport_water.h).
    src/world/fishing/sport_water.cpp
    # The world's water as the game places it, design/water-volumes.json (tools/pak --water): where a cast finds water
    # (world/water_volumes.h, docs/fishing.md "Where you can fish").
    src/world/water_volumes.cpp
)
target_include_directories(aoc_fishing PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(aoc_fishing PUBLIC nlohmann_json::nlohmann_json)
target_compile_features(aoc_fishing PUBLIC cxx_std_20)

# Gear enchanting (docs/enchanting.md): the design/enchanting.json catalog, pure attempt rules and RPC codec.
# The catalog reads the level table, defs, grade multipliers, percent stats and enchantable items written by
# design generator. No GameServer.
add_library(aoc_enchanting STATIC
    src/features/enchanting/data/enchanting_catalog.cpp
    src/features/enchanting/data/enchanting_rules.cpp
    src/features/enchanting/wire/enchanting_rpc_codec.cpp
    src/features/enchanting/net/enchanting_service.cpp
)
target_include_directories(aoc_enchanting PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(aoc_enchanting PUBLIC nlohmann_json::nlohmann_json aoc_emit_codecs aoc_items spdlog::spdlog)
target_compile_features(aoc_enchanting PUBLIC cxx_std_20)

# The outgoing-burst window (src/net/connection/world_traffic_window.h):
# whether a connection has room, under its client's ack-history window, for
# another native world tick's open. `ClientState::world_traffic_ready()`
# (client_state.h) is the only caller, so every target that links against a
# TU calling it -- aoc_server and test_gatherable_actors -- needs this
# library too. A static library rather than a source aoc_server compiles
# directly, the same reasoning aoc_gathering above already has.
#
# src/net/connection/outgoing_packet.cpp (step 3 of the outgoing-burst plan)
# frames one bunch into a packet, the same move for the framing that
# world_traffic_window.cpp above already made for the window check --
# out of game_server_send.inl and into its own testable unit. Its own .cpp
# includes client_state.h, which pulls in world/gathering/gathering.h's own
# nlohmann::json use, hence PUBLIC spdlog/nlohmann_json below: without them
# this library fails to compile its own source, not just to link against.
add_library(aoc_connection STATIC
    src/net/connection/predicted_use_end.cpp
    src/net/connection/world_traffic_window.cpp
    src/net/connection/tick_batch_slab.cpp
    src/net/connection/outgoing_packet.cpp
    src/net/connection/sc_bunch_parser.cpp
    # parse_sc_bunch's header walk (parse_bunch_header). Tests that compile it themselves still may (#1429).
    src/protocol/wire/packet_parser.cpp
    src/net/connection/outgoing_chseq_scan.cpp
    src/net/connection/ue5_handshake.cpp
    src/net/connection/client_session.cpp
    src/net/connection/crowd_control_shadow.cpp
    src/net/connection/crowd_control_block.cpp
    src/net/connection/nmt_opcodes.cpp
    src/net/connection/sc_packet_prefix.cpp
    src/net/connection/wire_journal.cpp
    src/net/connection/sulv_scanner.cpp
    src/net/connection/inbound_packet_scratch.cpp
    src/net/connection/driver_wake_schedule.cpp
    src/net/connection/active_ability_expiry_tracker.cpp
    src/net/connection/inbound_move_probe_cache.cpp
    src/net/rpc/content_block_walk.cpp
    src/net/rpc/rpc_handler_failure.cpp
    src/net/connection/periodic_keepalive.cpp
    src/net/connection/packet_info.cpp
    src/net/connection/reliable_resend.cpp
    src/net/connection/incoming_receipts.cpp
    src/net/connection/client_state.cpp
    src/net/connection/connection_teardown.cpp
    src/net/connection/entry_tickets.cpp
    src/net/connection/udp_tunnel.cpp
    src/net/connection/udp_outbox.cpp
    src/net/connection/held_loop.cpp
    src/net/connection/slow_handler_timer.cpp
)
target_include_directories(aoc_connection PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(aoc_connection PUBLIC aoc_config spdlog::spdlog nlohmann_json::nlohmann_json aoc_util)
target_compile_features(aoc_connection PUBLIC cxx_std_20)
target_link_libraries(aoc_connection PUBLIC aoc_emit_codecs)
# connection_teardown.cpp gives a departed player's GUID block back (NetGuidAllocator::release_player_block).
target_link_libraries(aoc_connection PUBLIC aoc_net_guids)
# connection_teardown.cpp also logs the departed character out of WorldState and takes a CharacterEffectWorld
# (aoc_player_life, which links aoc_world_state; neither links aoc_connection back) (#1429).
target_link_libraries(aoc_connection PUBLIC aoc_player_life)

# The Prometheus /metrics endpoint (src/features/metrics/README.md). httplib.h is compiled in metrics_endpoint.cpp only; server_metrics.h is
# header-only and is included by aoc_connection (tunnel_io.h) without linking this. cpp_httplib is defined further down: a target is linked by name.
add_library(aoc_metrics STATIC
    src/features/metrics/data/metrics_text.cpp
    src/features/metrics/data/tick_profile.cpp
    src/features/metrics/net/metrics_endpoint.cpp
    src/features/metrics/net/server_load.cpp
    src/features/metrics/net/tick_stage_guard.cpp)
target_include_directories(aoc_metrics PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(aoc_metrics PUBLIC spdlog::spdlog nlohmann_json::nlohmann_json PRIVATE cpp_httplib)
target_compile_features(aoc_metrics PUBLIC cxx_std_20)

# Generic module discovery and migration registration (cmake/AocModules.cmake).
set(AOC_CORE_SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}")
include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/AocModules.cmake)

# Optional private management module (modules/management/: aoc_devtools, maintenance & wiki CLIs).
# Loaded before anticheat so aoc_devtools is defined when modules/anticheat/CMakeLists.txt checks it.
# Absent or disabled (-DAOC_ENABLE_PRIVATE_MODULES=OFF): dev tools are turned off in this core build.
aoc_discover_module_dir(NAME management OUT_VAR _aoc_management_dir)
if(_aoc_management_dir)
    add_subdirectory(${_aoc_management_dir} ${CMAKE_BINARY_DIR}/modules/management)
else()
    set(AOC_DEV_TOOLS OFF)
    set(AOC_DEV_API_LIVE OFF)
endif()

# The anti-cheat limits (src/features/anticheat/README.md). suspect.h, rules.h and move_gate.h are header-only (the lobby, the bug-report
# ingest and aoc_metrics include suspect.h without linking this); the library is the tuning loader and the seam to the detection module.
# aoc_anticheat_module is the detection module (discovered via AOC_MODULE_DIRS, modules/anticheat/, or AOC_ANTICHEAT_MODULE_DIR) or, when
# disabled/absent, the public default that does nothing (src/features/anticheat/net/no_module.cpp); the core builds either way.
aoc_discover_module_dir(NAME anticheat OUT_VAR _aoc_anticheat_dir LEGACY_CACHE_VAR AOC_ANTICHEAT_MODULE_DIR)
if(_aoc_anticheat_dir)
    add_subdirectory(${_aoc_anticheat_dir} ${CMAKE_BINARY_DIR}/modules/anticheat)
else()
    add_library(aoc_anticheat_module STATIC src/features/anticheat/net/no_module.cpp)
    target_include_directories(aoc_anticheat_module PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(aoc_anticheat_module PUBLIC nlohmann_json::nlohmann_json)
    target_compile_features(aoc_anticheat_module PUBLIC cxx_std_20)
    # Retained for targets that reference aoc_anticheat_migrations directly; schema.h reads registered_module_migrations() via aoc_module_migrations.
    add_library(aoc_anticheat_migrations INTERFACE)
    target_link_libraries(aoc_anticheat_migrations INTERFACE aoc_anticheat_module)
endif()
add_library(aoc_anticheat STATIC src/features/anticheat/data/anticheat_tuning.cpp)
target_include_directories(aoc_anticheat PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(aoc_anticheat PUBLIC spdlog::spdlog nlohmann_json::nlohmann_json aoc_anticheat_module)
target_compile_features(aoc_anticheat PUBLIC cxx_std_20)

# Optional private QoL / client-mod channel module (modules/qol/).
# Absent or disabled (-DAOC_ENABLE_PRIVATE_MODULES=OFF): core compiles no_client_mod.cpp (disabled seam).
aoc_discover_module_dir(NAME qol OUT_VAR _aoc_qol_dir)
if(_aoc_qol_dir)
    add_subdirectory(${_aoc_qol_dir} ${CMAKE_BINARY_DIR}/modules/qol)
endif()
if(NOT TARGET aoc_client_mod)
    add_library(aoc_client_mod STATIC src/features/client_mod/no_client_mod.cpp)
    target_include_directories(aoc_client_mod PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(aoc_client_mod PUBLIC aoc_emit_codecs)
    target_compile_features(aoc_client_mod PUBLIC cxx_std_20)
endif()

# The ability and status-effect subsystem's own catalogs (design-data
# readers) and runtime state: NpcAttackCatalog, LingeringZoneCatalog,
# DamageCatalog, EffectRecordCatalog, TimingCatalog, AbilityLoadout and
# ParkedTrigger (src/abilities/), and EffectContext and EffectHolder
# (src/world/) -- a static library rather than sources aoc_server compiles
# directly, the same reasoning aoc_gathering above already has: changing one
# of these catalogs relinks this one library instead of recompiling every TU
# that includes game_server.h. The only place their .cpp files are compiled;
# nothing else lists them as a source.
add_library(aoc_abilities STATIC
    src/abilities/ability_catalog.cpp
    src/abilities/ability_cost.cpp
    src/abilities/projectile_path_catalog.cpp
    src/abilities/stamina_regen_gate.cpp
    src/features/combat/data/effect_break.cpp
    src/features/combat/data/direct_hit_caps.cpp
    src/features/combat/data/effect_application_count.cpp
    src/features/combat/data/player_hit_defense.cpp
    src/features/combat/data/item_hit_tags.cpp
    src/features/combat/data/native_damage_school.cpp
    src/features/combat/data/charge_displacement.cpp
    src/features/combat/data/push_displacement.cpp
    src/features/combat/data/weapon_hit_group.cpp
    src/features/combat/data/native_guard.cpp
    src/features/combat/data/tank_wall_interception.cpp
    src/features/combat/data/ability_disable.cpp
    src/features/combat/data/npc_silence_policy.cpp
    src/features/combat/data/creature_zone_lifecycle_policy.cpp
    src/features/combat/data/character_interrupt_probe.cpp
    src/features/combat/data/zone_tick_planner.cpp
    src/features/combat/data/zone_expiry_gate.cpp
    src/features/combat/data/stat_drain_coefficient.cpp
    src/features/combat/data/zone_visibility_tracker.cpp
    src/features/combat/data/instigator_hit_mod_terms.cpp
    src/features/combat/data/native_hit_event.cpp
    src/features/combat/data/native_death_scopes.cpp
    src/features/combat/data/admitted_use_choice.cpp
    src/features/combat/data/stat_delta_history.cpp
    src/features/combat/data/montage_choice_catalog.cpp
    src/features/combat/data/unit_recipient.cpp
    src/features/combat/data/untimed_landing.cpp
    src/features/combat/data/gather_cone_height.cpp
    src/features/combat/data/held_volley_regather.cpp
    src/features/combat/net/applying_hit_groups.cpp
    src/features/combat/net/hit_confirmation_cohort.cpp
    src/features/combat/net/hit_transaction.cpp
    src/features/combat/net/montage_effect_windows.cpp
    src/features/combat/net/active_hit_windows.cpp
    src/features/combat/net/channel_death_service.cpp
    src/features/combat/net/intercept_travel.cpp
    src/features/combat/data/friendly_hit_target.cpp
    src/features/combat/data/hostile_hit_target.cpp
    src/features/combat/data/unit_cast_target_rule.cpp
    src/features/combat/data/mount_healing.cpp
    src/features/combat/data/pet_effect_stats.cpp
    src/features/combat/data/target_geometry.cpp
    src/features/combat/data/native_damage_context.cpp
    src/features/combat/data/target_sorting.cpp
    src/features/combat/data/held_press.cpp
    src/features/combat/data/brace_redirect.cpp
    src/features/combat/data/hit_sight.cpp
    src/features/combat/data/effect_shields.cpp
    src/features/combat/data/healing_critical.cpp
    src/features/combat/data/defiant_owner_rescue.cpp
    src/features/combat/data/zone_actor_receipt.cpp
    src/abilities/npc_attack_catalog.cpp
    src/abilities/lingering_zone_catalog.cpp
    src/abilities/damage_catalog.cpp
    src/abilities/effect_record_catalog.cpp
    src/abilities/timing_catalog.cpp
    src/abilities/ability_loadout.cpp
    src/abilities/parked_trigger.cpp
    src/abilities/basic_attack_wait.cpp
    src/abilities/npc_swing_cycle.cpp
    # What a creature swings next by its own StateTree's plan, and when its
    # cooldowns are armed (docs/creature-ai.md, "Attacks").
    src/abilities/npc_attack_plan.cpp
    src/abilities/npc_chase_goal_resolver.cpp
    src/abilities/npc_landing_range_policy.cpp
    src/abilities/npc_sight_policy.cpp
    src/abilities/npc_swing_motion_policy.cpp
    src/abilities/npc_volume_scale_policy.cpp
    src/abilities/npc_zone_landing_policy.cpp
    src/abilities/npc_shot_fire_planner.cpp
    src/abilities/npc_heal_landing_policy.cpp
    src/abilities/ability_montage_tail_policy.cpp
    src/features/combat/data/mount_cc_policy.cpp
    # The Harbinger's Ancient Commanders, each fought by its own kit (Harbinger H5b1,
    # docs/harbinger/commander-kits.md).
    src/abilities/commander_kit.cpp
    # What a creature's blow takes off a player, by retail's DamageMod
    # (docs/creatures-fight-back.md, "The damage formula").
    src/abilities/npc_damage.cpp
    src/abilities/npc_hit_volume_policy.cpp
    src/abilities/npc_projectile_aim_policy.cpp
    src/abilities/pet_kit_stats.cpp
    src/abilities/ability_history.cpp
    src/abilities/held_drain.cpp
    src/abilities/progress_modifiers.cpp
    src/abilities/skill_tree_catalog.cpp
    src/abilities/skill_build_validator.cpp
    src/world/npc_effect_context.cpp
    src/world/alignment_catalog.cpp
    src/world/crowd_control.cpp
    src/world/relationships.cpp
    src/features/pvp/data/pair_relationship.cpp
    src/world/status_effects.cpp
    src/world/effect_clock_index.cpp
    src/abilities/guard_block.cpp
    src/world/stealth_perception.cpp
    src/abilities/damage_mod_coefficient.cpp
    src/abilities/cast_section_catalog.cpp
    src/abilities/anim_branch_catalog.cpp
    src/abilities/combat_settings.cpp
    src/abilities/crowd_control_record_catalog.cpp
    src/abilities/weapon_attack_catalog.cpp
    src/abilities/weapon_set_policy.cpp
    # A fired hit's caps, counted before its landing runs
    # (`GameServer::walk_recursion`, `EffectEngine::bounce_from`).
    src/abilities/recursion_caps.cpp
    # A held loop's further passes and the Salvo's volley, laid out apart from
    # `GameServer::strike_active_target` so a test can drive them.
    src/abilities/repeated_landings.cpp
    # The contains and target-mask tests `GameServer::players_in_area` asks of each player.
    src/abilities/area_recipients.cpp
    # The operator's per-record design overrides (src/features/live_rates/README.md): patches the three catalogs above in place, and is
    # called by DesignLibrary, so it lives with the catalogs every target that compiles design_library.cpp already links.
    src/features/live_rates/data/design_overrides.cpp
)
target_include_directories(aoc_abilities PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(aoc_abilities PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(aoc_abilities PUBLIC nlohmann_json::nlohmann_json aoc_util spdlog::spdlog)
target_compile_features(aoc_abilities PUBLIC cxx_std_20)
# world/crowd_control.cpp asks CrowdControlStateCodec (protocol/emit/) which requests a client is told of and how a set of
# them combines into a movement scale.
target_link_libraries(aoc_abilities PUBLIC aoc_emit_codecs)
# features/combat/data/native_damage_context.cpp asks corruption_rules.h (features/pvp/data/) for the Corruption dampening,
# the one function every class's damage on a player is dampened by.
target_link_libraries(aoc_abilities PUBLIC aoc_pvp)

# MountLinkCodec (protocol/emit/mount_link_codec.h): the wire codec for a
# mount's own property blocks (handles 15, 22, 9..13, 52..63, 66) and the
# open's GUID pairs. A static library for the same reason as aoc_abilities
# above; nothing in it reaches for spdlog or nlohmann_json of its own.
add_library(aoc_mount_link STATIC
    src/protocol/emit/mount_link_codec.cpp
    # MountSprint's carry of a Dash's window onto a resummoned mount (net/npc/mount_sprint.h, #1713).
    src/net/npc/mount_sprint.cpp
)
target_include_directories(aoc_mount_link PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_features(aoc_mount_link PUBLIC cxx_std_20)
target_link_libraries(aoc_mount_link PUBLIC aoc_emit_codecs)

# The stabled vehicles' wire (docs/caravans.md M7.4): the Caravan Master's and the Harbor Master's window (283, 510, 438: the header-only
# protocol/emit/stabled_vehicle_window_codec.h), the list of vehicles (235), the launch (700), the purchase (752), 695, 157, 282 and the controller's
# CaravanLaunchNode (protocol/emit/boats/stabled_vehicle_codec.{h,cpp}). Lifted, byte for byte, from origin/fishing-and-harbours a552d6ec -- redac's
# boats lane --, and since that lane merged with the caravans (develop-sync-3, 2026-10-06) the ONE home of the two .cpp files: aoc_boats, below, links
# this library instead of compiling them a second time (a file in two libraries is a duplicate-symbol link error).
# Held against the caravans' captures by test_stabled_vehicle_codecs and against the boats' by test_boat_codecs.
# The deployable's wire is the second lifted file (M7.4 slice 4): the 286's item form, the 136 with a status, the pawn's 151 and the deployable actor's property stream
# (protocol/emit/boats/deployable_codec.{h,cpp}, blobs 8cb0e50f and 1e02ab06 of the same commit). Held against our captures by test_caravan_deploy_codec.
add_library(aoc_stabled_vehicles STATIC
    src/protocol/emit/boats/stabled_vehicle_codec.cpp
    src/protocol/emit/boats/deployable_codec.cpp
)
target_include_directories(aoc_stabled_vehicles PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_features(aoc_stabled_vehicles PUBLIC cxx_std_20)
target_link_libraries(aoc_stabled_vehicles PUBLIC aoc_emit_codecs)
# The boats (docs/boats.md): design/boats.json's catalog and the boats' own
# wire codecs -- the ships' and their parts' blocks, the fish tanks; the
# Harbor Master's list and the deploy are aoc_stabled_vehicles', above,
# shared with the caravans. Static for the same reason as the two above;
# the server's own logic is net/game_server/boats.inl.
add_library(aoc_boats STATIC
    src/world/boats/boat_catalog.cpp
    src/world/boats/ship_combat_policy.cpp
    src/world/boats/ship_radar.cpp
    src/protocol/emit/boats/ship_open_codec.cpp
    src/protocol/emit/boats/fish_tank_codec.cpp
)
target_include_directories(aoc_boats PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_features(aoc_boats PUBLIC cxx_std_20)
target_link_libraries(aoc_boats PUBLIC aoc_stabled_vehicles aoc_emit_codecs aoc_mount_link nlohmann_json::nlohmann_json)

# ReplayPacketWriter (net/replay_packet_writer.h): a captured packet, rewritten
# for the client actually connected -- ChSequence renumbering and the
# bootstrap/replay packet builders. PUBLIC spdlog/nlohmann_json for the same
# reason aoc_connection's outgoing_packet.cpp needs them below: its own .cpp
# includes net/connection/client_state.h to reach ClientState's sequence
# counters, which pulls both in.
add_library(aoc_replay_packet_writer STATIC
    src/net/replay_packet_writer.cpp
)
target_include_directories(aoc_replay_packet_writer PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(aoc_replay_packet_writer PUBLIC spdlog::spdlog nlohmann_json::nlohmann_json)
target_compile_features(aoc_replay_packet_writer PUBLIC cxx_std_20)
target_link_libraries(aoc_replay_packet_writer PUBLIC aoc_connection aoc_emit_codecs)

# GmSpawnBook (net/npc/gm_spawn_book.h): the placements a GM has asked for and
# the queue waiting for the combat tick, without a GameServer. A static
# library for the same reason as aoc_abilities above.
add_library(aoc_gm_spawn_book STATIC
    src/net/npc/gm_spawn_book.cpp
)
target_include_directories(aoc_gm_spawn_book PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(aoc_gm_spawn_book PUBLIC nlohmann_json::nlohmann_json spdlog::spdlog)
target_compile_features(aoc_gm_spawn_book PUBLIC cxx_std_20)

# The one temporary-then-rename JSON write (util::write_json_file) the edit
# inboxes and the dev tools' inbox and status file
# share, as a library so a test of any of them links it alone.
add_library(aoc_util STATIC src/util/json_file.cpp src/util/host_port.cpp src/util/money_text.cpp src/util/random_hex.cpp src/util/secure_random.cpp src/util/tick_schedule.cpp src/util/precise_sleep.cpp src/util/tick_workers.cpp)
target_include_directories(aoc_util PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
# OpenSSL::Crypto: secure_random.cpp (RAND_bytes), and the HMAC the handshake service now calls on every platform.
# Threads::Threads: tick_workers.cpp's pool.
target_link_libraries(aoc_util PUBLIC nlohmann_json::nlohmann_json OpenSSL::Crypto Threads::Threads)
target_compile_features(aoc_util PUBLIC cxx_std_20)

# Deterministic recipe reward selection and output envelopes shared by both station paths.
add_library(aoc_crafting_rewards STATIC
    src/features/crafting/data/reward_selection.cpp
    src/features/crafting/data/output_capacity.cpp)
target_link_libraries(aoc_crafting_rewards PUBLIC aoc_items)
target_include_directories(aoc_crafting_rewards PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_features(aoc_crafting_rewards PUBLIC cxx_std_20)

# aoc_devtools is defined by modules/management when present (above); absent in a pure public-core build.

# The world's runtime data layers and the WorldDataLayers open that activates
# them for a client (src/world/data_layers.h, src/net/emitters/
# world_data_layers_emitter.h; docs/world-data-layers.md) -- a static library
# for the same reason as the two above. The emitter frames its open through
# NpcEmitter::open_fragments, which aoc_server compiles itself; a test linking
# this library compiles those sources too.
add_library(aoc_world_data_layers STATIC
    src/world/data_layers.cpp
    src/net/emitters/world_data_layers_emitter.cpp
)
target_include_directories(aoc_world_data_layers PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(aoc_world_data_layers PUBLIC spdlog::spdlog nlohmann_json::nlohmann_json aoc_emit_codecs)
target_compile_features(aoc_world_data_layers PUBLIC cxx_std_20)

# A node's buildings and Landscape_Platforms level instance
# (src/features/nodes/data/node_layout_catalog.h, src/features/nodes/wire/node_layout_emitter.h,
# src/features/nodes/net/node_layout_replicators.h): the selection rule over
# design/{node-layouts,node-asset-sets,node-asset-definitions,
# building-node-asset-sets,zois,expansions,buildings,
# service-building-plots}.json (all eight required to load anything), plus
# resource-costs.json/commodity-defs.json/biome-recipe-modifications.json -- the
# purchase costs and which benches list a biome's gear, tolerant of being absent
# (protocol notes "Costs") -- all eleven in AOC_DESIGN_RECORDS below, the
# NodeLayoutReplicator open built from it, and the per-connection component
# that opens/closes/reopens one for every node on the map -- a static
# library for the same reason as aoc_world_data_layers above it.
# aoc_connection: node_layout_replicators.cpp needs ClientState/ClientTable.
# The emitter frames its open through NpcEmitter::open_fragments, which
# aoc_server compiles itself; a test linking this library compiles those
# sources too.
add_library(aoc_node_layouts STATIC
    src/world/city_node_catalog.cpp
    src/world/name_match.cpp
    src/world/standing_spots.cpp
    src/features/nodes/data/node_layout_catalog.cpp
    src/features/nodes/data/node_foliage_catalog.cpp
    src/features/nodes/data/node_level_names.cpp
    # Which Landscape_Platforms level a typed node's roads stand on (world/road_network.h, docs/mounts.md "Roads").
    src/features/nodes/data/node_road_platforms.cpp
    src/features/plots/data/plot_population_catalog.cpp
    src/features/nodes/wire/node_layout_emitter.cpp
    src/features/nodes/net/node_layout_replicators.cpp
    src/features/nodes/net/town_navmesh.cpp
    src/features/plots/net/node_plots.cpp
    src/features/plots/net/node_plot_commands.cpp
    src/features/plots/net/plot_actors.cpp
    # Which plot stations are the starting places' own (GameServer::starting_place_station_filter, #1524).
    src/features/plots/net/own_stations.cpp
    src/features/plots/net/construction_delivery.cpp
    src/features/citizenship/wire/citizenship_rpc_codec.cpp
    src/features/citizenship/data/citizenship_rules.cpp
    src/features/citizenship/net/citizenship_service.cpp
    src/features/nodes/wire/citizenship_window_codec.cpp
    src/features/nodes/wire/node_inventory_codec.cpp
    src/features/nodes/wire/node_layout_codec.cpp
    src/features/nodes/wire/node_summary_codec.cpp
    src/features/nodes/wire/siege_summary_codec.cpp
    src/features/nodes/wire/node_table_codec.cpp
    src/features/nodes/wire/node_tax_codec.cpp
    src/features/nodes/wire/buy_order_codec.cpp
    src/features/nodes/data/buy_order_catalog.cpp
    src/features/nodes/data/buy_order_warehouse.cpp
    src/features/nodes/storage/buy_order_store.cpp
    src/features/nodes/net/buy_orders.cpp
    # The settlement player marketplace (docs/marketplace.md): the window the Marketplace Manager opens on F.
    src/features/marketplace/wire/marketplace_codec.cpp
    src/features/marketplace/dev/marketplace_dev_command.cpp
    src/features/marketplace/net/marketplace.cpp
    src/features/marketplace/net/marketplace_adoption.cpp
    src/features/marketplace/net/marketplace_plan.cpp
    src/features/marketplace/net/marketplace_worker.cpp
    src/features/marketplace/net/marketplace_write.cpp
    src/features/marketplace/data/marketplace_manager.cpp
    src/features/marketplace/data/marketplace_pricing.cpp
    src/features/marketplace/storage/marketplace_store.cpp
    src/features/marketplace/storage/marketplace_store_reads.cpp
    # Retail in-game mail (docs/mail.md): the mailbox, the inbox, the claims, the marketplace's proceeds and returns.
    src/features/mail/wire/mail_codec.cpp
    src/features/mail/storage/mail_store.cpp
    src/features/mail/net/mail.cpp
    src/features/nodes/net/node_levels.cpp
    src/features/nodes/net/node_level_service.cpp
    src/features/nodes/net/node_mayor_service.cpp
    src/features/nodes/data/node_roles_projection.cpp
    # Mayoral elections (docs/mayor-elections.md): the rules and calendar, the 397 / 763 codec and the cycle.
    src/features/elections/data/election_rules.cpp
    src/features/elections/wire/mayor_election_rpc_codec.cpp
    src/features/elections/net/mayor_elections.cpp
    src/features/elections/storage/mayor_election_store.cpp
    src/features/nodes/data/node_settings.cpp
    # Retail's vassalship (protocol notes "Vassalship"): the rules, the borders, the links and node.node_vassals.
    src/features/nodes/data/node_vassalship.cpp
    src/features/nodes/storage/node_vassal_store.cpp
    src/features/nodes/net/node_taxes.cpp
    src/features/nodes/data/node_tax_table.cpp
    src/features/nodes/storage/node_tax_store.cpp
    # Weekly building maintenance (docs/settlement-building-boons.md "Maintenance"): the schedule and the bill, the job, node.maintenance_charges.
    src/features/nodes/data/node_maintenance.cpp
    src/features/nodes/net/node_maintenance.cpp
    src/features/nodes/storage/node_maintenance_store.cpp
    src/features/nodes/storage/mayor_message_store.cpp
    src/features/nodes/storage/node_experience_store.cpp
    src/features/nodes/wire/mayor_message_codec.cpp
    src/features/nodes/net/mayor_messages.cpp
    src/features/nodes/wire/node_reputation_codec.cpp
    src/features/nodes/net/node_reputations.cpp
    src/features/nodes/data/node_relic_catalog.cpp
    src/features/nodes/data/node_relic_state.cpp
    src/features/nodes/storage/node_relic_store.cpp
    src/features/nodes/net/node_relics.cpp
    src/features/nodes/net/node_relic_delivery.cpp
    src/features/nodes/wire/relic_toast_codec.cpp
    src/features/nodes/net/relic_world_spawns.cpp
    src/features/commissions/data/mayor_commission_catalog.cpp
    src/features/commissions/data/mayor_node_reward_catalog.cpp
    src/features/nodes/data/building_node_mods.cpp
    src/features/nodes/data/settlement_boons.cpp
    src/features/nodes/data/caravan_node_boons.cpp
    src/features/nodes/net/settlement_generation.cpp
    src/features/commissions/data/node_board_offers.cpp
    src/features/commissions/wire/mayor_commission_codec.cpp
    src/features/commissions/wire/quest_limit_callout.cpp
    src/features/commissions/net/mayor_commissions.cpp
    src/features/commissions/net/mayor_node_boons.cpp
    src/features/commissions/net/commission_quest_blocks.cpp
    src/features/commissions/net/commission_progress.cpp
    src/features/commissions/net/gm_board_accept.cpp
    src/features/commissions/storage/mayor_commission_store.cpp
    src/features/plots/wire/node_plot_rpc_codec.cpp
    src/features/plots/wire/construction_codec.cpp
    src/features/plots/storage/node_plot_store.cpp
    src/features/plots/data/plots_tuning.cpp
    src/features/crafting/data/crafting_recipe_catalog.cpp
    src/features/crafting/data/recipe_items.cpp
    src/features/crafting/wire/craft_item_state_codec.cpp
    src/features/crafting/wire/crafting_station_codec.cpp
    src/features/professions/wire/certification_codec.cpp
    src/features/crafting/storage/processing_job_store.cpp
    src/features/warehouse/data/warehouse_catalog.cpp
    src/features/warehouse/wire/warehouse_rpc_codec.cpp
    src/features/warehouse/wire/warehouse_component_codec.cpp
    src/features/warehouse/storage/warehouse_store.cpp
    src/features/warehouse/net/warehouse_service.cpp
    src/features/guilds/wire/guild_rpc_codec.cpp
    src/features/guilds/wire/guild_storage_codec.cpp
    src/features/guilds/data/guild_progression.cpp
    src/features/guilds/net/guild_service.cpp
    src/features/guilds/net/guild_registry.cpp
    src/features/guilds/net/guild_storage_service.cpp
    src/features/guilds/data/guild_storage_catalog.cpp
    src/features/guilds/storage/guild_store.cpp
    src/features/guilds/storage/guild_storage_store.cpp
    src/features/guilds/storage/guild_progress_store.cpp
    src/features/guilds/storage/guild_bank_store.cpp
    src/features/guilds/net/guild_bank_service.cpp
    # The GM item directory (src/features/gm_items): over the item catalog only.
    src/features/gm_items/net/gm_item_service.cpp
    # The freehold estates (src/features/freeholds): the catalog reads design/freehold-estates.json and matches names with
    # name_match.cpp; the owner codec writes its header with node_table_codec.cpp. Both are already here. The owner store
    # (node.freehold_owners, migration 89) pays through WalletStore::adjust, which is inline, so it needs no more than
    # aoc_postgres_connection. The service frames its field with actor_content_block, which aoc_server and each test compile
    # themselves (as NodeLevelService's tests do), and writes an owner's guid with CharacterGuidCodec, in aoc_emit_codecs.
    # The layout (freehold_layout.cpp) is the Blueprints' offsets and the turn by a yaw: geometry, it needs nothing. The purchase
    # dialogue (freehold_purchase_dialogue.cpp) reads the dialogue catalog, a header over nlohmann_json and the dialogue codec. The
    # plant catalog (freehold_plant_catalog.cpp) reads design/freehold-plantables.json, a file of the estate catalog's kind, and needs
    # nlohmann_json alone. The plant rules (freehold_plant_rules.cpp) are the estate catalog, the layout and sums: nothing more. The
    # growth (plant_growth.cpp) reads the gathering records through GatheringCatalog's inline accessors (world/gathering/gathering.h),
    # so it needs that header and no symbol of aoc_gathering. The plant store (freehold_plant_store.cpp, node.freehold_plants,
    # migration 101) asks the plant rules of the estate catalog and the plant catalog, and writes through aoc_postgres_connection:
    # it needs no more than the owner store does.
    src/features/client_mod/data/recipe_cost_patches.cpp
    src/features/freeholds/data/freehold_estate_catalog.cpp
    src/features/freeholds/data/freehold_mob_clearance.cpp
    src/features/freeholds/data/freehold_plant_catalog.cpp
    src/features/freeholds/data/freehold_layout.cpp
    src/features/freeholds/data/freehold_plant_rules.cpp
    src/features/freeholds/data/plant_growth.cpp
    src/features/freeholds/data/freehold_purchase_dialogue.cpp
    src/features/freeholds/data/freehold_upkeep_settings.cpp
    src/features/freeholds/wire/estate_owner_codec.cpp
    src/features/freeholds/storage/freehold_store.cpp
    src/features/freeholds/storage/freehold_plant_store.cpp
    src/features/freeholds/storage/freehold_upkeep_store.cpp
    src/features/freeholds/net/freehold_service.cpp
    src/features/freeholds/net/freehold_upkeep.cpp
)
target_include_directories(aoc_node_layouts PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(aoc_node_layouts PUBLIC spdlog::spdlog nlohmann_json::nlohmann_json aoc_connection aoc_emit_codecs aoc_chat_commands aoc_postgres_connection aoc_items aoc_abilities aoc_world_data aoc_util aoc_crafting_rewards aoc_client_mod PostgreSQL::PostgreSQL Threads::Threads)
target_link_libraries(aoc_node_layouts PUBLIC aoc_character_persistence aoc_playtime_writer)
target_compile_features(aoc_node_layouts PUBLIC cxx_std_20)

# The trade wagon's wire (src/features/caravans/wire/caravan_open_codec.h; docs/caravans.md M7.1,
# docs/caravans-actor.md section 2): the Caravan_Base_C open -- its export entries, SerializeNewActor and
# twelve blocks -- built from plain values and held bit for bit against design generator by
# test_caravan_open_codec, and the per-connection component that shows the wagons a GM put into the
# world (src/features/caravans/net/caravan_service.h, test_caravan_service). A static library for the
# reason aoc_node_layouts gives above. The service frames an open with NpcEmitter, which aoc_server and
# each test compile themselves (a test linking this library compiles those sources too), so the library is on
# AOC_LIBRARIES_NOT_SELF_CONTAINED below and has no link_check_aoc_caravans; the same members link on
# their own the day those sources are a library's. aoc_connection: the service needs ClientState/ClientTable.
# The crate store (docs/caravans.md M7.3) is two more members: the wire of the window and of a crate's move
# (caravan_cargo_codec, test_caravan_cargo_codec) and the component beside the service that sends it and
# applies the move (caravan_cargo, test_caravan_cargo); aoc_items for the crate on the player's back.
# The Unstuck button (docs/caravans.md M7.7b) is two more: its wire (caravan_unstuck_codec, test_caravan_unstuck_codec) and the component beside
# the service that holds its rules and sends it (caravan_unstuck, test_caravan_unstuck).
# The Caravan Master (docs/caravans.md M7.4) uses the stabled vehicles' wire of aoc_stabled_vehicles, above: lifted from redac's boats lane. Its window
# (slice 1) is one more member: the component (caravan_master, test_caravan_master) beside the service, with a sink of its own.
# A bought caravan is a record on the character (slice 2): the value and the function that mints its parts, which the GM's wagon is minted with too
# (data/stabled_vehicle, test_stabled_vehicle). Its rows are StabledVehicleStore's, a member of aoc_character_persistence (CharacterPersistence reads them at login).
# The deploy item (slice 4) is its wire (caravan_deploy_codec, test_caravan_deploy_codec: the construction pile's open, DeployableFX and SpawnedVehicle; the 286, the 136 and the
# deployable actor's stream are the lifted deployable_codec of aoc_stabled_vehicles), and the component beside the service that uses the item, places it and, 118 s later, has the
# wagon stand (caravan_deploy, test_caravan_deploy), with a sink of its own.
# Pack Crates (slice 5 part 2) is one more member: the component beside the Caravan Master that moves a crate between a warehouse's crate tab and a stabled caravan's store in one
# transaction (crate_packing, test_crate_packing), with a sink of its own -- and a crate on the back dragged into a stabled caravan's box and out of it. What a store allows is one more: the
# questions the wagon's window and Pack Crates both ask of a store and of the back (crate_rules, test_crate_rules).
# Collect Cargo (M7.3) is two more members: its wire (caravan_collect_codec, test_caravan_collect_codec: the list of the crates near the wagon and the pick) and the component beside the service that holds its
# rules and sends it (caravan_collect, test_caravan_collect), with a sink of its own.
# Turn In (M7.6) is four more: the nodes that take a caravan back (data/node_turn_in, test_node_turn_in), its wire (caravan_turn_in_codec, test_caravan_turn_in_codec), the transaction that stables the vehicle
# (StabledVehicleStore::turn_in, test_vehicle_turn_in) and the component beside the service that holds its rules and the owner's messages (caravan_turn_in, test_caravan_turn_in), with a sink of its own.
add_library(aoc_caravans STATIC
    src/features/caravans/data/stabled_vehicle.cpp
    src/features/caravans/data/node_turn_in.cpp
    src/features/caravans/wire/caravan_open_codec.cpp
    src/features/caravans/wire/caravan_ride_codec.cpp
    src/features/caravans/wire/caravan_conversion_codec.cpp
    src/features/caravans/wire/caravan_boost_codec.cpp
    src/features/caravans/wire/caravan_cargo_codec.cpp
    src/features/caravans/wire/caravan_unstuck_codec.cpp
    src/features/caravans/wire/caravan_deploy_codec.cpp
    src/features/caravans/wire/caravan_collect_codec.cpp
    src/features/caravans/wire/caravan_turn_in_codec.cpp
    src/features/caravans/wire/caravan_event_codec.cpp
    src/features/caravans/wire/caravan_death_codec.cpp
    src/features/caravans/net/caravan_util.cpp
    src/features/caravans/net/caravan_placement.cpp
    src/features/caravans/net/caravan_drive.cpp
    src/features/caravans/net/caravan_cargo.cpp
    src/features/caravans/net/caravan_unstuck.cpp
    src/features/caravans/net/caravan_collect.cpp
    src/features/caravans/net/caravan_turn_in.cpp
    src/features/caravans/net/caravan_damage.cpp
    src/features/caravans/net/wagon_cargo_drop.cpp
    src/features/caravans/net/caravan_event.cpp
    src/features/nodes/net/relic_caravan_eligibility.cpp
    src/features/caravans/net/caravan_relic_recovery.cpp
    src/features/caravans/net/caravan_service.cpp
    src/features/caravans/net/caravan_master.cpp
    src/features/caravans/net/caravan_deploy.cpp
    src/features/caravans/net/caravan_restore.cpp
    src/features/caravans/net/crate_back_move.cpp
    src/features/caravans/net/crate_packing.cpp
    src/features/caravans/net/crate_rules.cpp
)
target_include_directories(aoc_caravans PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
# aoc_abilities: CaravanDamage::side puts the wagon's alignments on a RelationshipSide with aoc::pvp::add_alignment (features/pvp/data/pair_relationship.cpp), as the server's pair_permissions does for a character.
target_link_libraries(aoc_caravans PUBLIC spdlog::spdlog nlohmann_json::nlohmann_json aoc_connection aoc_emit_codecs aoc_mount_link aoc_stabled_vehicles aoc_items aoc_abilities)
target_compile_features(aoc_caravans PUBLIC cxx_std_20)

# Declare aoc_module_migrations early so aoc_postgres_connection can link it; populated by
# aoc_finalize_module_migrations() after every optional module has registered its migrations.
aoc_init_module_migrations()

add_library(aoc_postgres_connection STATIC
    src/storage/postgres/connection.cpp
    src/storage/postgres/wait_ledger.cpp
    src/storage/postgres/character_store.cpp
    # The bodies PostgresInventoryRepository's header held inline (the statement every save runs) and the save of several
    # owners in one transaction. Every target that builds the class links this archive for Database already, and the member
    # needs nothing beyond header-only items code, so the library stays linkable on its own (link_check_aoc_postgres_connection).
    src/storage/postgres/inventory_repository.cpp
    # The commit gate (audit ECON-02) the inventory's save and a loot pile's save both take: one advisory-lock statement pair, a prefix per user.
    src/storage/postgres/commit_gate.cpp
)
target_include_directories(aoc_postgres_connection PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
# aoc_module_migrations: the generated definition of registered_module_migrations() (every linked module's migrations, or none in a public build),
# which schema.h's migrations() calls. Every target that applies the schema links this library for Database, and module migrations stay small
# header-only archives so linking them here never pulls module runtime code or creates a cycle with aoc_postgres_connection.
target_link_libraries(aoc_postgres_connection PUBLIC spdlog::spdlog PostgreSQL::PostgreSQL aoc_module_migrations)
target_compile_features(aoc_postgres_connection PUBLIC cxx_std_20)

add_library(aoc_chat_commands STATIC
    src/net/chat_commands.cpp
    src/net/console/command_line.cpp
)
target_include_directories(aoc_chat_commands PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_features(aoc_chat_commands PUBLIC cxx_std_20)

add_library(aoc_character_edits STATIC
    src/net/world_state/character_edit_inbox.cpp
)
target_include_directories(aoc_character_edits PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(aoc_character_edits PUBLIC spdlog::spdlog nlohmann_json::nlohmann_json aoc_util)
target_compile_features(aoc_character_edits PUBLIC cxx_std_20)

add_library(aoc_net_guids STATIC
    src/protocol/net_guid_allocator.cpp
    src/net/bootstrap/netguid_allocator.cpp
    src/net/bootstrap/character_profile.cpp
)
target_include_directories(aoc_net_guids PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(aoc_net_guids PUBLIC spdlog::spdlog nlohmann_json::nlohmann_json aoc_util)
target_compile_features(aoc_net_guids PUBLIC cxx_std_20)

add_library(aoc_replay_data STATIC
    src/net/replay_data.cpp
)
target_include_directories(aoc_replay_data PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(aoc_replay_data PUBLIC spdlog::spdlog nlohmann_json::nlohmann_json)
target_compile_features(aoc_replay_data PUBLIC cxx_std_20)

add_library(aoc_config STATIC
    src/config/dev_settings.cpp
    src/util/proxy_logger.cpp
    src/util/runtime_paths.cpp
)
target_include_directories(aoc_config PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
# proxy_logger.h names ics_common::MessageWrapper and includes the generated
# ics_common.pb.h and ics_xclient.pb.h: the generated headers' directory and
# the step that writes them come with ics_protos, and the library says so
# because its own header exposes protobuf types (CI's first build of
# proxy_logger.cpp as a library source failed with "ics_common.pb.h: No such
# file or directory").
target_link_libraries(aoc_config PUBLIC spdlog::spdlog nlohmann_json::nlohmann_json ics_protos)
target_compile_features(aoc_config PUBLIC cxx_std_20)

add_library(aoc_items STATIC
    src/features/inventory/net/carried_crate_drop.cpp
    src/features/inventory/net/carried_crate_transfer.cpp
    src/items/item_definition_catalog.cpp
    src/items/inventory_session.cpp
    src/items/appearance_rules.cpp
    src/items/stack_size_rule.cpp
    src/items/design_catalogs.cpp
    # The one rule of a record that is not Tradeable (items/tradeable.h): the player trade settle and the marketplace listing ask it.
    src/items/tradeable.cpp
    src/items/equipment_service.cpp
    src/items/store_refusal.cpp
    src/features/nodes/net/relic_pedestal_exchange.cpp
    src/features/nodes/net/relic_inventory_deposit.cpp
    src/items/inventory.cpp
    src/items/item_creation_rules.cpp
    # An ItemInstance as the JSON a store keeps it as: a ship's parts (migration 57) and a killed player's pile items (migration 133).
    src/items/item_instance_json.cpp
    src/items/items_tuning.cpp
    src/items/resource_bag_layout.cpp
    src/items/starting_equipment_json.cpp
    src/items/durability.cpp
    src/items/gathering_tools.cpp
    src/items/set_bonus_catalog.cpp
    # The record of what the sides of a trade are to become (items/staging_inventory_repository.h). It saves nothing, so it
    # needs the inventory interface and no database.
    src/items/staging_inventory_repository.cpp
    # A loot table's Player_ObjectiveStateEquals, read once for creature loot and gathering rolls (items/loot_objective_state.h).
    src/items/loot_objective_state.cpp
    # Sub-table branch filter for the beast generic-gear/recipe gate (items/creature_gear_gate.h).
    src/items/creature_gear_gate.cpp
)
target_include_directories(aoc_items PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(aoc_items PUBLIC spdlog::spdlog nlohmann_json::nlohmann_json)
target_compile_features(aoc_items PUBLIC cxx_std_20)

add_library(aoc_emit_codecs STATIC
    src/protocol/emit/guid_hex.cpp
    src/protocol/emit/home_attunement_codec.cpp
    src/protocol/emit/respawn_choices_codec.cpp
    src/protocol/emit/chat_message_codec.cpp
    src/protocol/emit/loot_pile_codec.cpp
    src/protocol/emit/item_storage_event_codec.cpp
    src/protocol/emit/crowd_control_state_codec.cpp
    src/protocol/emit/floating_text_codec.cpp
    src/protocol/emit/interactable_channel_codec.cpp
    src/protocol/emit/gathering/foliage_state_ifa_codec.cpp
    src/protocol/emit/rpc_parameters.cpp
    src/protocol/emit/actionbar_codec.cpp
    src/protocol/emit/runtime_tax_details.cpp
    src/protocol/emit/ability_trigger_codec.cpp
    src/protocol/emit/trigger_aim_parser.cpp
    src/protocol/emit/item_storage_codec.cpp
    src/protocol/emit/schema_value.cpp
    src/protocol/emit/callout_queue_codec.cpp
    src/protocol/emit/resource_storage_replication_codec.cpp
    src/protocol/emit/character_customization_codec.cpp
    src/protocol/emit/alignment_codec.cpp
    # PlayerBody (compiled into many targets) writes another player's GuildName with it.
    src/features/guilds/wire/guild_data_codec.cpp
    src/protocol/wire/level_visibility.cpp
    src/protocol/emit/component_block.cpp
    src/protocol/emit/character_info_codec.cpp
    src/protocol/emit/character_list_equipment_codec.cpp
    src/protocol/emit/protobuf_wire.cpp
    src/protocol/emit/storage_event_replies.cpp
    src/protocol/wire/stat_int32_delta.cpp
    src/protocol/bunch_builder.cpp
    src/protocol/emit/appearance_replication_codec.cpp
    src/protocol/emit/bunch_writer.cpp
    src/protocol/emit/package_map_exporter.cpp
    src/protocol/emit/callout_codec.cpp
    src/protocol/emit/character_guid_codec.cpp
    src/protocol/emit/combat_info_codec.cpp
    src/protocol/emit/cooldown_codec.cpp
    src/protocol/emit/end_ability_codec.cpp
    src/protocol/emit/experience_replication_codec.cpp
    src/protocol/emit/gathering/foliage_gathering_codec.cpp
    src/protocol/emit/gathering/gatherable_actor_codec.cpp
    src/protocol/emit/gm_give_item_codec.cpp
    src/protocol/emit/guid_bool_map_codec.cpp
    src/protocol/emit/held_items_replication_codec.cpp
    src/protocol/emit/intrepid_netguid.cpp
    src/protocol/emit/item_activation_codec.cpp
    src/protocol/emit/item_instance_codec.cpp
    src/protocol/emit/move_response_codec.cpp
    src/protocol/emit/actor_content_block.cpp
    src/protocol/emit/mount_move_ack_codec.cpp
    src/protocol/emit/npc_appearance_codec.cpp
    src/protocol/emit/owner_info_codec.cpp
    src/protocol/emit/npc_interact_info_codec.cpp
    src/protocol/emit/quest_codec.cpp
    src/protocol/emit/rep_root_motion_codec.cpp
    src/protocol/emit/skill_purchase_codec.cpp
    src/protocol/emit/skill_replication_codec.cpp
    src/protocol/wire/packet_reader.cpp
    src/protocol/wire/ue5_primitives.cpp
    src/protocol/emit/world_clock_codec.cpp
    src/protocol/emit/game_time_codec.cpp
    src/protocol/emit/active_target_codec.cpp
    src/protocol/wire/client_restart.cpp
    src/net/durability_wire.cpp
)
target_include_directories(aoc_emit_codecs PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(aoc_emit_codecs PUBLIC spdlog::spdlog nlohmann_json::nlohmann_json)
target_compile_features(aoc_emit_codecs PUBLIC cxx_std_20)
target_link_libraries(aoc_emit_codecs PUBLIC aoc_items)

add_library(aoc_world_data STATIC
    src/world/story_quest_catalog.cpp
    src/world/story_quest_state.cpp
    src/world/treasure_maps.cpp
    src/world/secondary_landscapes.cpp
    src/world/terrain_heights.cpp
    src/world/terrain_holes.cpp
    # Where a body can walk: the navmesh, read a region at a time (docs/navmesh.md).
    src/world/nav_mesh.cpp
    src/world/nav_towns.cpp
    # A region's file read on a thread of its own before a walker reaches it (docs/navmesh.md, "Read ahead").
    src/world/nav_read_ahead.cpp
    # The structures on the landscape and the ground the two make (docs/structure-collision.md).
    src/world/structure_collision.cpp
    src/world/world_ground.cpp
    # Ground placement and CharacterMesh0 attachment policy for lingering ability zones.
    src/world/lingering_zone_placement.cpp
    # A creature on that ground: its spawn's floor and every step of its walks (world/creature_ground.h).
    src/world/creature_ground.cpp
    # Whether a wander's leg can be walked: the navmesh's ray, else a dry run over the walker's own step (#46).
    src/world/ambient_ground_check.cpp
    # The MoveSpeedMult its path check strides at, kept for a creature's stat inputs, not its guid (#46).
    src/world/move_speed_memo.cpp
    # The node towns' own landscapes point by point (world/platform_heights.h, docs/terrain-heights.md).
    src/world/platform_heights.cpp
    # The roads a mount's road buff is judged on: the files, the splines and the rule (docs/mounts.md "Roads").
    src/world/road_network.cpp
    # The road under a wagon: Caravan_MoveSpeedRoadMod and the Road_Tn_Speed_Caravan it shows (docs/mounts.md "Roads: caravans").
    src/features/roads/caravan_road.cpp
    # A player arriving at an Emberspring, on that ground (world/emberspring_ground.h).
    src/world/emberspring_ground.cpp
    # Whether one character sees another over that ground (world/line_of_sight.h, docs/creature-ai.md).
    src/world/line_of_sight.cpp
    src/world/leveling_types.cpp
    src/world/monster_population.cpp
    src/world/dynamic_level.cpp
    # How much of a region stands (world/population_density.h, config/population-density.json).
    src/world/population_density.cpp
    # Reads the collision round the players ahead of their creatures (world/ground_warmer.h).
    src/world/ground_warmer.cpp
    src/world/population_gates.cpp
    # The world population's slots a live world event stands its own creatures on (world/population_event_holds.h, #1352).
    src/world/population_event_holds.cpp
    # The waypoint a patrol heads for next (world/patrol_route.h).
    src/world/patrol_route.cpp
    # The node layouts' own population and its gates, as the server takes them in (world/node_layout_population.h).
    src/world/node_layout_population.cpp
    # Protects covered SnapToGround placements under low roofs/canopies from client roof-snapping (#1935).
    src/world/covered_spawn_policy.cpp
    # Caps ungated settlement-layout wildlife overlapping higher-level town citizens (#1925).
    src/world/settlement_wildlife_gate.cpp
    # Normalizes overlapping New Aela Sephillion tier filters and gates ungated Ashen Haunts (#1938).
    src/world/sephillion_gate_policy.cpp
    src/world/leash_return_policy.cpp
    src/world/gathering/active_gatherable_views.cpp
    src/world/gathering/materialization_spatial_index.cpp
    src/world/population_relevancy_index.cpp
    src/world/hate_reverse_index.cpp
    src/world/npc_stats.cpp
    src/world/npc_appearance_catalog.cpp
    # A character's race and gender, parsed from the names Blueprints and the generators write (world/race_gender.h).
    src/world/race_gender.cpp
    src/world/move_speed_mult.cpp
    src/world/attribute_modifiers.cpp
    src/world/experience.cpp
    src/world/adventuring_experience.cpp
    src/features/professions/data/certification_rules.cpp
    src/features/combat/data/experience_debt.cpp
    src/features/combat/data/npc_effect_stats.cpp
    src/features/combat/data/projectile_force_snapshot.cpp
    src/world/loot_pile.cpp
    src/world/character_rules.cpp
    # Character's native scope methods share the existing world-domain link.
    # Keep them available to every Character user, including nonserver tests.
    src/features/combat/data/character_native_death.cpp
    # Each creature class's StateTree combat plan and the aggro level curve
    # (design/creature-ai-records.json, docs/creature-ai.md).
    src/world/creature_ai_records.cpp
    # What a creature does out of combat: the placement's plan, the wander rule and its service
    # (design/population-ambient.json, docs/creature-ambient-walk.md).
    src/world/ambient_walk.cpp
    src/world/npc_walk_speed.cpp
    src/world/contender_floor_cache.cpp
    # Which way each placed creature faces and its set's level range
    # (design/population-placements.json, docs/monster-population.md).
    src/world/population_alignments.cpp
    src/world/population_placements.cpp
    # Every point of a species with a huntable variant draws between the two
    # (config/gathering-tuning.json hunting_mix).
    src/world/population_hunting_mix.cpp
    # World.json's slots on a typed node town's own landscape
    # (design/population-platform-ground.json, docs/monster-population.md).
    src/world/population_platform_ground.cpp
    # Whether a creature fights a player who hit it, and why not
    # (docs/creatures-fight-back.md).
    src/world/npc_fight_back.cpp
    # Which selected creature a GM's !slay may kill, and why not (world/npc_slay.h).
    src/world/npc_slay.cpp
    # How much threat a hit or a heal is worth, and the GM's !threat readout
    # (docs/game/threat.md). Here, not in SERVER_SOURCES, because
    # net/effect_engine.cpp calls it and every test that compiles the engine
    # links this library.
    src/world/threat_rules.cpp
    # Which name an NPC's nameplate shows (world/npc_display_name.h). Here, not
    # in SERVER_SOURCES, because net/npc/npc_emitter.cpp calls it and every
    # target that compiles the emitter links this library.
    src/world/npc_display_name.cpp
    # Where a character with no checkpoint begins: the starting area its creation
    # picked and the start it stands at (world/starting_zone_start.h, which
    # GameServer's starting_zone_spawn asks).
    src/world/starting_zone_start.cpp
    # The face a population NPC wears, from where it comes from (world/npc_face.h, docs/npc-interaction-vendor-quest.md).
    src/world/npc_face.cpp
    # The quality of a packed commodity crate: one rule for the starter, node and harbour crates (world/crate_quality.h, docs/trading.md
    # "Where the captures differ from what is built"). station_craft.h and crate_craft.h call it, so what plans a pack links this library.
    src/world/crate_quality.cpp
    # The certificate and tag-cost half of a commodity crate's 943, shared by the starter crate's planner (station_craft.h) and the node and harbour crates'
    # (crate_craft.h): one body, so a rule change is one edit and one object (#1721). What plans a pack links this library.
    src/world/crate_takes.cpp
    # What a commodity crate's Glint fee takes from the bags and gives back (world/glint_fee.h, docs/trading.md "Packing a node's commodity crates").
    # StationCraft::plan_crate calls it, so what plans a pack links this library; it needs aoc_items only (the inventory's bag reads).
    src/world/glint_fee.cpp
    # Whether a character stands in a go-to area (world/goto_arrival.h, which world/story_quest_state.h's
    # arrived asks).
    src/world/goto_arrival.cpp
    # The starting areas' characters: design/starter-npcs.json, the row a population entry stands for, and what dressing
    # it with them gives a placement (world/starter_npc_catalog.h, docs/starter-quests.md).
    src/world/starter_npc_catalog.cpp
    # What a dialogue's end runs: the OnExit actions of the nodes it showed (world/dialogue_exit.h; the rule is ours,
    # approved 2026-10-17, #46 round 4). GameServer::close_dialogue asks it.
    src/world/dialogue_exit.cpp
    # What a loot table may ask of the looter's story quests: an objective in the Active state, and the one name read as
    # its zLegacy twin (world/loot_quest_state.h; approved 2026-10-17, #46 round 4). GameServer binds it for a
    # gathering roll and a creature's loot.
    src/world/loot_quest_state.cpp
    # What a story quest's ActivateSpawns and DeactivateSpawns stand and take away: the quest objects and creatures whose
    # `spawned_by` names the set (world/quest_spawns.h; #46 round 4). GameServer's apply_story_effects drives it.
    src/world/quest_spawns.cpp
    # Whose creature a quest spawn stood: one actor for each owner of a spawn, opened to its owner's connection and met by its
    # owner alone (world/quest_spawn_actors.h; #46 round 5, step 4). GameServer's quest_spawns.inl keeps it.
    src/world/quest_spawn_actors.cpp
    # When a quest object that hands out a quest's item may be used: only while the Collect objective it serves is active
    # (world/quest_object_gate.h; our reading of the quest, #46 round 5, step 7). GameServer's
    # handle_quest_object_interact asks it.
    src/world/quest_object_gate.cpp
    # When a quest object's use ends without its credit: a step away or the client's ServerInterruptChannel, for a channel the row
    # chose (world/quest_object_interrupt.h; the clues' 2 s, docs/crafting.md "The user's choices" 8). GameServer's
    # tick_quest_object_use and its pawn-80 handler ask it.
    src/world/quest_object_interrupt.cpp
    # What a dialogue's AssignAlignment and UnassignAlignment do to the NPC that speaks: the alignments a creature holds once
    # a talk has changed them (world/creature_alignments.h; #46 round 4, step 10). GameServer's apply_story_effects
    # drives it and `player_relationship_of` (npc_attacks.inl) asks it.
    src/world/creature_alignments.cpp
    # The commission boards' catalog (world/commission_catalog.h) and a character's commissions (world/commission_state.h): what it
    # accepted at a board, how far each objective is, and how each goes on the wire. Here, not in SERVER_SOURCES, because
    # aoc_node_layouts (commission_quest_blocks, commission_progress, plot_actors), DesignLibrary, GameServer, the quest store and the
    # story quests' inline code call them, and CommissionBook::arriving asks goto_arrival.cpp above.
    src/world/commission_catalog.cpp
    # The points of a multi-step go-to commission and the map circles every commission row writes (world/commission_steps.h);
    # commission_catalog.cpp reads a row's "steps" and its circles through it.
    src/world/commission_steps.cpp
    src/world/commission_state.cpp
    # The reagent and equipment vendors' catalog (world/vendor_catalog.h, docs/trading.md "Vendors"): its load, merge, the price rule and
    # the 205's unavailable lists. Here, not in SERVER_SOURCES, because DesignLibrary loads it, GameServer's vendor handlers and every
    # test that includes the header call it, and all of them link this library.
    src/world/vendor_catalog.cpp
    src/world/baghorn_husbandry_gate.cpp
)
target_include_directories(aoc_world_data PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(aoc_world_data PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(aoc_world_data PUBLIC spdlog::spdlog nlohmann_json::nlohmann_json)
target_compile_features(aoc_world_data PUBLIC cxx_std_20)
# aoc_util: splitmix64, which npc_face.cpp mixes a spawn's key with.
target_link_libraries(aoc_world_data PUBLIC aoc_abilities aoc_emit_codecs aoc_items aoc_util Threads::Threads)
# Detour (third_party/recastnavigation/Detour, recastnavigation v1.6.0, zlib licence -- the same release as vcpkg's
# port), vendored to build it with 64-bit polygon references (DT_POLYREF64): the port builds 32-bit ones, which name at
# most ~4M polygons in one navmesh and 512 a tile in the 2 km test square; the whole of Verra holds tens of millions.
# Tiles built for one width cannot be read by the other, so every user of Detour agrees on the define (PUBLIC). Only
# world/nav_mesh.cpp and world/nav_build.cpp see Detour's types (nav_mesh.h names none), so aoc_world_data takes it
# PRIVATE: the rest of the server never compiles against Detour's headers.
add_library(aoc_detour STATIC
    third_party/recastnavigation/Detour/Source/DetourAlloc.cpp
    third_party/recastnavigation/Detour/Source/DetourAssert.cpp
    third_party/recastnavigation/Detour/Source/DetourCommon.cpp
    third_party/recastnavigation/Detour/Source/DetourNavMesh.cpp
    third_party/recastnavigation/Detour/Source/DetourNavMeshBuilder.cpp
    third_party/recastnavigation/Detour/Source/DetourNavMeshQuery.cpp
    third_party/recastnavigation/Detour/Source/DetourNode.cpp)
target_include_directories(aoc_detour SYSTEM BEFORE PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/third_party/recastnavigation/Detour/Include)
target_compile_definitions(aoc_detour PUBLIC DT_POLYREF64=1)
target_link_libraries(aoc_world_data PRIVATE aoc_detour)

# WorldState (net/world_state/world_state.h): the live characters of the server, their vitals, effects and experience.
# A library of its own because members of aoc_connection (connection_teardown.cpp), aoc_player_life
# (character_effect_world.cpp) and aoc_character_persistence (character_persistence.cpp, character_equipment_sync.cpp)
# call it: while it was compiled only into aoc_server_core, those members could leave their archive with nothing to
# resolve their WorldState calls. A mold link of the -O2 ASan tree took them for a weak std::string member and failed on
# test_sc_bunch_parser, test_bit_copy and test_generated_bunch_frame (#1429). Tests that compile world_state.cpp
# themselves still may: their own object answers every symbol before the archive is searched.
add_library(aoc_world_state STATIC src/net/world_state/world_state.cpp)
target_include_directories(aoc_world_state PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(aoc_world_state PUBLIC aoc_world_data aoc_abilities)
target_compile_features(aoc_world_state PUBLIC cxx_std_20)

# The navmesh builder (Recast): offline only, for tools/navbuild and the tests; the server reads what it writes.
add_library(aoc_nav_build STATIC src/world/nav_build.cpp)
target_link_libraries(aoc_nav_build PUBLIC aoc_world_data RecastNavigation::Recast aoc_detour)
add_executable(aoc_navbuild tools/navbuild/navbuild.cpp src/world/city_node_catalog.cpp src/world/name_match.cpp)
target_link_libraries(aoc_navbuild PRIVATE aoc_nav_build)
add_executable(aoc_town_plan tools/navbuild/town_plan.cpp)
target_link_libraries(aoc_town_plan PRIVATE aoc_node_layouts aoc_world_data)
add_executable(test_nav_towns src/tests/test_nav_towns.cpp)
target_link_libraries(test_nav_towns PRIVATE aoc_nav_build aoc_node_layouts)
add_test(NAME test_nav_towns COMMAND test_nav_towns)
add_executable(test_nav_mesh src/tests/test_nav_mesh.cpp)
target_link_libraries(test_nav_mesh PRIVATE aoc_nav_build)
add_test(NAME test_nav_mesh COMMAND test_nav_mesh)
add_executable(test_nav_read_ahead src/tests/test_nav_read_ahead.cpp)
target_link_libraries(test_nav_read_ahead PRIVATE aoc_world_data Threads::Threads)
add_executable(test_nav_mesh_retry src/tests/test_nav_mesh_retry.cpp)
target_link_libraries(test_nav_mesh_retry PRIVATE aoc_nav_build)
add_executable(test_nav_file_validation src/tests/test_nav_file_validation.cpp)
target_link_libraries(test_nav_file_validation PRIVATE aoc_world_data aoc_detour)

add_library(aoc_player_life STATIC
    src/net/character/player_respawn.cpp
    src/net/character/player_death.cpp
    src/net/character/player_teleport.cpp
    # A lock's walk hold and the release it owes: the Release stage of player_teleport.cpp, on its own (net/character/walk_hold.h).
    src/net/character/walk_hold.cpp
    src/net/character/character_effect_world.cpp
    src/net/character/character_replicator.cpp
    src/net/character/character_state_sync_gate.cpp
    src/net/character/granted_passives.cpp
    src/net/character/stat_granted_effects.cpp
    src/net/character/mount_interaction.cpp
    # Where a slot goes on the action bar: the free-slot walk of an automatic skill and the Drop Crate button's place
    # (net/character/actionbar_placement.h). GameServer::hotbar_slot_for calls it.
    src/net/character/actionbar_placement.cpp
    src/features/actionbar/net/actionbar_updates.cpp
)
target_include_directories(aoc_player_life PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(aoc_player_life PUBLIC aoc_embersprings)
target_compile_features(aoc_player_life PUBLIC cxx_std_20)
target_link_libraries(aoc_player_life PUBLIC aoc_emit_codecs)
# character_effect_world.cpp reads and changes the characters' state through WorldState (#1429).
target_link_libraries(aoc_player_life PUBLIC aoc_world_state)

add_library(aoc_population_channels STATIC
    src/net/npc/attached_character_service.cpp
    src/net/npc/population_channels.cpp
    src/net/npc/monster_spawn_module.cpp
    src/net/npc/npc_roster_file.cpp
    src/net/npc/npc_roster_rules.cpp
)
target_include_directories(aoc_population_channels PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(aoc_population_channels PUBLIC spdlog::spdlog nlohmann_json::nlohmann_json)
target_compile_features(aoc_population_channels PUBLIC cxx_std_20)
target_link_libraries(aoc_population_channels PUBLIC aoc_config aoc_world_data)

# The position writer: the game thread's latest position per character, stored by a thread of its own in one statement
# (docs/persistence.md "Positions"). Needs the Postgres connection and nothing of the game.
add_library(aoc_position_writer STATIC src/net/character/position_writer.cpp)
target_include_directories(aoc_position_writer PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(aoc_position_writer PUBLIC spdlog::spdlog aoc_postgres_connection Threads::Threads)
target_compile_features(aoc_position_writer PUBLIC cxx_std_20)

# The playtime writer: moves player.playtime_touch heartbeats off the combat thread onto a dedicated background thread
# (migration 81, docs/accounts.md "Playtime"). Self-contained over aoc_postgres_connection.
add_library(aoc_playtime_writer STATIC
    src/features/players/storage/playtime_store.cpp
    src/features/players/storage/playtime_writer.cpp
)
target_include_directories(aoc_playtime_writer PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(aoc_playtime_writer PUBLIC spdlog::spdlog aoc_postgres_connection Threads::Threads)
target_compile_features(aoc_playtime_writer PUBLIC cxx_std_20)

# Optional drop-log seam: when modules/management is present it defines aoc_drop_log; standalone core links no_drop_log.cpp.
if(NOT TARGET aoc_drop_log)
    add_library(aoc_drop_log STATIC
        src/features/drop_log/data/drop_event.cpp
        src/features/drop_log/net/no_drop_log.cpp)
    target_include_directories(aoc_drop_log PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(aoc_drop_log PUBLIC aoc_items)
    target_compile_features(aoc_drop_log PUBLIC cxx_std_20)
endif()

# Optional telemetry seam: when modules/anticheat is present it defines aoc_telemetry; standalone core links no_telemetry.cpp.
if(NOT TARGET aoc_telemetry)
    add_library(aoc_telemetry STATIC
        src/features/telemetry/data/telemetry_event.cpp
        src/features/telemetry/net/no_telemetry.cpp)
    target_include_directories(aoc_telemetry PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_compile_features(aoc_telemetry PUBLIC cxx_std_20)
endif()

add_library(aoc_character_persistence STATIC
    src/net/character/character_persistence.cpp
    src/features/caravans/storage/stabled_vehicle_store.cpp
    src/storage/postgres/stabled_ship_store.cpp
    src/net/world_state/character_customization_source.cpp
    src/features/players/net/character_profile.cpp
    src/storage/postgres/loot_pile_store.cpp
    src/storage/postgres/ground_crate_store.cpp
    src/net/character/character_actionbar_store.cpp
    src/net/world_state/character_equipment_sync.cpp
)
target_include_directories(aoc_character_persistence PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(aoc_character_persistence PUBLIC spdlog::spdlog nlohmann_json::nlohmann_json PostgreSQL::PostgreSQL)
target_compile_features(aoc_character_persistence PUBLIC cxx_std_20)
target_link_libraries(aoc_character_persistence PUBLIC aoc_items aoc_postgres_connection)
# character_persistence.cpp and character_equipment_sync.cpp load into and save out of WorldState (#1429).
target_link_libraries(aoc_character_persistence PUBLIC aoc_world_state)

# #356 treasure maps: reward roll (items/treasure_loot.cpp) and the atomic inventory/quest/pile
# persistence (features/quests/treasure_map_persistence.cpp). The rules component is in aoc_world_data.
add_library(aoc_treasure_maps STATIC
    src/items/treasure_loot.cpp
    src/features/quests/treasure_map_persistence.cpp
)
target_include_directories(aoc_treasure_maps PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_features(aoc_treasure_maps PUBLIC cxx_std_20)
target_link_libraries(aoc_treasure_maps PUBLIC aoc_world_data aoc_items aoc_character_persistence aoc_postgres_connection spdlog::spdlog nlohmann_json::nlohmann_json)

# name_match.cpp is here because embersprings.cpp folds names through it
# (EmberspringSet::matching): a member of this archive that calls fold_name
# needs its definition on every link line that pulls the member, and the
# runner's link of test_ability_refusal_gate did, with no name_match.cpp
# anywhere on it (docs/code-conventions.md, "A library is linkable on its own").
# The boxes a player's move may not enter (world/restricted_volumes.h): header, source and data, linked by the server's movement
# judge and by its own test.
add_library(aoc_restricted_volumes STATIC src/world/restricted_volumes.cpp src/world/volume_hold.cpp)
target_include_directories(aoc_restricted_volumes PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(aoc_restricted_volumes PUBLIC nlohmann_json::nlohmann_json)
target_compile_features(aoc_restricted_volumes PUBLIC cxx_std_20)

add_library(aoc_embersprings STATIC
    src/world/embersprings.cpp
    src/world/corruption_respawns.cpp
    src/world/name_match.cpp
    src/net/character/emberspring_attunement.cpp
)
target_include_directories(aoc_embersprings PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(aoc_embersprings PUBLIC spdlog::spdlog nlohmann_json::nlohmann_json)
target_compile_features(aoc_embersprings PUBLIC cxx_std_20)
target_link_libraries(aoc_embersprings PUBLIC aoc_emit_codecs)

# What a Deconstruction Kit takes apart and gives back, read from design/item-deconstruction.json
# (features/deconstruction/data/deconstruction_catalog.h, docs/item-deconstruction.md), what comes back of it
# (deconstruction_rewards.h), the wire of its two RPCs, 462 and 243 (wire/deconstruction_codec.h) and the service
# that checks a request and stores it (net/deconstruction_service.h). The data members name RewardTableCatalog and
# LootRoller, which are header-only in aoc_items, the item catalog's rarity and quality, which are in aoc_items, and
# CraftingRecipe, a plain struct whose catalog (crafting_recipe_catalog.cpp, in aoc_node_layouts) nothing here calls;
# the codec names ItemInstanceCodec, RpcParameterWriter / Reader and BunchWriter, which aoc_emit_codecs holds and this
# library links, as aoc_stabled_vehicles links it for the same item codec; the service names EquipmentService,
# InventorySession and ItemCreationRules, which are in aoc_items, and reaches the connection, the character and the
# recipes through its sink: nothing else of ours.
add_library(aoc_deconstruction STATIC
    src/features/deconstruction/data/deconstruction_catalog.cpp
    src/features/deconstruction/data/deconstruction_rewards.cpp
    src/features/deconstruction/wire/deconstruction_codec.cpp
    src/features/deconstruction/net/deconstruction_service.cpp)
target_include_directories(aoc_deconstruction PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(aoc_deconstruction PUBLIC aoc_items spdlog::spdlog nlohmann_json::nlohmann_json)
target_compile_features(aoc_deconstruction PUBLIC cxx_std_20)
target_link_libraries(aoc_deconstruction PUBLIC aoc_emit_codecs)
# Every target that compiles src/net/design_library.cpp itself has to link aoc_deconstruction:
# DesignLibrary::deconstruction calls DeconstructionCatalog::load, which only this library holds. A target without it
# fails at the very end of the build, at the link (LNK2019 on MSVC, an undefined reference on GCC): develop's two
# creature audits, which came after this library, were the first. This says so at configure time instead, once every
# target of the file is declared.
function(aoc_check_design_library_links)
    get_property(_targets DIRECTORY PROPERTY BUILDSYSTEM_TARGETS)
    set(_missing)
    foreach(_target IN LISTS _targets)
        get_target_property(_sources ${_target} SOURCES)
        get_target_property(_links ${_target} LINK_LIBRARIES)
        list(FILTER _sources INCLUDE REGEX "(^|/)src/net/design_library\\.cpp$")
        if(_sources AND NOT "aoc_deconstruction" IN_LIST _links)
            list(APPEND _missing ${_target})
        endif()
    endforeach()
    if(_missing)
        list(JOIN _missing ", " _names)
        message(FATAL_ERROR "${_names}: compiles src/net/design_library.cpp without linking aoc_deconstruction, which "
            "holds DeconstructionCatalog::load (DesignLibrary::deconstruction); add it to target_link_libraries")
    endif()
endfunction()
cmake_language(DEFER CALL aoc_check_design_library_links)

# A GM's meshes no creature class wears, the Kraken
# (src/net/emitters/skeletal_mesh_actor_emitter.h,
# src/net/world_state/skeletal_mesh_actors.h; docs/skeletal-mesh-actors.md):
# the engine SkeletalMeshActor's open and the per-connection component that
# opens and closes one -- a static library for the reason aoc_node_layouts
# gives above. aoc_connection: the component needs ClientState/ClientTable.
# The emitter frames its open through NpcEmitter, which aoc_server compiles
# itself; a test linking this library compiles those sources too.
add_library(aoc_mesh_actors STATIC
    src/net/emitters/skeletal_mesh_actor_emitter.cpp
    src/net/world_state/skeletal_mesh_actors.cpp
)
target_include_directories(aoc_mesh_actors PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(aoc_mesh_actors PUBLIC spdlog::spdlog nlohmann_json::nlohmann_json aoc_connection)
target_compile_features(aoc_mesh_actors PUBLIC cxx_std_20)

# Another player's character drawn for the players near it
# (src/features/players/net/remote_players.h; docs/remote-players.md): the
# per-connection component that opens and closes a PlayerPawn and moves it.
# Built like aoc_mesh_actors, above: the open goes through NpcEmitter and
# PlayerBody, which aoc_server compiles itself, and a test linking this
# library compiles those sources too.
# The floor table (design/landscape-floor.json) and its O(1) lookup: no network dependency.
# Also the underwater-breath rules (src/features/players/data/breath.cpp, docs/breath.md), the same kind of
# dependency-free player data, and the consumption rate read off a stat sheet (oxygen_consumption.cpp: the stat headers
# are header-only); the one library keeps them out of a target of their own.
add_library(aoc_landscape_floor STATIC
    src/features/players/data/landscape_floor.cpp
    src/features/players/data/breath.cpp
    src/features/players/data/oxygen_consumption.cpp
    # The world's hit volumes (design/env-hit-volumes.json, docs/env-hit-volumes.md): their boxes and clocks, no stats.
    src/features/players/data/env_hit_volumes.cpp
    src/features/players/data/dev_observer_disguise.cpp
)
target_include_directories(aoc_landscape_floor PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(aoc_landscape_floor PUBLIC nlohmann_json::nlohmann_json)
target_compile_features(aoc_landscape_floor PUBLIC cxx_std_20)

# The breath component (src/features/players/net/breath_service.cpp, docs/breath.md): the rules (breath.cpp, in
# aoc_landscape_floor) and the head-under-water signal run for every character, against a sink for the sends and for
# General_Drowning. It needs nothing of the server: ClientState holds its CharacterBreath, and the sink is the server's side.
# head_under_water.cpp (the movement mode and the position against the world's water) is a member: water_volumes.cpp sits in
# aoc_fishing, which this library links, so aoc_landscape_floor (the breath rules, dependency-free) does not link the fishing catalog.
add_library(aoc_breath_service STATIC
    src/features/players/net/breath_service.cpp
    src/features/players/data/breath_move_selector.cpp
    src/features/players/data/head_under_water.cpp
)
target_include_directories(aoc_breath_service PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(aoc_breath_service PUBLIC aoc_fishing aoc_landscape_floor)
target_compile_features(aoc_breath_service PUBLIC cxx_std_20)

# What a player's death takes from the bags and the pile it leaves (R3-R5 of docs/player-death-ashes.md): a pure plan over the inventory, the dice handed in.
add_library(aoc_death_loss STATIC
    src/features/players/data/death_loss.cpp
)
target_include_directories(aoc_death_loss PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(aoc_death_loss PUBLIC aoc_items aoc_world_data)
target_compile_features(aoc_death_loss PUBLIC cxx_std_20)

# A killed player's ash pile on the wire and in the bags (src/features/players/net/player_pile.h; docs/player-death-ashes.md): what the pile
# code decides for a world::LootPileKind::Player pile, as plain functions over the items, world and emit codecs.
add_library(aoc_player_pile STATIC
    src/features/players/net/player_pile.cpp
)
target_include_directories(aoc_player_pile PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(aoc_player_pile PUBLIC aoc_items aoc_world_data aoc_emit_codecs)
target_compile_features(aoc_player_pile PUBLIC cxx_std_20)

# What a killed player's death does to their bags, once a death (src/features/players/net/player_ashes.h; docs/player-death-ashes.md): the component and
# its IPlayerAshesSink, over the loss plan and the pile's decisions. GameServer's PlayerAshesRelay is the sink.
add_library(aoc_player_ashes STATIC
    src/features/players/net/player_ashes.cpp
)
target_include_directories(aoc_player_ashes PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(aoc_player_ashes PUBLIC aoc_death_loss aoc_player_pile aoc_items aoc_world_data spdlog::spdlog)
target_compile_features(aoc_player_ashes PUBLIC cxx_std_20)

# What the server decides about a crate on the ground's row (src/features/commodity_crates/net/crate_ground.h; #646, migration 190): the restore rule, the read-back verdicts of a
# pick-up whose outcome is not known, and the expiry's row delete -- the component and its ICrateGroundSink. GameServer's CrateGroundRelay is the sink.
add_library(aoc_crate_ground STATIC
    src/features/commodity_crates/data/water_crate.cpp
    src/features/commodity_crates/net/crate_ground.cpp
)
target_include_directories(aoc_crate_ground PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(aoc_crate_ground PUBLIC aoc_caravans aoc_emit_codecs aoc_fishing aoc_items aoc_postgres_connection spdlog::spdlog nlohmann_json::nlohmann_json)
target_compile_features(aoc_crate_ground PUBLIC cxx_std_20)

add_library(aoc_remote_players STATIC
    src/features/players/net/remote_players.cpp
    src/features/players/wire/active_target_view.cpp
)
target_include_directories(aoc_remote_players PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(aoc_remote_players PUBLIC spdlog::spdlog nlohmann_json::nlohmann_json aoc_connection aoc_emit_codecs aoc_population_channels aoc_landscape_floor aoc_abilities)
# aoc_abilities: the stealth hide asks world::stealth_detection (src/world/stealth_perception.cpp), the client's own formula.
target_compile_features(aoc_remote_players PUBLIC cxx_std_20)

# The party system (src/features/party/README.md): the group RPCs' codec and the PartyService that probes and logs them.
# Reads with the guilds' GuildCursor (a header over ChatMessageCodec, in aoc_emit_codecs).
add_library(aoc_party STATIC
    src/features/party/wire/party_rpc_codec.cpp
    src/features/party/net/party_service.cpp
)
target_include_directories(aoc_party PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(aoc_party PUBLIC spdlog::spdlog aoc_emit_codecs)
target_compile_features(aoc_party PUBLIC cxx_std_20)

# The player trade (docs/player-trade.md; not the commodity trade at the nodes, docs/trading.md): the codec of its twelve RPCs, and the settlement that
# swaps what two sides offered (net/trade_settlement.h). The offered items are read and written with ItemInstanceCodec and the Money tier is VendorCodec's,
# both in aoc_emit_codecs; the settlement checks and places the items with EquipmentService and StagingInventoryRepository, in aoc_items. The service
# (net/trade_service.h) runs a trade, and dev/player_trade_command.h is the words of the `!playertrade` dev command.
add_library(aoc_player_trade STATIC
    src/features/player_trade/wire/trade_rpc_codec.cpp
    src/features/player_trade/net/trade_settlement.cpp
    src/features/player_trade/net/trade_service.cpp
    src/features/player_trade/dev/player_trade_command.cpp
)
target_include_directories(aoc_player_trade PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(aoc_player_trade PUBLIC spdlog::spdlog aoc_emit_codecs aoc_items)
target_compile_features(aoc_player_trade PUBLIC cxx_std_20)

# Duels (src/features/duels/README.md, docs/duels.md): the four client RPCs' codec and DuelService, which GameServer fills with a sink
# (features/duels/net/duel_service.h; test_duel_service). The DuelCenter's emitter is in the server sources and in test_duel_wire: it calls NpcEmitter.
add_library(aoc_duels STATIC
    src/features/duels/wire/duel_rpc_codec.cpp
    src/features/duels/net/duel_service.cpp
)
target_include_directories(aoc_duels PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(aoc_duels PUBLIC spdlog::spdlog aoc_emit_codecs)
target_compile_features(aoc_duels PUBLIC cxx_std_20)

# Static plain-Actor world props (src/features/world_props/README.md):
# camp tents, cultist crates, and Second Sword watchtowers on Verra_World_Master.
add_library(aoc_world_props STATIC
    src/features/world_props/data/world_prop_catalog.cpp
    src/features/world_props/wire/world_prop_emitter.cpp
    src/features/world_props/net/world_prop_service.cpp
)
target_include_directories(aoc_world_props PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(aoc_world_props PUBLIC
    spdlog::spdlog
    nlohmann_json::nlohmann_json
    aoc_connection
    aoc_emit_codecs
    aoc_population_channels
    aoc_net_guids
)
target_compile_features(aoc_world_props PUBLIC cxx_std_20)

# Commodity crates (src/features/commodity_crates/README.md): selling one to a vendor -- the 193 window, the 685 checks, the reach -- against the
# server's side behind ICrateSaleSink (src/net/game_server/crate_sales.inl), the lookup of a node's crate recipe by name that `!giverecipe` asks
# (data/pack_recipe_names.cpp), and the ICD a plot's crate vendor opens with (net/crate_vendor_icd.cpp). The catalog and the price are header-only.
add_library(aoc_commodity_crates STATIC
    src/features/commodity_crates/data/pack_recipe_names.cpp
    src/features/commodity_crates/net/crate_sale.cpp
    src/features/commodity_crates/net/crate_vendor_icd.cpp
)
target_include_directories(aoc_commodity_crates PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(aoc_commodity_crates PUBLIC spdlog::spdlog nlohmann_json::nlohmann_json aoc_emit_codecs aoc_items)
target_compile_features(aoc_commodity_crates PUBLIC cxx_std_20)

# Completed tutorial progress: component wire, owning service and transactional store (docs/tutorials.md).
add_library(aoc_tutorials STATIC
    src/features/tutorials/wire/tutorial_codec.cpp
    src/features/tutorials/net/tutorials.cpp
    src/features/tutorials/storage/tutorial_store.cpp)
target_include_directories(aoc_tutorials PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(aoc_tutorials PUBLIC aoc_emit_codecs aoc_postgres_connection spdlog::spdlog)
target_compile_features(aoc_tutorials PUBLIC cxx_std_20)

# Character-loaded ignore names activate the retail client's own chat filter.
add_library(aoc_chat_ignore STATIC
    src/features/chat_ignore/wire/chat_ignore_codec.cpp
    src/features/chat_ignore/net/chat_ignore.cpp
    src/features/chat_ignore/storage/chat_ignore_store.cpp)
target_include_directories(aoc_chat_ignore PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(aoc_chat_ignore PUBLIC aoc_emit_codecs aoc_postgres_connection spdlog::spdlog)
target_compile_features(aoc_chat_ignore PUBLIC cxx_std_20)

# Destinies (src/features/destinies/README.md, docs/destinies.md): design/destinies.json's catalog, the window's five controller RPCs (221, 222, 528,
# 529, 901) and the service that answers them. Reads and writes with the quest codec (aoc_emit_codecs).
add_library(aoc_destinies STATIC
    src/features/destinies/data/destiny_catalog.cpp
    src/features/destinies/data/destiny_progress.cpp
    src/features/destinies/wire/destiny_codec.cpp
    src/features/destinies/wire/destiny_quest_wire.cpp
    src/features/destinies/net/destiny_service.cpp
)
target_include_directories(aoc_destinies PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(aoc_destinies PUBLIC spdlog::spdlog nlohmann_json::nlohmann_json aoc_emit_codecs aoc_util)
target_compile_features(aoc_destinies PUBLIC cxx_std_20)
# And their rows in the database (migration 90): the Postgres side of the repository the service reads and writes through.
add_library(aoc_destiny_store STATIC src/features/destinies/storage/destiny_store.cpp)
target_include_directories(aoc_destiny_store PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(aoc_destiny_store PUBLIC aoc_destinies aoc_postgres_connection)
target_compile_features(aoc_destiny_store PUBLIC cxx_std_20)

# The item givers (src/features/item_givers/README.md, docs/inventory-domain.md "Custom items"): config/item-givers.json's kinds and the component
# that stands the NPCs, opens their dialogue and hands each character one copy of a custom item.
add_library(aoc_item_givers STATIC
    src/features/item_givers/data/item_giver_config.cpp
    src/features/item_givers/net/item_givers.cpp
)
target_include_directories(aoc_item_givers PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(aoc_item_givers PUBLIC spdlog::spdlog nlohmann_json::nlohmann_json aoc_emit_codecs)
target_compile_features(aoc_item_givers PUBLIC cxx_std_20)
# Their rows in the database (migration 93): the Postgres side of the repository the component works against. The interface
# (storage/item_giver_repository.h) is header-only.
add_library(aoc_item_giver_store STATIC src/features/item_givers/storage/item_giver_store.cpp)
target_include_directories(aoc_item_giver_store PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(aoc_item_giver_store PUBLIC aoc_postgres_connection)
target_compile_features(aoc_item_giver_store PUBLIC cxx_std_20)

# An item whose use opens a dialogue (src/features/item_dialogue/net/item_dialogue.h): Hymn 7:7, Varnok's Journal, the item the
# dialogue's source (h155, h157).
add_library(aoc_item_dialogue STATIC src/features/item_dialogue/net/item_dialogue.cpp)
target_include_directories(aoc_item_dialogue PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(aoc_item_dialogue PUBLIC spdlog::spdlog nlohmann_json::nlohmann_json aoc_emit_codecs aoc_items)
target_compile_features(aoc_item_dialogue PUBLIC cxx_std_20)

# An item whose use runs action responses (src/features/item_actions/net/item_actions.h): the testing vendors' gear sets, kits and
# scrolls (docs/item-activation-action-responses.md). The player goes through IItemActionHost, which GameServer implements.
add_library(aoc_item_actions STATIC src/features/item_actions/net/item_actions.cpp)
target_include_directories(aoc_item_actions PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(aoc_item_actions PUBLIC spdlog::spdlog nlohmann_json::nlohmann_json aoc_items)
target_compile_features(aoc_item_actions PUBLIC cxx_std_20)

# The PvP flag (src/features/pvp/net/pvp_flags.h, docs/pvp-flag.md): the tier per character, what the pawn's
# alignments carry for it, and NotifyFlaggingReason; and retail's combat-permission rule
# (src/features/pvp/data/combat_permissions.h), which the Cleric and every other class meet the same way.
add_library(aoc_pvp STATIC
    src/features/pvp/data/combat_permissions.cpp
    src/features/pvp/data/corruption_rules.cpp
    src/features/pvp/data/pvp_rules.cpp
    src/features/pvp/net/corruption_dampening.cpp
    src/features/pvp/net/corruption_effect.cpp
    src/features/pvp/net/pvp_flags.cpp
    src/features/pvp/net/pvp_hostility.cpp
    src/features/pvp/wire/pvp_rpc_codec.cpp
)
target_include_directories(aoc_pvp PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(aoc_pvp PUBLIC spdlog::spdlog nlohmann_json::nlohmann_json aoc_emit_codecs aoc_live_rates)
target_compile_features(aoc_pvp PUBLIC cxx_std_20)

# The lawless zones (src/features/lawless/README.md, docs/lawless-zones.md): design/zoi-entry-rules.json's catalog, ZOI id -> the
# alignment its entrants are given and the effects it applies to them with no condition; and the pass that holds a character in
# such a zone and keeps the zone's effects on it (src/features/lawless/net/lawless_zones.h, test_lawless_zone_pass), which writes
# to an ILawlessZoneSink and links nothing of the PvP flag or the effect engine; the server's sink (lawless_zone_sink.h,
# test_lawless_zone_sink) reaches both through hooks GameServer fills.
add_library(aoc_lawless STATIC
    src/features/lawless/data/lawless_tuning.cpp
    src/features/lawless/data/lawless_zones.cpp
    src/features/lawless/net/lawless_zones.cpp
    src/features/lawless/net/lawless_zone_sink.cpp
)
target_include_directories(aoc_lawless PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(aoc_lawless PUBLIC spdlog::spdlog nlohmann_json::nlohmann_json)
target_compile_features(aoc_lawless PUBLIC cxx_std_20)

# Node wars (docs/node-wars.md): design/wars.json's war table (design generator), NodeWarBook's rules, the war RPCs and
# NodeWarService, which GameServer fills with hooks (features/wars/net/node_war_service.h, test_node_wars); the store is
# migration 141's node.node_wars and node.node_war_charges.
add_library(aoc_wars STATIC
    src/features/wars/data/war_catalog.cpp
    src/features/wars/data/node_wars.cpp
    src/features/wars/wire/war_codec.cpp
    src/features/wars/net/node_war_service.cpp
    src/features/wars/storage/node_war_store.cpp
)
target_include_directories(aoc_wars PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(aoc_wars PUBLIC spdlog::spdlog nlohmann_json::nlohmann_json aoc_emit_codecs aoc_postgres_connection)
target_compile_features(aoc_wars PUBLIC cxx_std_20)
# The friends list (docs/friends.md): FriendsService over IFriendRepository, the SocialComponent's two fast arrays and the five
# controller RPCs (features/friends/wire/friends_codec.h, test_friends); the store is migration 142.
add_library(aoc_friends STATIC
    src/features/friends/net/friends_service.cpp
    src/features/friends/wire/friends_codec.cpp
    src/features/friends/storage/friend_store.cpp
)
target_include_directories(aoc_friends PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(aoc_friends PUBLIC spdlog::spdlog aoc_emit_codecs aoc_postgres_connection)
target_compile_features(aoc_friends PUBLIC cxx_std_20)

# The random world events and the Harbinger (src/features/dynamic_events/README.md; the design is DESIGN.md of the world-events
# study, M1): design/world-events.json's catalog (data/world_event_catalog), one event's spawn sets from
# config/monsters/populations/world-event-sets.json read the first time it starts (data/world_event_sets), the operator file
# config/world-events.json (data/world_event_config); the interpreter of a quest tree (runtime/world_quest), the spawn book
# (runtime/event_spawn_book), who takes part (runtime/event_membership), the state file (runtime/event_state_file) and the
# runtime that holds the runs and talks to the server through IDynamicEventSink only (runtime/event_runtime). Pure: no
# GameServer type, no database, no socket. The criteria are world/dialogue_requirements.h's evaluator, a header; the state file
# is written with util::write_json_file (aoc_util). The wire (wire/global_quest_codec: GameState field 32; wire/event_quest_wire:
# a run's field-32 item, consumer fields 2 and 4 and its toasts) writes with aoc_emit_codecs' BunchWriter, QuestCodec and
# CalloutCodec.
add_library(aoc_dynamic_events STATIC
    src/features/dynamic_events/data/event_types.cpp
    src/features/dynamic_events/data/world_event_catalog.cpp
    src/features/dynamic_events/data/world_event_sets.cpp
    src/features/dynamic_events/data/world_event_config.cpp
    src/features/dynamic_events/data/event_schedule.cpp
    src/features/dynamic_events/runtime/world_quest.cpp
    src/features/dynamic_events/runtime/event_spawn_book.cpp
    src/features/dynamic_events/runtime/event_membership.cpp
    src/features/dynamic_events/runtime/event_state_file.cpp
    src/features/dynamic_events/runtime/event_markers.cpp
    src/features/dynamic_events/runtime/event_scheduler.cpp
    # M3: a quest's reward rolled from its tables at its level, a player's copy, field 2's FRewardInstance.
    src/features/dynamic_events/runtime/event_reward.cpp
    src/features/dynamic_events/runtime/event_runtime.cpp
    # Harbinger H0: the Master's core, regions, phases and goto point (the owner's decisions of 2026-11-13).
    src/features/dynamic_events/harbinger/harbinger_rules.cpp
    # Harbinger H3a: the Master's ExecuteNPCBlueprintFunction actions as each run's actor state (no wire).
    src/features/dynamic_events/harbinger/harbinger_actors.cpp
    src/features/dynamic_events/wire/global_quest_codec.cpp
    src/features/dynamic_events/wire/event_quest_wire.cpp
)
target_include_directories(aoc_dynamic_events PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(aoc_dynamic_events PUBLIC spdlog::spdlog nlohmann_json::nlohmann_json aoc_util aoc_emit_codecs)
target_compile_features(aoc_dynamic_events PUBLIC cxx_std_20)

# The creatures an effect stands (src/features/creature_adds/README.md): design/spawn-npcs.json's SpawnNPC records
# (data/spawn_npc_catalog), where a record stands its creature (data/spawn_location: a small evaluator of the location
# expressions and the spawn point) and the tracker that stands them and ends them through ICreatureAddsSink (net/creature_adds).
# Pure: no GameServer type; net/game_server/creature_adds.inl implements the sink.
add_library(aoc_creature_adds STATIC
    src/features/creature_adds/data/spawn_npc_catalog.cpp
    src/features/creature_adds/data/spawn_location.cpp
    src/features/creature_adds/net/creature_adds.cpp
)
target_include_directories(aoc_creature_adds PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(aoc_creature_adds PUBLIC spdlog::spdlog nlohmann_json::nlohmann_json)
target_compile_features(aoc_creature_adds PUBLIC cxx_std_20)

# -- A library links on its own -------------------------------------------------
# The members of a static library leave the archive one at a time, each when an
# undefined symbol names it, and a weak definition names it as well as a strong
# one. vcpkg's spdlog and fmt are built below C++20 (C++17 reproduces it), where
# the members of std::string are extern templates: their objects leave them
# undefined. Ours are C++20, where every member that uses a std::string defines
# them, weakly. So the first project archive on a link line after libspdlog.a is
# asked for them, and the linker takes its first member that has one, whatever
# that member is for. On the runner that was embersprings.cpp.o, out of
# libaoc_embersprings.a, in test_ability_refusal_gate; the member calls
# fold_name, which only executables compiled, and the link failed there and on
# no machine of ours (2026-09-30). link_check_<library> takes EVERY member of the
# library (--whole-archive) and has nothing else on its line but what CMake says
# the library links, so a member that calls something no library it links holds
# fails every build, whichever member a link would have been handed. GNU ld
# only: MSVC does not build the checks.
# (docs/code-conventions.md, "A library is linkable on its own".)
#
# The libraries on the second list still have members that call NpcEmitter
# and the like, which aoc_server and each test compile themselves
# (aoc_mesh_actors, above, says so). Moving those sources into libraries is
# what takes a name off it. aoc_connection, aoc_player_life and
# aoc_character_persistence came off when WorldState became aoc_world_state,
# which they link, and parse_bunch_header's packet_parser.cpp an aoc_connection
# member (#1429): a mold link of the -O2 ASan tree had pulled their members for
# a weak std::string member. aoc_emit_codecs came off when
# package_map_exporter.cpp became its member (2026-10-18): the CI link of
# test_replayout_codecs pulled gatherable_actor_codec.cpp.o for a
# std::string member it defines, and that object's PackageMapExporter call
# had nothing to link. A library on neither list is an error: adding one
# means saying which it is.
add_library(aoc_gm_tools STATIC
    src/features/gm_tools/data/chat_filter.cpp
    src/features/gm_tools/data/chat_feed.cpp
    src/features/gm_tools/storage/chat_archive.cpp
    src/features/gm_tools/data/log_feed.cpp
    src/features/gm_tools/data/permissions.cpp
    src/features/gm_tools/data/command_catalog.cpp
    src/features/gm_tools/data/item_catalog_query.cpp
    src/features/gm_tools/storage/gm_moderation_store.cpp
    src/features/gm_tools/storage/gm_chat_ban_store.cpp
    src/features/gm_tools/storage/records_store.cpp
    src/features/gm_tools/storage/permission_store.cpp
    src/features/gm_tools/storage/restricted_names_store.cpp)
target_include_directories(aoc_gm_tools PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(aoc_gm_tools PUBLIC spdlog::spdlog nlohmann_json::nlohmann_json aoc_postgres_connection aoc_chat_commands aoc_accounts aoc_items Threads::Threads)
target_compile_features(aoc_gm_tools PUBLIC cxx_std_20)

add_library(aoc_xclient_shop STATIC
    src/services/xclient/shop_handoff.cpp)
target_include_directories(aoc_xclient_shop PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(aoc_xclient_shop PUBLIC nlohmann_json::nlohmann_json)
target_compile_features(aoc_xclient_shop PUBLIC cxx_std_20)

add_library(aoc_world_bosses STATIC
    src/features/world_bosses/data/firebrand_kit.cpp
    src/features/world_bosses/net/firebrand_encounter.cpp
    src/features/world_bosses/net/tumok_mushroom_service.cpp)
target_include_directories(aoc_world_bosses PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(aoc_world_bosses PUBLIC aoc_abilities aoc_world_data aoc_util spdlog::spdlog)
target_compile_features(aoc_world_bosses PUBLIC cxx_std_20)

set(AOC_SELF_CONTAINED_LIBRARIES
    aoc_abilities aoc_anticheat aoc_anticheat_module aoc_breath_service aoc_chat_commands aoc_chat_ignore aoc_config aoc_crafting_rewards aoc_deconstruction aoc_embersprings aoc_emit_codecs aoc_enchanting aoc_fishing
    aoc_gm_spawn_book aoc_gm_tools aoc_items aoc_landscape_floor aoc_metrics aoc_module_migrations aoc_mount_link aoc_net_guids aoc_population_channels aoc_world_bosses aoc_xclient_shop
    aoc_commodity_crates aoc_crate_ground aoc_death_loss aoc_player_pile aoc_player_ashes aoc_tutorials aoc_destinies aoc_destiny_store aoc_item_actions aoc_item_dialogue aoc_item_givers aoc_item_giver_store aoc_client_mod aoc_drop_log aoc_dynamic_events aoc_creature_adds aoc_lawless aoc_wars aoc_friends aoc_party aoc_duels aoc_player_trade aoc_position_writer aoc_playtime_writer aoc_postgres_connection aoc_pvp aoc_replay_data aoc_stabled_vehicles aoc_telemetry aoc_util aoc_world_data aoc_world_state aoc_nav_build aoc_detour
    aoc_character_persistence aoc_connection aoc_player_life aoc_treasure_maps aoc_restricted_volumes)
set(AOC_LIBRARIES_NOT_SELF_CONTAINED
    aoc_boats aoc_caravans aoc_character_edits aoc_gathering aoc_mesh_actors aoc_node_layouts aoc_remote_players aoc_replay_packet_writer aoc_world_data_layers aoc_world_props)
get_property(_aoc_targets DIRECTORY PROPERTY BUILDSYSTEM_TARGETS)
foreach(_aoc_lib IN LISTS _aoc_targets)
    get_target_property(_aoc_type ${_aoc_lib} TYPE)
    if(_aoc_type STREQUAL "STATIC_LIBRARY" AND _aoc_lib MATCHES "^aoc_"
       AND NOT _aoc_lib IN_LIST AOC_SELF_CONTAINED_LIBRARIES
       AND NOT _aoc_lib IN_LIST AOC_LIBRARIES_NOT_SELF_CONTAINED)
        message(FATAL_ERROR "${_aoc_lib} is on neither AOC_SELF_CONTAINED_LIBRARIES nor "
            "AOC_LIBRARIES_NOT_SELF_CONTAINED (CMakeLists.txt, \"A library links on its "
            "own\"): put it on the first if every member of it links with only what CMake "
            "says it links (it then gets a link_check_${_aoc_lib}), on the second if not")
    endif()
endforeach()
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    foreach(_aoc_lib IN LISTS AOC_SELF_CONTAINED_LIBRARIES)
        if(TARGET ${_aoc_lib})
            add_executable(link_check_${_aoc_lib} src/tests/link_check.cpp)
            target_link_libraries(link_check_${_aoc_lib} PRIVATE
                -Wl,--whole-archive ${_aoc_lib} -Wl,--no-whole-archive)
            add_test(NAME link_check_${_aoc_lib} COMMAND link_check_${_aoc_lib})
        endif()
    endforeach()
endif()

add_library(aoc_generators STATIC
    src/generators/noop_generator.cpp
    src/generators/recorded_generator.cpp
    src/generators/generator_config.cpp)
target_include_directories(aoc_generators PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(aoc_generators PUBLIC spdlog::spdlog nlohmann_json::nlohmann_json)

# Keep the production server implementation linkable by route-level tests.
# The executable and tests use these same objects, including the real player
# relay and damage commit paths; only main.cpp belongs to the executable.
# Split the ~31 game_server*.cpp TUs (which include game_server.h and peak at
# 2.4-4.6 GB each) into aoc_server_heavy so only they wait in Ninja's `heavy`
# pool while the ~130 light server TUs compile across all cores.
set(_aoc_server_heavy_sources)
set(_aoc_server_light_sources)
foreach(_aoc_src IN LISTS SERVER_SOURCES)
    if(_aoc_src MATCHES "/game_server[^/]*\\.cpp$" OR _aoc_src MATCHES "^src/net/game_server/.*\\.cpp$")
        list(APPEND _aoc_server_heavy_sources "${_aoc_src}")
    else()
        list(APPEND _aoc_server_light_sources "${_aoc_src}")
    endif()
endforeach()
if(AOC_DEV_TOOLS OR AOC_DEV_API_LIVE)
    list(APPEND _aoc_server_heavy_sources src/features/gm_tools/net/game_server_gm_api.cpp)
endif()
add_library(aoc_server_core OBJECT ${_aoc_server_light_sources} ${SERVER_HEADERS})
# Optional CI reuse (linux:public-build): link the already-compiled aoc_server_heavy objects from a
# sibling build tree for the same commit instead of recompiling all PCH-bound heavy TUs a second time
# (GCC .gch files miss ccache across separate build directories). Falls back to normal compilation if
# any expected object is missing.
set(AOC_REUSE_HEAVY_OBJECTS_FROM "" CACHE PATH
    "Optional sibling build directory whose compiled aoc_server_heavy objects are reused when all exist")
set(_aoc_reused_heavy_objs)
set(_aoc_reuse_heavy FALSE)
if(AOC_REUSE_HEAVY_OBJECTS_FROM)
    set(_aoc_reuse_heavy TRUE)
    foreach(_aoc_src IN LISTS _aoc_server_heavy_sources)
        set(_aoc_obj "${AOC_REUSE_HEAVY_OBJECTS_FROM}/CMakeFiles/aoc_server_heavy.dir/${_aoc_src}.o")
        if(EXISTS "${_aoc_obj}")
            list(APPEND _aoc_reused_heavy_objs "${_aoc_obj}")
        else()
            set(_aoc_reuse_heavy FALSE)
            break()
        endif()
    endforeach()
endif()
if(_aoc_reuse_heavy)
    list(LENGTH _aoc_reused_heavy_objs _aoc_reused_heavy_count)
    message(STATUS "aoc_server_heavy: reusing ${_aoc_reused_heavy_count} compiled objects from ${AOC_REUSE_HEAVY_OBJECTS_FROM}")
    set_source_files_properties(${_aoc_reused_heavy_objs} PROPERTIES EXTERNAL_OBJECT TRUE GENERATED TRUE)
    add_library(aoc_server_heavy INTERFACE)
    target_sources(aoc_server_heavy INTERFACE ${_aoc_reused_heavy_objs})
else()
    add_library(aoc_server_heavy OBJECT ${_aoc_server_heavy_sources})
endif()
add_executable(aoc_server src/main.cpp)
target_link_libraries(aoc_server PRIVATE aoc_server_core aoc_server_heavy)
# Ninja compiles at most AOC_HEAVY_COMPILE_JOBS of the game_server.h TUs at once (Make has no pools and is bounded
# by --parallel). The large game_server.h TUs peak at 2.4-4.6 GB each (GCC 16, 2026-10-17); the Linux CI jobs pass
# a value from the runner VM's memory (.gitlab-ci.yml `build_jobs`). The ~130 light objects stay in aoc_server_core
# outside the `heavy` pool and compile on every available core alongside them.
set(AOC_HEAVY_COMPILE_JOBS 1 CACHE STRING
    "How many server objects Ninja compiles at once: large game_server.h TUs need 2.4-4.6 GB each (RAM / 5)")
set(AOC_LINK_JOBS 2 CACHE STRING
    "How many links Ninja runs at once so parallel linkers do not exhaust runner RAM")
set_property(GLOBAL APPEND PROPERTY JOB_POOLS heavy=${AOC_HEAVY_COMPILE_JOBS} link=${AOC_LINK_JOBS})
set(CMAKE_JOB_POOL_LINK link)
set_property(TARGET aoc_server PROPERTY JOB_POOL_COMPILE heavy)
if(NOT _aoc_reuse_heavy)
    set_property(TARGET aoc_server_heavy PROPERTY JOB_POOL_COMPILE heavy)
endif()
if(NOT AOC_REPLAY_TOOLS)
    target_compile_definitions(aoc_server_core PUBLIC AOC_REPLAY_TOOLS=0)
endif()
if(AOC_DEV_TOOLS OR AOC_DEV_API_LIVE)
    target_link_libraries(aoc_server_core PUBLIC aoc_devtools)
endif()
if(AOC_DEV_TOOLS)
    # The player bots' orders from a file inbox, their minds, and the real places they can be sent to
    # (net/bot_orders.h, net/bot_mind.h, net/bot_poi.h): never in a live build.
    target_sources(aoc_server_core PRIVATE src/net/bot_orders.cpp src/net/bot_mind.cpp src/net/bot_poi.cpp)
endif()
if(NOT AOC_DEV_TOOLS)
    target_compile_definitions(aoc_server_core PUBLIC AOC_DEV_TOOLS=0)
endif()
if(AOC_DEV_API_LIVE)
    target_compile_definitions(aoc_server_core PUBLIC AOC_DEV_API_LIVE=1)
endif()

target_include_directories(aoc_server_core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${PROTO_GEN_DIR}
)

target_link_libraries(aoc_server_core
    PUBLIC
        ics_protos
        gRPC::grpc++
        gRPC::grpc++_reflection
        gRPC::grpc
        protobuf::libprotobuf
        OpenSSL::SSL
        OpenSSL::Crypto
        spdlog::spdlog
        nlohmann_json::nlohmann_json
        CLI11::CLI11
        PostgreSQL::PostgreSQL
        aoc_gathering aoc_fishing aoc_anticheat
        aoc_connection
        aoc_metrics aoc_gm_tools
        aoc_accounts aoc_bug_reports aoc_live_rates
        aoc_treasure_maps aoc_abilities aoc_gm_spawn_book aoc_mount_link aoc_boats aoc_replay_packet_writer aoc_embersprings aoc_restricted_volumes aoc_character_persistence aoc_population_channels aoc_player_life aoc_world_data aoc_world_state aoc_emit_codecs aoc_items aoc_enchanting aoc_config aoc_replay_data aoc_net_guids aoc_character_edits aoc_chat_commands aoc_postgres_connection aoc_position_writer aoc_playtime_writer
        aoc_util
        aoc_world_data_layers
        aoc_node_layouts
        aoc_tutorials
        aoc_mesh_actors
        aoc_remote_players
        aoc_pvp
        aoc_lawless
        aoc_wars
        aoc_friends
        aoc_dynamic_events
        aoc_creature_adds
        aoc_world_bosses
        aoc_generators
        aoc_caravans
        aoc_party
        aoc_duels
        aoc_world_props
        aoc_commodity_crates
        aoc_destinies
        aoc_destiny_store
        aoc_item_givers
        aoc_item_giver_store
        aoc_item_dialogue
        aoc_item_actions
        aoc_deconstruction
        aoc_player_trade
        aoc_breath_service   # BreathService, which GameServer::breath_service() builds (game_server_breath.cpp)
        aoc_xclient_shop     # FShopURL JSON formatter for XClientServiceImpl::on_shop
        aoc_player_pile
        aoc_player_ashes
        aoc_crate_ground
        aoc_drop_log
        aoc_telemetry
)

if(WIN32)
    target_link_libraries(aoc_server_core PUBLIC ws2_32)
endif()

target_compile_features(aoc_server_core PUBLIC cxx_std_20)
target_link_libraries(aoc_server_core PUBLIC aoc_chat_ignore)

if(MSVC)
    target_sources(aoc_server_core PRIVATE src/platform/msvc_stl_compat.cpp)
    target_compile_definitions(aoc_server_core PUBLIC
        _CRT_SECURE_NO_WARNINGS
        WIN32_LEAN_AND_MEAN
        NOMINMAX
        _WIN32_WINNT=0x0A00
    )
    target_compile_options(aoc_server_core PUBLIC
        /wd4244  # conversion uint64_t -> uint32_t in generated protobuf
        /wd4267  # size_t -> uint32_t in generated code
        /wd4146  # minus operator on unsigned (spdlog)
        # main.cpp includes game_server.h whole, and with the combat and
        # effect code of September 2026 that one object crossed COFF's
        # 65 279-section limit: "error C1128: number of sections exceeded
        # object file format limit" on the Windows runner (pipeline #30).
        # The extended format has no such limit and costs nothing else.
        /bigobj
    )
endif()

# game_server.h is parsed once, into a precompiled header, instead of once per GameServer TU. Parsing it alone takes
# ~70 s of each such TU (GCC 13 -O3, WSL, 2026-10-29: game_server_contact_windows.cpp 72 s -> 27 s, game_server_inventory.cpp
# 150 s -> 87 s); the header itself is one ~92 s compile. Peak memory stays as it was (the 1.7 GB .gch is loaded whole).
# Only aoc_server_heavy holds the game_server*.cpp TUs that include game_server.h, so it alone takes the PCH and
# inherits all compile definitions, include paths, options and dependencies from aoc_server_core.
if(NOT _aoc_reuse_heavy)
    target_link_libraries(aoc_server_heavy PRIVATE aoc_server_core)
    target_precompile_headers(aoc_server_heavy PRIVATE src/net/game_server/game_server.h)
    if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
        # Required by ccache for preprocessed-mode lookups when GCC PCH is active.
        target_compile_options(aoc_server_heavy PRIVATE -fpch-preprocess)
    endif()
endif()

# ── Design data beside the server binary ────────────────────────────────────
# The server reads its item, stat and ability records from a `design` directory
# at runtime (docs/design-data-deployment.md). Those records are exported from
# the client into docs/ and versioned there, so the build copies them next to
# aoc_server; nothing else does, and a deployed server that cannot find them
# falls back to the starter catalog alone. Keep this list and the one in
# report_design_directory() (src/main.cpp) together.
set(AOC_DESIGN_RECORDS
    starting-equipment.json
    starting-item-definitions.json
    item-definitions.json
    # Which items are quest items -- the client's FItemInstance::IsQuestItem
    # over every item record (items/design_catalogs.h, docs/inventory-
    # domain.md "Quest items"), written by design generator. Missing,
    # none is, and every quest item lands in the backpack as it used to.
    quest-items.json
    # Which items the record says are not tradeable -- FItemRecordBase.Tradeable
    # false over every item record (items/design_catalogs.h, docs/player-trade.md
    # section 14 "The settle"), written by design generator. Missing,
    # nothing is refused for being untradeable: the trade settle lets all of them
    # through, and the server logs `NO UNTRADEABLE ITEMS` when it loads the item
    # catalogs.
    untradeable-items.json
    # Which items the record says no vendor buys -- FItemRecordBase.Vendorable false
    # (design generator); sell_to_vendor refuses them. Missing, vendors buy
    # every item with a sell value and the server logs `NO UNVENDORABLE ITEMS`.
    unvendorable-items.json
    # Each item's EInventoryFilterType (design generator), which the GM
    # item directory groups by. Missing, every item is All.
    item-inventory-filters.json
    # Which items go to the worn resource bags: GameplayTags item.resource, small crates
    # excepted (design generator, ItemDefinition::is_resource). Missing,
    # only Item.Resource type tags make a resource.
    item-resource-tags.json
    # FItemRecord.EquippedEffects and its rarity gates (design generator).
    item-equipped-effects.json
    stat-definitions.json
    stat-initializers.json
    stat-equations.json
    stat-curves.json
    stat-formulas.json
    npc-stat-distributions.json
    ability-damage.json
    ability-targeting.json
    ability-timing.json
    ability-aim.json
    ability-gates.json
    ability-definitions.json
    lingering-zones.json
    effect-records.json
    cleric-combat-settings.json
    cleric-target-bodies.json
    effect-reactions.json
    redirect-records.json
    projectile-trajectories.json
    targeting-volumes.json
    projectile-records.json
    projectile-speeds.json
    ability-cast-sections.json
    # Every variant of the abilities' anim branches and their conditional
    # branches (design generator, abilities/anim_branch_catalog.h).
    # Missing, a branch the server picks itself always plays its first
    # variant: no Climactic Whirlwind's final swing.
    ability-branches.json
    skill-trees.json
    # Auto-granted nodes the tree walk never places (archive SkillTreeNode.json,
    # level 10 and below). The catalog merges this beside skill-trees.json.
    # Missing, those thirteen passives are never granted.
    unplaced-auto-grants.json
    leveling-types.json
    profession-certifications.json
    # The professions' level curves, 400*L^2 (docs/crafting.md C4, ported
    # from develop 343d2562). Missing, every profession stays at level 1 and
    # no profession XP is capped at its certification.
    profession-level-curves.json
    ability-montage-paths.json
    ability-montage-choices.json
    # Montage slot groups for the harvest predicate (design generator).
    ability-montage-groups.json
    npc-appearances.json
    # which population points retail gates (time of day, node level), design generator
    population-gates.json
    # a population's faction overrides (AlignmentOverridesIds), world/population_alignments.h
    population-alignment-overrides.json
    # one captured customization per body, for the records no capture dressed
    npc-body-looks.json
    # SpawnNPC records and the effects that list them (design generator,
    # features/creature_adds/data/spawn_npc_catalog.h). Missing, no effect stands a creature.
    spawn-npcs.json
    # The hidden passives a stat grants (design generator, net/character/stat_granted_effects.h).
    # Missing, no stat grants one.
    stat-granted-effects.json
    # each population asset's own modular record (design generator,
    # NpcAppearanceCatalog::asset_appearance). Missing, an NPC wears its class's record.
    population-appearance-overrides.json
    gathering-records.json
    # gear set bonuses, items/set_bonus_catalog.h
    set-bonuses.json
    # develop's raw recipe export, 4,274 records, for its plot stations
    # (features/crafting/data/crafting_recipe_catalog.h). The starting
    # places' stations read crafting-station-recipes.json, below.
    crafting-recipes.json
    foliage-cells.json
    foliage-instances.json
    # The seasonal rate a depleted foliage instance regrows at (design generator,
    # world/gathering/gathering.h, docs/seasons.md). Missing, every species regrows at multiplier 1.
    foliage-dynamic-defs.json
    hunting-interactions.json
    # The population instances that do not snap to the ground
    # (design generator, world/population_snapping.h).
    # Missing, every placement snaps and is lowered onto the heights file.
    population-snapping.json
    # Where the population's creatures stand on a typed node town's own landscape -- world.json's slots the import
    # traced onto the floor of the hole the client cuts under the town, the node layouts' at their spawner's point --
    # read out of the client's Landscape_Platforms levels by design generator
    # (docs/monster-population.md, "On a node town's own landscape"). Missing, they stand where their files put them.
    population-platform-ground.json
    # Where the population's creatures stand on a cave's own floor, which neither of the server's files has -- the
    # Ursine Caves' slots the import stood on the hill over the cave -- written by design generator
    # (docs/monster-population.md, "On a cave's own floor"). Missing, they stand where world.json puts them.
    population-cave-ground.json
    # GatherableActorDef -> PlayerInteractDefinition ("PID") for the 339
    # defs that have one, exported live by design generator
    # export-pids (docs/gathering-wire.md "The IC block, decoded"). Missing,
    # no gatherable actor can open a wire interaction.
    gatherable-actor-pids.json
    # These two were opened by a hardcoded "design/" path in DesignLibrary,
    # which is how the 2026-09-18 split filed them under docs/re/ as
    # "nothing loads": every character logged in with no basic attack and no
    # mount could be summoned (found live 2026-09-22). DesignLibrary reads
    # the design directory for them now, like the rest.
    weapon-attack-abilities.json
    mount-classes.json
    # What a worn mount cosmetic dresses a summoned mount as, and each
    # mount class's MountType and crate flag, read out of CacheDB and the
    # paks by design generator (world/mount_catalog.h,
    # `dress_mount`). Missing, every mount summons plain: the Gilded Scarab
    # worn on the Dynasty Beetle left it plain live (2026-09-29).
    mount-cosmetics.json
    # And the other two the split filed under docs/re/: the player's starting
    # alignments and what a used ability does to its user. Every server from
    # 2026-09-18 on logged "0 classes with starting alignments" and "0
    # abilities with effects" at each login. Deploying the second switches
    # 518 abilities' effects back on, which is only safe because a held
    # ability's effects now come off when the hold ends and an effect nothing
    # would ever end is not put on at all (abilities/effect_lifetime.h,
    # docs/open-defects.md).
    character-alignments.json
    ability-effects.json
    # What those alignments mean: each alignment's relationship to every
    # other and what each relationship permits, read out of CacheDB by
    # design generator. It is what a creature asks before it
    # notices or swings at a player (world/relationships.h), so without it
    # every creature with an attack fights everyone, as it did before.
    character-relationships.json
    # Which hit each of an ability's keys names -- the ability records'
    # HitsIds and the ten maps beside them, read out of CacheDB for all 2130
    # abilities by design generator. It is where a creature's
    # swing takes its hit record when config/monsters/npc-attacks.json names
    # none (abilities/ability_hit_catalog.h); without it such a swing is
    # refused.
    ability-hits.json
    # Which abilities each creature class's StateTree uses, read out of the
    # Drive's Population export by design generator. A
    # creature whose lineage npc-attacks.json does not name swings these
    # (NpcAttackCatalog::add_rotations); without it only the file's classes
    # fight.
    npc-rotations.json
    # Each class's StateTree combat plan -- chase, attack gates, cooldowns,
    # leash and reset -- and the aggro level curve, read out of the same
    # trees by design generator (docs/creature-ai.md).
    # Missing, every creature keeps the server's legacy rotation, chase and
    # leash.
    creature-ai-records.json
    # What each population row and class does out of combat, stand or wander, read by
    # design generator (docs/creature-ambient-walk.md). Missing, every creature stands.
    population-ambient.json
    # Which abilities ask line of sight when they are used (bCheckTargetValidity and
    # bPerformLoSCheck), read out of CacheDB by design generator (docs/creature-ai.md,
    # "Round 2: line of sight"). Missing, a creature's use asks none.
    ability-los.json
    # Which way each placed creature faces and its set's level range, read
    # out of CacheDB and worldSpawns by design generator
    # (docs/monster-population.md). Missing, every creature faces yaw 0 as
    # world.json writes it.
    population-placements.json
    # Every node/metropolis/citizen-node placement in the world, read out of
    # AoCDesignDataManager's record map (protocol notes). Missing, the
    # native GameState open ships no node table at all.
    city-nodes.json
    # Which nodes border which on the ZOI map (design generator;
    # protocol notes "Vassalship"). Missing, the vassalship stays off.
    node-adjacency.json
    # What every commodity crate category is worth and the economic region of
    # each node (src/features/commodity_crates/README.md). Missing, no crate
    # can be sold.
    commodity-crates.json
    # What a crate broken open with a crowbar holds: each crate's CargoLootTableId and the
    # Stolen_Commodity tables (src/features/commodity_crates/data/crate_loot.h). Missing, no
    # crate can be broken open.
    crate-loot.json
    landscape-floor.json
    # Stage 2 of rare gatherable spawns (docs/gathering-wire.md "Stage 2:
    # the spawn worker"): the FRandomGatherableSpawnersDefRecordBase rows
    # GatherableSpawnService rolls quota and clusters from, and the ZOI/
    # species tag layers a placed instance's own mask is built from
    # (src/world/gathering/gatherable_spawn_index.h). Missing, the spawn worker's own
    # index is empty and no rare ever spawns.
    gatherable-spawners.json
    gatherable-spawn-tags.json
    # A lock's or a snare's own record: its AppliedStatus flags, which
    # montage slot it animates and how strong a snare is, read out of
    # CacheDB by design generator. Missing, a creature's
    # CrowdControlState never sends (src/protocol/emit/crowd_control_state_codec.h).
    crowd-control-records.json
    # Which of the General class's eleven actives retail's own grant table
    # names, read out of CacheDB by design generator.
    # Missing, AbilityLoadout::shared_abilities sends every General active,
    # which is how a plain jump came to trigger
    # General_Dodge_BoundingRecovery and fail with ExpressionFailure
    # (docs/abilities.md, "Why every jump said 'Can't use right now'").
    ability-grants.json
    # Who may cancel a running use (bForceAnimCancel and its siblings, out of
    # CacheDB) and where each montage consumes its use
    # (AoCAnimNotify_DeferredAbilityConsumption), by design generator
    # (docs/abilities.md, "Cancelling a cast"). Missing, a dodge cancels no
    # cast: the cast lands, costs and cools down behind it.
    ability-cancels.json
    # Weapon-combo AnimCancel windows (AoCAnimNotifyState_AnimCancel named
    # WeaponComboCancel) with that record's ignore rules. Not ability-cancels.json:
    # that export's window is a walk-out. Missing, a skill pressed during a
    # combo waits out the montage (t_2c0a6e3d).
    weapon-combo-anim-cancel.json
    # A node's buildings and its Landscape_Platforms level instance
    # (docs/node-layout-wire.md): the layout, asset-set,
    # asset-set-definition, building-asset-set, ZOI and expansion tables
    # design generator trims from AoCDesignDataManager's
    # own record map. Missing, NodeLayoutCatalog resolves nothing and no
    # node's own buildings or level instance can ever be sent
    # (src/features/nodes/data/node_layout_catalog.h).
    node-layouts.json
    node-asset-sets.json
    node-asset-definitions.json
    building-node-asset-sets.json
    zois.json
    expansions.json
    # The plants, stones and trees those layouts' props plant (design generator,
    # docs/gathering-wire.md "Node-layout foliage"). Missing, no settlement-centre
    # foliage can be gathered.
    node-foliage.json
    # A plot's design-default building and a building's own asset set
    # (NodeLayoutCatalog::default_plot_state()) -- both already existed but
    # nothing in the build read either until NodeLayoutCatalog did, so
    # neither was ever deployed. Missing, like any node-layout record, the
    # catalog fails to load: no buildings, and no level instance either.
    buildings.json
    service-building-plots.json
    # A service building's purchase cost (BuildingRecord.NodeConstructionCostId,
    # design/buildings.json's own node_construction_cost_id) and the
    # CommodityDef a node's Commodities map is keyed by
    # (NodeInventoryEntry::commodity_def, src/features/nodes/wire/node_inventory_codec.h),
    # both read out of CacheDB by design generator node-costs
    # (protocol notes, "Buildings tab"). Not read by any
    # code yet -- 751/749's own SkillCost is not exported, so a purchase
    # stays free in this layer; a later batch spends them.
    resource-costs.json
    commodity-defs.json
    # Per biome, the NodeModifications its biome-gated recipes also ask for, so which Artisan buildings' benches list
    # that biome's own gear (design generator, CacheDB t73). Missing or malformed,
    # NodeLayoutCatalog warns once and `!nodebuild <node> stations` keeps the plots' own order at a Village.
    biome-recipe-modifications.json
    # A plot's service NPC, crafting/processing station and commission board
    # spawns: BuildingLevelSpawn to PopulationSet to PopulationInstance to
    # AssetSet chain, trimmed by design generator
    # (docs/plot-actors.md, the data chain). Missing, PlotPopulationCatalog
    # warns once and stays empty: an operational plot spawns no actor at all.
    plot-populations.json
    # Each plot population set's own FilteringOverrideRecord (node levels,
    # nodes, node types; design generator). Missing, every
    # plot population set stands at every node level.
    plot-population-gates.json
    # Where a typed node's ground-snapped commission boards and drop boxes stand: their node platform's landscape plus
    # the root's half-height, as retail's opens put them (design generator, docs/plot-actors.md
    # "Node boards: heights"). Missing, PlotPopulationCatalog warns once and they stand at their authored height.
    plot-population-ground.json
    # A node's tax table: the 78 tags in retail order, TaxDefaultValue and the station class -> tag map
    # (design generator, docs/node-taxes.md). NodeTaxTable::load throws without it.
    node-tax-tags.json
    # What a node's Storage Clerk offers: the material tabs, crate tab and item chunks of each node's
    # definitions, their costs and availability gates (design generator,
    # docs/warehouse.md). WarehouseCatalog::load throws without it.
    warehouses.json
    # What a node's Guild Storage Clerk keeps for a guild: the guild's item chunk, its material tab and the grid of each node's guild storage
    # def (design generator, docs/guilds.md "Guild storage"). GuildStorageCatalog::load throws without it.
    guild-storage.json
    # The mayor's Commissions tab: purchase terms, hand refresh time, the reward, the NCS commission pool and slot
    # counts of each node's modifications (design generator, docs/mayor-commissions.md).
    # MayorCommissionCatalog::load throws without it.
    mayor-commissions.json
    # What a finished mayoral commission gives its node: the t215 node rewards its CommissionData.RewardId names, resolved to
    # the character effects the node's zone of influence holds for 24 h (design generator,
    # docs/mayor-commissions.md "Node boons"). Missing, a finished commission gives its node no boon.
    mayor-node-rewards.json
    # What each building and expansion gives its node while it stands: the t213 NodeModifications their records name, read
    # as node skill points (the summary's NodeSkillPoints), character ZOI effects (MayorNodeBoons) and the commodities of a
    # generation (design generator, docs/settlement-building-boons.md). Missing, no building gives anything.
    building-node-mods.json
    # Node relics: the 26 FRelicRecord definitions, their essence costs, stored/active rewards, character ZOI effects, and station recipe sets
    # (world/node_relic_catalog.h). Missing, NodeRelicCatalog::load warns and node relics give no reward.
    node-relics.json
    # Mayoral elections: retail's election definitions (t59), the ranked-choice limit (t102) and each node's definition and
    # minimum citizens (t57), written by design generator (docs/mayor-elections.md). Missing, the elections are off.
    mayor-elections.json
    # What a mayor may order: the 36 commodities, every region's recipes with their ranges, material slots and biomes, read
    # from the CacheDB by design generator and checked against retail's own ClientUpdateBuyOrderData
    # (docs/buy-orders.md "Biomes").
    # BuyOrderCatalog::load throws without it and the buy orders stay off.
    buy-order-commodities.json
    # The Summoner's three pets: the actor each Pet.Summon effect puts into
    # the world, joined to the installed client's paks by
    # design generator (world/pet_catalog.h, DesignLibrary::pet_catalog).
    # Missing, a summon's effect stands on the character and no pet appears.
    pet-classes.json
    # The crate trade between Aven's End and Briarmoor: the Artisan Commodity
    # Vendor's store and inputs and the two outposts, written from the
    # CacheDB export by design generator
    # (world/trade_catalog.h, docs/trading.md). Missing, the two traders
    # stand there with no InteractableComponent and open no store.
    trade-routes.json
    # NPC dialogues, the graph G walks (world/dialogue_catalog.h), written
    # from CacheDB by design generator. Missing, G on a trader
    # opens nothing.
    dialogues.json
    # The action responses that move the player (EActionResponse::Teleport)
    # and where each goes, and the PlayerInteractionDefs whose use ends in
    # one -- the Elevator Attendants' "Ok." and F in the Anvils
    # (world/action_teleports.h, docs/elevators.md), written from CacheDB by
    # design generator. Missing, they move nobody.
    action-teleports.json
    # The action responses that play an ability (EActionResponse::PlayAbility) -- the Memorial Site's prayer
    # (world/play_ability_responses.h, docs/memorial-site-prayer.md), written by design generator.
    # Missing, no dialogue choice plays an ability.
    play-ability-responses.json
    # The emote words and the abilities they play (features/players/data/emote_commands.h,
    # docs/emotes.md), from CacheDB t104 by design generator. Missing, /wave plays nothing.
    emotes.json
    # The reagent and equipment vendors of the six starting areas: their
    # ICDs, stock and prices, and what they pay for an item
    # (world/vendor_catalog.h, docs/trading.md "Vendors"), written by
    # design generator. Missing, they stand with
    # no InteractableComponent and open no store.
    vendors.json
    # The ten harbours: their NPCs, ICDs, stores, stations and crate trade
    # (world/harbour_catalog.h, docs/harbours.md), written by
    # design generator. Missing, no harbour stands.
    harbours.json
    # The node-level gates of the node layouts' own population
    # (config/monsters/populations/node-layouts.json: each node's guards,
    # townsfolk and creature rings), written by
    # design generator (docs/monster-population.md,
    # "Node layouts' own population"). Missing, that population is not stood.
    node-layout-gates.json
    # The nine node-level offset curves and which population guid uses which
    # (world/dynamic_level.h, docs/monster-population.md "Dynamic level").
    # Missing, a dynamic row stands at its rolled level and sends no offset.
    dynamic-level-curves.json
    # The guild's rules: FGuildGenericRecord's capacity, cooldown, invite time and default ranks, the XP per level, the points a level grants and the
    # guild skill tree with each rank's cost and capacity bonus (features/guilds/data/guild_catalog.h, docs/guilds.md "Design data"), written by
    # design generator. Missing, the server runs without guilds.
    guilds.json
    # The T1 processing and crafting stations of the six starting areas
    # (world/crafting_catalog.h, docs/crafting.md C1), written by
    # design generator. Missing, only the crate
    # trade's eight stations stand.
    crafting-stations.json
    # The station definitions of every tier (t76 queue_size among them): the
    # plot stations' processing queue cap reads them by the class path's asset
    # name (features/crafting/data/crafting_recipe_catalog.h StationQueueSizes).
    crafting-station-defs.json
    # Their recipes: what a 943 at one of them takes and makes
    # (world/crafting_recipes.h, docs/crafting.md C2), written by
    # design generator, schema
    # "crafting-recipes/1". Renamed from crafting-recipes.json in the
    # develop sync: that name is develop's raw recipe export now (above).
    # Missing, the profession stations stand and open, and refuse every
    # craft.
    crafting-station-recipes.json
    # Their commission boards and turn-in boxes, and what each board offers
    # (world/commission_catalog.h, docs/crafting.md C5), written by
    # design generator. Missing, no board stands.
    commissions.json
    # What each commission board a node stands offers, by the board's t61 record: Artisan's by the biome of the node's
    # zone of influence, Hunting's and Adventure's by node and node level (by_node), each with its own per_board and
    # refresh_minutes (features/commissions/data/node_board_offers.h, docs/crafting.md 2.4), written by
    # design generator. Missing, a node's board opens empty.
    node-board-offers.json
    # What an item does when it is used -- the ability a food, a potion or a
    # scroll casts, a loot box's reward table -- and the reward tables it
    # rolls (items/item_activation_catalog.h, items/loot_tables.h;
    # docs/crafting.md, "Consumables and reward chests"), written by
    # design generator. Missing, using a consumable
    # is logged and ignored and the client answers "Ability not loaded".
    item-activations.json
    reward-tables.json
    # What each creature's death rolls: every class's own reward tables
    # (Blueprint Rewards, then its population instance's and asset's), the
    # zones of influence and points of interest whose creatures roll more,
    # the glint tiers the loot pays out in and every t255 table they reach
    # (items/creature_loot.h, docs/mob-drops.md), written by
    # design generator. Missing, a creature dies and
    # drops nothing.
    creature-loot.json
    # Which ZOI and POI a creature's spawn point is painted in: the client's
    # two area maps, voxel for voxel (items/creature_loot.h CreatureZoneMap),
    # written by design generator. Missing, no
    # creature rolls a zone's tables.
    creature-zones.json
    # The starting areas' characters: their names, looks, voices, facing,
    # ICDs and dialogues (world/starter_npc_catalog.h, docs/starter-quests.md),
    # written by design generator. Missing, they stand
    # as world.json has them, nameless and mute.
    starter-npcs.json
    # Archive layout NPC dressing; merged into the starter catalog, not another population system.
    node-layout-npcs.json
    # The discarded starter weapons and tools lying at both starts
    # (world/world_pickups.h, docs/starter-quests.md), written by
    # design generator. Missing, nothing lies there.
    world-pickups.json
    # The objects the starting areas' quests are done at, and the other
    # interactable objects standing there: their ICDs, PIDs, actor defs and
    # placements (world/quest_objects.h, docs/starter-quests.md "Quest
    # objects"), written by design generator. Missing,
    # none stands and every quest that needs one stops at it.
    quest-objects.json
    world-props.json
    # The starting areas' story quests: the zones' grants (1400, 1401), the
    # quests the characters offer, their objectives, actions and reward
    # tables (world/story_quest_catalog.h, docs/starter-quests.md), written by
    # design generator. Missing, no quest is granted or
    # offered and every quest NPC's greeting is all it says.
    story-quests.json
    # The ships, the Rowboat and the harbours that take them: the vessels,
    # their deeds and deployables, the ship parts and fish tanks and the ids
    # the boat code names (world/boats/boat_catalog.h, docs/boats.md), written
    # by design generator. Missing, no harbour window opens and no
    # boat sails.
    boats.json
    # The two starting areas and their player starts (t293, t225): where a
    # character with no checkpoint begins, by the area its creation picked
    # (world/starting_zones.h), written by
    # design generator. Missing, every character
    # begins at the configured spawn.
    starting-zones.json
    # Sport fishing (docs/sport-fishing.md): species, crates, lures, rods, the fish's problems, the
    # grounds and the timings, written by design generator. Missing, nobody can
    # sport-fish (every cast refused, logged).
    sport-fishing.json
    # AFK fishing: the 11 interactions by region, the ZOI regions, the rods' tiers and the cast's montage
    # sections (design generator, docs/fishing.md). Missing, Cast Fishing Pole is refused.
    fishing.json
    # The world's water: the 5,204 swim volumes (WaterPPV_C), the 2 anti volumes and the bodies they are laid along
    # (tools/pak blueprint_export --water; world/water_volumes.h, docs/fishing.md "Where you can fish"). Missing, a
    # cast is checked against the navmesh's water floors, or not at all.
    water-volumes.json
    # The world's Env_Hit_Volume_C actors, lava and the kill floors under Befallen Forge (tools/pak blueprint_export --env-hit;
    # features/players/data/env_hit_volumes.h, docs/env-hit-volumes.md). Missing, no lava burns.
    env-hit-volumes.json
    # Which recipe an item teaches (FItemRecord.LearnableRecipeIds), written by
    # design generator (features/crafting/data/recipe_items.h).
    # Missing, a recipe item is consumed and teaches nothing.
    recipe-items.json
    # What a Deconstruction Kit takes apart and gives back: the kits' four numbers, the gear with its recipe, grade and
    # certification flag, and the temper bonus tables, written by design generator
    # (features/deconstruction/data/deconstruction_catalog.h). Missing, no item is a kit and every request is refused.
    item-deconstruction.json
    # Gear enchanting: the level table, the item, scroll and charm defs, the grade multipliers, the percent stats and
    # the enchantable items (design generator, docs/enchanting.md;
    # features/enchanting/data/enchanting_catalog.h).
    enchanting.json
    # The 244 freehold estates of Verra_World_Master: record ids, names, the ReplicationID each travels under on the
    # GameState and the box each fills in the world (features/freeholds/data/freehold_estate_catalog.h), written by
    # design generator. Missing, no estate is known.
    freehold-estates.json
    # The freehold's 37 Rooting Balls and what each plants: the item, the Deployable record, the GatherableActorDef, the states it grows
    # between, its footprint and its route (features/freeholds/data/freehold_plant_catalog.h), written by
    # design generator. Missing, no Rooting Ball is known.
    freehold-plantables.json
    # The six Destiny tracks: root quest, skill tree, track quest, the 8 task quests and the milestones with their reward items, as the
    # DestinySystem record names them (design generator, docs/destinies.md; features/destinies/data/destiny_catalog.h). Missing,
    # the Destinies window is answered with no tracks.
    destinies.json
    # The roads: the world's and the node towns' road actors, their spline points and transforms (tools/pak
    # blueprint_export --roads), and what each preset gives at each node level, with the platform level each node
    # definition names (design generator; world/road_network.h, docs/mounts.md "Roads"). Missing either, no
    # road is known and no mount gets the road buff.
    roads.json
    road-presets.json
    # The 13 ZOI rows that carry an entry rule: the alignments a character is given on entering and the actor effects the zone applies,
    # read out of CacheDB t363 by design generator (docs/lawless-zones.md; features/lawless/data/lawless_zones.h). Missing, no
    # lawless zone is known.
    zoi-entry-rules.json
    # The client's wars, their phases, victory point tables and declaration charges (design generator out of CacheDB
    # t342, t346, t347, t352; features/wars/data/war_catalog.h). Missing, no war can be declared.
    wars.json
    # The world's random events and the Harbinger as the client's quest-v2 data has them: the calendar's slots, the
    # quests, their objectives and actions, the toasts and the reward tables, written by
    # design generator (features/dynamic_events/data/world_event_catalog.h). Their creatures are
    # config/monsters/populations/world-event-sets.json, which aoc_monster_blueprints deploys with the populations.
    world-events.json
    pvp-rules.json
    pet-rules.json
    harbinger-rules.json
    # The ids the Arise client mod adds to four of the client's lists in its memory: the Rooting Balls to the three Farming
    # stations' and their seeds to Farming_Vendor_T1's (features/client_mod/data/list_additions.h, docs/mod-protocol.md
    # `lists:`), written by design generator. Missing, the mod is answered `lists:0 0` and adds
    # nothing.
    client-list-additions.json
)
# An ALL target rather than POST_BUILD on aoc_server, because POST_BUILD only
# runs when the target actually links. A re-exported record changes no source
# file, so the server stayed up to date, the copy never ran, and the build
# went on shipping the records from before the export -- which is how a
# corrected `ability-gates.json` sat in the repository while the deployed
# server scheduled Firebolt's second cast 2.8 seconds late. The NPC roster
# below already had it right; `copy_if_different` keeps the rerun free.
set(AOC_GAME_DATA_DIR "${CMAKE_CURRENT_SOURCE_DIR}" CACHE PATH
    "Directory holding extracted retail design/ and config/monsters/blueprints/ (optional in standalone core builds)")

add_custom_target(aoc_design_records ALL
    COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:aoc_server>/design"
    COMMENT "Deploying design data beside aoc_server"
    VERBATIM
)
foreach(_design_record IN LISTS AOC_DESIGN_RECORDS)
    if(EXISTS "${AOC_GAME_DATA_DIR}/design/${_design_record}")
        add_custom_command(TARGET aoc_design_records POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    "${AOC_GAME_DATA_DIR}/design/${_design_record}"
                    "$<TARGET_FILE_DIR:aoc_server>/design/${_design_record}"
            VERBATIM
        )
    endif()
endforeach()
# The server depends on its records, not the other way round, the same as
# the roster and the Blueprint exports below. ALL alone reaches only a build
# of everything: scripts/build.ps1 builds `--target aoc_server` by name, and
# with the dependency the other way a PowerShell build shipped a server and
# none of its design data (#27). The generator expression names the server's
# directory without waiting on the server; the directory is made first.
# tools/test_design_records.py holds the direction.
add_dependencies(aoc_server aoc_design_records)

# Keep world placements available even when the server is launched outside
# the checkout. The ALL target also refreshes data-only roster changes. The
# crate trade's own rules (config/trade.json, world/trade_catalog.h) go with
# them. So do develop's two tuning files (AOC_GATHERING_TUNING and
# AOC_PLOTS_TUNING, config/dev_settings.h), which the server resolves under
# config/ beside itself like the rest: both ship off (retail), and a missing
# one is retail too, but without a deployed copy there is none to switch on.
add_custom_target(aoc_npc_config ALL
    COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:aoc_server>/config"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/config/npcs.json"
            "$<TARGET_FILE_DIR:aoc_server>/config/npcs.json"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/config/trade.json"
            "$<TARGET_FILE_DIR:aoc_server>/config/trade.json"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/config/crafting.json"
            "$<TARGET_FILE_DIR:aoc_server>/config/crafting.json"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/config/harbours.json"
            "$<TARGET_FILE_DIR:aoc_server>/config/harbours.json"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/config/fishing.json"
            "$<TARGET_FILE_DIR:aoc_server>/config/fishing.json"
    # Item durability's switches (world/durability_settings.h, docs/durability.md): retail as shipped.
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/config/durability.json"
            "$<TARGET_FILE_DIR:aoc_server>/config/durability.json"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/config/boats.json"
            "$<TARGET_FILE_DIR:aoc_server>/config/boats.json"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/config/sport-fishing.json"
            "$<TARGET_FILE_DIR:aoc_server>/config/sport-fishing.json"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/config/story-quests.json"
            "$<TARGET_FILE_DIR:aoc_server>/config/story-quests.json"
    # The time of day's switches (world/world_time_settings.h, docs/time-of-day.md): off as shipped, which is
    # the client's own clock from the one ClientSetTime at login, as before the world clock existed.
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/config/world-time.json"
            "$<TARGET_FILE_DIR:aoc_server>/config/world-time.json"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/config/gathering-tuning.json"
            "$<TARGET_FILE_DIR:aoc_server>/config/gathering-tuning.json"
    # The owner's rune rule (items/items_tuning.h, docs/inventory-domain.md "Runes stack per rarity tier"): ON as shipped.
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/config/items-tuning.json"
            "$<TARGET_FILE_DIR:aoc_server>/config/items-tuning.json"
    # The item givers a GM can place (features/item_givers/data/item_giver_config.h): missing, none can be.
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/config/item-givers.json"
            "$<TARGET_FILE_DIR:aoc_server>/config/item-givers.json"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/config/plots-tuning.json"
            "$<TARGET_FILE_DIR:aoc_server>/config/plots-tuning.json"
    # The nodes' own settings (features/nodes/data/node_settings.h, protocol notes "A minimum level"):
    # minimum_level 1 as shipped, read at every start. Missing, it is 0 -- no node is raised.
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/config/nodes.json"
            "$<TARGET_FILE_DIR:aoc_server>/config/nodes.json"
    # Weekly freehold upkeep settings (features/freeholds/data/freehold_upkeep_settings.h).
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/config/freeholds.json"
            "$<TARGET_FILE_DIR:aoc_server>/config/freeholds.json"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/config/citizenship.json"
            "$<TARGET_FILE_DIR:aoc_server>/config/citizenship.json"
    # Mayoral elections (features/elections, docs/mayor-elections.md): the off switch and this server's knobs, read at
    # every start. Missing, the elections are off.
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/config/elections.json"
            "$<TARGET_FILE_DIR:aoc_server>/config/elections.json"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/config/creature-ai.json"
            "$<TARGET_FILE_DIR:aoc_server>/config/creature-ai.json"
    # Each mount class's level, stat lists and death lifespan, and the mount health switches (tools/mount_stats.py,
    # world/mount_vitals.h, docs/mounts.md "Health"). Missing, every mount keeps the one 1179 sheet it had before.
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/config/mount-stats.json"
            "$<TARGET_FILE_DIR:aoc_server>/config/mount-stats.json"
    # The road buff's switch and its fitted distances (world/road_network.h RoadSettings, docs/mounts.md "Roads"):
    # on as shipped. Missing, the defaults, which are on.
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/config/roads.json"
            "$<TARGET_FILE_DIR:aoc_server>/config/roads.json"
    # The lifts' switches (world/elevator_catalog.h ElevatorSettings, docs/elevators.md "The lifts"): on by
    # default; the shafts themselves are config/world/elevators.json, which aoc_world_objects deploys.
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/config/elevators.json"
            "$<TARGET_FILE_DIR:aoc_server>/config/elevators.json"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/config/design-corrections.json"
            "$<TARGET_FILE_DIR:aoc_server>/config/design-corrections.json"
    # The world events' operator file (features/dynamic_events, design generator): enabled true
    # and the schedule manual as shipped -- GM starts only (!worldevent start), nothing on its own.
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/config/world-events.json"
            "$<TARGET_FILE_DIR:aoc_server>/config/world-events.json"
    # How much of each population region stands (world/population_density.h): our tuning for the busy places.
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/config/population-density.json"
            "$<TARGET_FILE_DIR:aoc_server>/config/population-density.json"
    # Combat/caravan balance and dynamic population/economy auto-tuner configs (features/live_rates, docs/dev-settings.md).
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/config/balance.json"
            "$<TARGET_FILE_DIR:aoc_server>/config/balance.json"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/config/dynamic-tuning.json"
            "$<TARGET_FILE_DIR:aoc_server>/config/dynamic-tuning.json"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/config/lawless.json"
            "$<TARGET_FILE_DIR:aoc_server>/config/lawless.json"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/config/recipe-cost-patches.json"
            "$<TARGET_FILE_DIR:aoc_server>/config/recipe-cost-patches.json"
    COMMENT "Deploying NPC roster, trade, crafting, story-quest, tuning and creature AI rules beside aoc_server"
    VERBATIM
)
add_dependencies(aoc_server aoc_npc_config)
if(TARGET aoc_anticheat_config)
    add_dependencies(aoc_anticheat_config aoc_npc_config)
    add_dependencies(aoc_server aoc_anticheat_config)
endif()

# The main landscape's heights (world/terrain_heights.h), which keep a chasing or walking creature on
# the ground: assets/terrain/verra-heights.tar.xz, kept in Git LFS, unpacked beside aoc_server as
# terrain/verra-heights.bin when it changes (cmake/deploy_terrain.cmake). The node towns' own landscapes
# (world/platform_heights.h), which say where water really is inside a town, come the same way:
# assets/terrain/node-platform-heights.tar.xz. Without git-lfs an archive is a pointer file and is
# skipped with a warning (docs/terrain-heights.md).
add_custom_target(aoc_terrain ALL
    COMMAND ${CMAKE_COMMAND}
            "-DARCHIVE=${AOC_GAME_DATA_DIR}/assets/terrain/verra-heights.tar.xz"
            "-DDEST=$<TARGET_FILE_DIR:aoc_server>/terrain"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/deploy_terrain.cmake"
    COMMAND ${CMAKE_COMMAND}
            "-DARCHIVE=${AOC_GAME_DATA_DIR}/assets/terrain/node-platform-heights.tar.xz"
            "-DDEST=$<TARGET_FILE_DIR:aoc_server>/terrain"
            -DNAME=node-platform-heights
            -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/deploy_terrain.cmake"
    COMMAND ${CMAKE_COMMAND}
            "-DARCHIVE=${AOC_GAME_DATA_DIR}/assets/terrain/verra-holes.tar.xz"
            "-DDEST=$<TARGET_FILE_DIR:aoc_server>/terrain"
            -DNAME=verra-holes
            -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/deploy_terrain.cmake"
    COMMAND ${CMAKE_COMMAND}
            "-DARCHIVE=${AOC_GAME_DATA_DIR}/assets/terrain/verra-secondary-landscapes.tar.xz"
            "-DDEST=$<TARGET_FILE_DIR:aoc_server>/terrain"
            -DNAME=verra-secondary-landscapes
            -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/deploy_terrain.cmake"
    COMMENT "Deploying the landscape heights beside aoc_server"
    VERBATIM
)
add_dependencies(aoc_server aoc_terrain)

# Every structure on the landscape that blocks a pawn -- rocks, cliffs, ruins, walls, floors -- for the
# ground under a creature (world/structure_collision.h, world/world_ground.h): assets/collision/
# verra-collision.tar.xz, kept in Git LFS, unpacked beside aoc_server as collision/verra-collision.bin
# when it changes (cmake/deploy_collision.cmake). Without git-lfs the archive is a pointer file and is
# skipped with a warning (docs/structure-collision.md).
add_custom_target(aoc_collision ALL
    COMMAND ${CMAKE_COMMAND}
            "-DARCHIVE=${AOC_GAME_DATA_DIR}/assets/collision/verra-collision.tar.xz"
            "-DDEST=$<TARGET_FILE_DIR:aoc_server>/collision"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/deploy_collision.cmake"
    COMMENT "Deploying the structure collision beside aoc_server"
    VERBATIM
)
add_dependencies(aoc_server aoc_collision)

# The world's population, config/monsters/populations/world.json: generated by
# tools/import_population.py, some 70 MB, so kept packed in Git LFS as
# assets/populations/world.tar.xz and unpacked where it always lay -- beside the
# other population files, where every test and tool reads it and from where
# aoc_monster_blueprints copies it beside aoc_server -- whenever the archive
# changes (cmake/deploy_population.cmake). Not tracked there (.gitignore).
add_custom_target(aoc_world_population ALL
    COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:aoc_server>/config/monsters/populations"
    COMMENT "Preparing monster population directory"
    VERBATIM
)
if(EXISTS "${AOC_GAME_DATA_DIR}/assets/populations/world.tar.xz")
    add_custom_command(TARGET aoc_world_population POST_BUILD
        COMMAND ${CMAKE_COMMAND}
                "-DARCHIVE=${AOC_GAME_DATA_DIR}/assets/populations/world.tar.xz"
                "-DDEST=${AOC_GAME_DATA_DIR}/config/monsters/populations"
                "-DSTAMP=${CMAKE_CURRENT_BINARY_DIR}/world-population.tar.xz.sha256"
                -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/deploy_population.cmake"
        VERBATIM
    )
endif()
if(EXISTS "${AOC_GAME_DATA_DIR}/assets/populations/node-layouts.tar.xz")
    add_custom_command(TARGET aoc_world_population POST_BUILD
        COMMAND ${CMAKE_COMMAND}
                "-DARCHIVE=${AOC_GAME_DATA_DIR}/assets/populations/node-layouts.tar.xz"
                "-DDEST=${AOC_GAME_DATA_DIR}/config/monsters/populations"
                "-DSTAMP=${CMAKE_CURRENT_BINARY_DIR}/node-layout-population.tar.xz.sha256"
                "-DPOPULATION_FILE=node-layouts.json"
                -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/deploy_population.cmake"
        VERBATIM
    )
endif()
add_dependencies(aoc_world_data aoc_world_population)

add_custom_target(aoc_monster_blueprints ALL
    COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:aoc_server>/config/monsters/populations"
    COMMENT "Deploying monster population and blueprint JSON exports when game data is present"
    VERBATIM
)
if(EXISTS "${AOC_GAME_DATA_DIR}/config/monsters/populations")
    add_custom_command(TARGET aoc_monster_blueprints POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_directory
                "${AOC_GAME_DATA_DIR}/config/monsters/populations"
                "$<TARGET_FILE_DIR:aoc_server>/config/monsters/populations"
        VERBATIM
    )
endif()
if(EXISTS "${AOC_GAME_DATA_DIR}/config/monsters/npc-attacks.json")
    add_custom_command(TARGET aoc_monster_blueprints POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${AOC_GAME_DATA_DIR}/config/monsters/npc-attacks.json"
                "$<TARGET_FILE_DIR:aoc_server>/config/monsters/npc-attacks.json"
        VERBATIM
    )
endif()
if(EXISTS "${AOC_GAME_DATA_DIR}/config/monsters/blueprints")
    add_custom_command(TARGET aoc_monster_blueprints POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_directory
                "${AOC_GAME_DATA_DIR}/config/monsters/blueprints"
                "$<TARGET_FILE_DIR:aoc_server>/config/monsters/blueprints"
        VERBATIM
    )
endif()
add_dependencies(aoc_monster_blueprints aoc_world_population)
add_dependencies(aoc_server aoc_monster_blueprints)

add_custom_target(aoc_world_objects ALL
    COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:aoc_server>/config/world"
    COMMENT "Deploying world object placements when game data is present"
    VERBATIM
)
if(EXISTS "${AOC_GAME_DATA_DIR}/config/world")
    add_custom_command(TARGET aoc_world_objects POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_directory
                "${AOC_GAME_DATA_DIR}/config/world"
                "$<TARGET_FILE_DIR:aoc_server>/config/world"
        VERBATIM
    )
endif()
add_dependencies(aoc_server aoc_world_objects)

# ── Tether server (standalone UDP ARQ executable) ───────────────────────────
# The launcher ships this one binary to every player's PC (docs/tether-distribution.md),
# so it must run without a DLL or .so of ours beside it. Hence:
#  - no aoc_config / aoc_util (they pull ics_protos = protobuf + grpc, and
#    OpenSSL); the two sources it really uses, dev_settings.cpp and
#    host_port.cpp, are compiled in directly;
#  - spdlog and fmt as headers only: the packaged spdlog ships no bundled fmt,
#    so spdlog runs header-only on the external fmt's headers. spdlog::spdlog
#    itself is deliberately NOT linked: it would add SPDLOG_COMPILED_LIB and,
#    on vcpkg's x64-windows, SPDLOG_SHARED_LIB;
#  - static C++ runtime (-static-libstdc++/-static-libgcc, /MT).
add_executable(tether_server
    src/tether_server_main.cpp
    src/services/tether/tether_service.cpp
    src/services/tether/tether_service.h
    src/config/dev_settings.cpp
    src/util/host_port.cpp
)

get_target_property(_tether_spdlog_inc spdlog::spdlog INTERFACE_INCLUDE_DIRECTORIES)
target_include_directories(tether_server PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${_tether_spdlog_inc}
)
target_compile_definitions(tether_server PRIVATE SPDLOG_HEADER_ONLY SPDLOG_FMT_EXTERNAL)

target_link_libraries(tether_server
    PRIVATE
        fmt::fmt-header-only
        nlohmann_json::nlohmann_json)

if(WIN32)
    target_link_libraries(tether_server PRIVATE ws2_32)
endif()

target_compile_features(tether_server PRIVATE cxx_std_20)

if(MSVC)
    target_compile_definitions(tether_server PRIVATE
        _CRT_SECURE_NO_WARNINGS
        WIN32_LEAN_AND_MEAN
        NOMINMAX
        _WIN32_WINNT=0x0A00
    )
    # /MT (Debug: /MTd): nothing is linked from vcpkg's /MD libraries any more,
    # so the dynamic triplet cannot mix runtimes into this target.
    set_target_properties(tether_server PROPERTIES
        MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
elseif(UNIX)
    target_link_options(tether_server PRIVATE -static-libstdc++ -static-libgcc)
endif()

set_target_properties(tether_server PROPERTIES FOLDER "Servers")

# ── Launcher GUI application ─────────────────────────────────────────────────
# Self-contained Win32 GUI.  Reads config\paths.json for the game exe path
# and config\server.json for auth_server_host/auth_server_port/tether_port.
# No gRPC or protobuf dependency — only WinInet (wininet.lib) + nlohmann_json.
if(WIN32)
    add_executable(launcher WIN32
        src/launcher_main.cpp
    )
    target_include_directories(launcher PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
    )
    target_link_libraries(launcher
        PRIVATE
            nlohmann_json::nlohmann_json
            wininet
            aoc_util
    )
    target_compile_features(launcher PRIVATE cxx_std_20)
    target_compile_definitions(launcher PRIVATE
        _CRT_SECURE_NO_WARNINGS
        WIN32_LEAN_AND_MEAN
        NOMINMAX
        _WIN32_WINNT=0x0A00
    )
    set_target_properties(launcher PROPERTIES FOLDER "Tools")
endif()

# So it can include net/ and protocol/ by the same spelling everything else
# uses. Without this it reached for `../net/...`, which broke the moment the
# header moved into a subdirectory.
# ── test_player_controller_builder (Phase 3.6 smoke test) ───────────────────
# Standalone executable that calls the PlayerController builder with a
# default profile and prints diagnostics about the output.  Compiles the
# builder + its dependencies directly (no server runtime needed).
add_executable(test_player_controller_builder
    src/tests/test_player_controller_builder.cpp
    src/protocol/actors/player_controller.cpp
)
target_link_libraries(test_player_controller_builder PRIVATE aoc_emit_codecs)
target_compile_features(test_player_controller_builder PRIVATE cxx_std_20)
target_include_directories(test_player_controller_builder PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)
if(MSVC)
    target_compile_definitions(test_player_controller_builder PRIVATE
        _CRT_SECURE_NO_WARNINGS
        WIN32_LEAN_AND_MEAN
        NOMINMAX
    )
endif()
set_target_properties(test_player_controller_builder PROPERTIES FOLDER "Tools")

# ── test_packet_parser (Session A byte-identity test) ────────────────────────
# Standalone executable that parses known captured packets through the new
# C++ packet_parser and verifies structure matches our Python reference.
# Exit criterion for the live-server implementation plan's Session A.
add_executable(test_packet_parser
    src/tests/test_packet_parser.cpp
    src/protocol/wire/packet_parser.cpp
)
target_link_libraries(test_packet_parser PRIVATE aoc_emit_codecs aoc_connection)
target_compile_features(test_packet_parser PRIVATE cxx_std_20)
target_include_directories(test_packet_parser PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)
if(MSVC)
    target_compile_definitions(test_packet_parser PRIVATE
        _CRT_SECURE_NO_WARNINGS
        WIN32_LEAN_AND_MEAN
        NOMINMAX
    )
endif()
set_target_properties(test_packet_parser PROPERTIES FOLDER "Tools")


# ── test_replayout_codecs (Phase II RepLayout primitive round-trips) ─────────
add_executable(test_replayout_codecs
    src/tests/test_replayout_codecs.cpp
    src/protocol/emit/replayout/catalog.cpp
    src/protocol/emit/replayout/encoder.cpp
    src/protocol/emit/replayout/decoder.cpp
    src/protocol/emit/replayout/encoders/fstring_codec.cpp
    src/protocol/emit/replayout/encoders/scalar_codec.cpp
    src/protocol/emit/replayout/encoders/fobject_codec.cpp
    src/protocol/emit/replayout/encoders/fstruct_codec.cpp
)
target_compile_features(test_replayout_codecs PRIVATE cxx_std_20)
target_include_directories(test_replayout_codecs PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_link_libraries(test_replayout_codecs PRIVATE spdlog::spdlog aoc_emit_codecs)
if(MSVC)
    target_compile_definitions(test_replayout_codecs PRIVATE
        _CRT_SECURE_NO_WARNINGS
        WIN32_LEAN_AND_MEAN
        NOMINMAX
    )
endif()
set_target_properties(test_replayout_codecs PROPERTIES FOLDER "Tools")








# ── test_simulation (Session D exit-criterion test) ──────────────────────────
# Verifies the world/simulation layer operates in isolation: event bus,
# actor registry, mutations fire correct events with correct ordering.
# No replication layer instantiated — per architectural correction 1.
add_executable(test_simulation
    src/tests/test_simulation.cpp
    src/world/events/world_events.cpp
    src/world/simulation/actor_registry.cpp
)
target_compile_features(test_simulation PRIVATE cxx_std_20)
target_include_directories(test_simulation PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_link_libraries(test_simulation PRIVATE spdlog::spdlog aoc_emit_codecs)
if(MSVC)
    target_compile_definitions(test_simulation PRIVATE
        _CRT_SECURE_NO_WARNINGS
        WIN32_LEAN_AND_MEAN
        NOMINMAX
    )
endif()
set_target_properties(test_simulation PROPERTIES FOLDER "Tools")

# ── test_replication (Session D' exit-criterion test) ────────────────────────
# Wires simulation + replication end-to-end with a mock PacketEmitter to
# verify event-driven packet generation flows correctly.
add_executable(test_replication
    src/tests/test_replication.cpp
    src/world/events/world_events.cpp
    src/world/simulation/actor_registry.cpp
    src/world/replication/visibility_manager.cpp
    src/world/replication/broadcast_manager.cpp
)
target_compile_features(test_replication PRIVATE cxx_std_20)
target_include_directories(test_replication PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_link_libraries(test_replication PRIVATE spdlog::spdlog aoc_emit_codecs)
if(MSVC)
    target_compile_definitions(test_replication PRIVATE
        _CRT_SECURE_NO_WARNINGS
        WIN32_LEAN_AND_MEAN
        NOMINMAX
    )
endif()
set_target_properties(test_replication PROPERTIES FOLDER "Tools")

# ── test_dispatcher (Session E exit-criterion test) ──────────────────────────
# Drives the OpcodeDispatcher with a sequence of simulated packets and
# verifies the ClientSession advances through its phases in the correct
# order.  Proves the Session-Layer state machine is wired correctly before
# real wire-format parsing gets plugged in at Session F.
add_executable(test_dispatcher
    src/tests/test_dispatcher.cpp
    src/net/connection/session_registry.cpp
    src/net/connection/opcode_dispatcher.cpp
    src/world/events/world_events.cpp
)
target_compile_features(test_dispatcher PRIVATE cxx_std_20)
target_include_directories(test_dispatcher PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_link_libraries(test_dispatcher PRIVATE spdlog::spdlog aoc_net_guids aoc_emit_codecs aoc_connection)
if(MSVC)
    target_compile_definitions(test_dispatcher PRIVATE
        _CRT_SECURE_NO_WARNINGS
        WIN32_LEAN_AND_MEAN
        NOMINMAX
    )
endif()
set_target_properties(test_dispatcher PROPERTIES FOLDER "Tools")

# ── test_live_server (Session F exit-criterion test) ─────────────────────────
# Wires up LiveWorld end-to-end with SessionRegistry + OpcodeDispatcher +
# ActorRegistry + VisibilityManager + BroadcastManager + (RecordingEmitter or
# UdpPacketEmitter) and drives it through a realistic client lifecycle.  Proves
# that when Config::enable_live_world is set on GameServer, the integrated
# pipeline works end-to-end without the UDP stack — handshake → login → join →
# spawn → delta → destroy all flow through the correct components.
set(AOC_LIVE_WORLD_TEST_SOURCES
    src/net/connection/session_registry.cpp
    src/net/connection/opcode_dispatcher.cpp
    src/net/emitters/udp_packet_emitter.cpp
    src/net/live_world.cpp
    src/world/events/world_events.cpp
    src/world/simulation/actor_registry.cpp
    src/world/replication/visibility_manager.cpp
    src/world/replication/broadcast_manager.cpp
    src/protocol/schema/actor_schema.cpp
    src/protocol/schema/schema_registry.cpp
    src/protocol/schema/pc_schema.cpp
    src/protocol/schema/pawn_schema.cpp
    src/protocol/schema/player_state_schema.cpp
    src/protocol/emit/actor_builder.cpp
)
add_executable(test_live_server src/tests/test_live_server.cpp ${AOC_LIVE_WORLD_TEST_SOURCES})
target_compile_features(test_live_server PRIVATE cxx_std_20)
target_include_directories(test_live_server PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_link_libraries(test_live_server PRIVATE spdlog::spdlog aoc_net_guids aoc_emit_codecs aoc_connection)
if(MSVC)
    target_compile_definitions(test_live_server PRIVATE
        _CRT_SECURE_NO_WARNINGS
        WIN32_LEAN_AND_MEAN
        NOMINMAX
    )
endif()
set_target_properties(test_live_server PROPERTIES FOLDER "Tools")

foreach(_live_world_test test_live_world_tick test_live_world_disconnect)
    add_executable(${_live_world_test}
        src/tests/${_live_world_test}.cpp ${AOC_LIVE_WORLD_TEST_SOURCES})
    target_compile_features(${_live_world_test} PRIVATE cxx_std_20)
    target_include_directories(${_live_world_test} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(${_live_world_test} PRIVATE
        spdlog::spdlog aoc_net_guids aoc_emit_codecs aoc_connection)
    if(MSVC)
        target_compile_definitions(${_live_world_test} PRIVATE
            _CRT_SECURE_NO_WARNINGS WIN32_LEAN_AND_MEAN NOMINMAX)
    endif()
    set_target_properties(${_live_world_test} PROPERTIES FOLDER "Tools")
endforeach()


# ── test_package_map_export (Session H.3d structural round-trip) ────────────
add_executable(test_package_map_export
    src/tests/test_package_map_export.cpp
)
target_compile_features(test_package_map_export PRIVATE cxx_std_20)
target_include_directories(test_package_map_export PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_package_map_export PRIVATE spdlog::spdlog aoc_emit_codecs)
if(MSVC)
    target_compile_definitions(test_package_map_export PRIVATE
        _CRT_SECURE_NO_WARNINGS WIN32_LEAN_AND_MEAN NOMINMAX)
endif()
set_target_properties(test_package_map_export PROPERTIES FOLDER "Tools")

# ── test_connection_drivers (one NativeConnectSequencer per client key) ─────
# Links the real sequencer, the driver map and the bootstrap plan data, but
# NOT game_server.h: WorldBootstrapEmitter's ctor/emit_all are stubbed in the
# test itself (its real .cpp includes game_server.h). Registered through
# AOC_TEST_TARGETS below; the TIMEOUT is the backstop for a deadlock.
add_executable(test_connection_drivers
    src/tests/test_connection_drivers.cpp
    src/net/connection/connection_drivers.cpp
    src/net/connection/driver_wake_schedule.cpp
    src/net/connection/native_connect_sequencer.cpp
    src/net/world_bootstrap_plan.cpp
)
target_include_directories(test_connection_drivers PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_connection_drivers PRIVATE spdlog::spdlog Threads::Threads)
if(MSVC)
    target_compile_definitions(test_connection_drivers PRIVATE
        _CRT_SECURE_NO_WARNINGS WIN32_LEAN_AND_MEAN NOMINMAX)
endif()

# ── test_inbound_queue (the game socket's datagrams to the combat thread) ───
# Header-only queue (net/connection/inbound_queue.h); registered through AOC_TEST_TARGETS below.
add_executable(test_inbound_queue src/tests/test_inbound_queue.cpp)
target_include_directories(test_inbound_queue PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_inbound_queue PRIVATE Threads::Threads)
if(WIN32)
    target_link_libraries(test_inbound_queue PRIVATE ws2_32)
    target_compile_definitions(test_inbound_queue PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
endif()

# ── test_world_bootstrap_stop (the plan walk honours a stop request) ────────
# Links only the walk (world_bootstrap_walk.cpp, host interface only);
# dispatch_one is stubbed in the test because its real .cpp includes
# game_server.h. Registered through AOC_TEST_TARGETS below.
add_executable(test_world_bootstrap_stop
    src/tests/test_world_bootstrap_stop.cpp
    src/net/emitters/world_bootstrap_walk.cpp
)
target_include_directories(test_world_bootstrap_stop PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_world_bootstrap_stop PRIVATE spdlog::spdlog Threads::Threads)
if(MSVC)
    target_compile_definitions(test_world_bootstrap_stop PRIVATE
        _CRT_SECURE_NO_WARNINGS WIN32_LEAN_AND_MEAN NOMINMAX)
endif()







# ── test_move_stream (the owner's move stream: velocity between neighbouring moves; header-only
# src/features/players/net/move_stream.h, docs/remote-players.md "Movement") ───────────────────────────
add_executable(test_move_stream src/tests/test_move_stream.cpp)
target_include_directories(test_move_stream PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)

# ── test_fall_tracker (retail's fall tick rebuilt from the owner's own moves: start, impact speed, time at terminal;
# header-only src/features/players/net/fall_tracker.h, docs/fall-damage.md) ───────────────────────────
add_executable(test_fall_tracker src/tests/test_fall_tracker.cpp)
target_include_directories(test_fall_tracker PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)

# ── test_bit_copy (ue5::copy_bits, BunchWriter::write_bit_range and OutgoingPacketBuilder::append against the
# bit-at-a-time loops they replaced, fuzzed) ─────────────────────────────────
add_executable(test_bit_copy src/tests/test_bit_copy.cpp)
target_include_directories(test_bit_copy PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_bit_copy PRIVATE aoc_connection aoc_abilities aoc_embersprings aoc_population_channels aoc_player_life aoc_emit_codecs aoc_world_data aoc_items aoc_replay_data aoc_net_guids aoc_gathering)

# ── test_movement_stamp (handle 31 of a pet's, a mount's and a creature's update on the connection's own clock,
# ClientState::movement_stamp, not the server's uptime: #1749, #1795) ─────────────────────────────────
add_executable(test_movement_stamp src/tests/test_movement_stamp.cpp)
target_include_directories(test_movement_stamp PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(test_movement_stamp PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(test_movement_stamp PRIVATE aoc_connection aoc_abilities aoc_embersprings aoc_population_channels aoc_player_life aoc_emit_codecs aoc_world_data aoc_items aoc_replay_data aoc_net_guids aoc_gathering)

# ── bench_remote_players (by hand, NOT a test and not built by `all`: the cost of the movement pass; numbers in
# docs/remote-players.md "Movement cost"). Run:
#   nice -n 19 cmake --build build --target bench_remote_players --parallel 2 && nice -n 19 build/bench_remote_players
add_executable(bench_remote_players EXCLUDE_FROM_ALL
    src/tests/bench_remote_players.cpp
    src/net/npc/npc_emitter.cpp
    src/net/npc/player_body.cpp)
target_link_libraries(bench_remote_players PRIVATE aoc_remote_players aoc_population_channels aoc_mount_link aoc_net_guids)
if(MSVC)
    target_compile_definitions(bench_remote_players PRIVATE
        _CRT_SECURE_NO_WARNINGS WIN32_LEAN_AND_MEAN NOMINMAX)
endif()

# ── test_bit_primitives (ue5::read_bits and ue5::write_bits against the bit-at-a-time loops they replaced, fuzzed)
add_executable(test_bit_primitives src/tests/test_bit_primitives.cpp)
target_include_directories(test_bit_primitives PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_bit_primitives PRIVATE aoc_emit_codecs)


# ── test_breath (the underwater-breath rules: idle = breathing air, the dive, the empty and breathing-again edges,
# the refill landing on exactly the max, clear() and death; src/features/players/data/breath.h, docs/breath.md).
# Registered through AOC_TEST_TARGETS below. ─────────────────────────────────────────
add_executable(test_breath src/tests/test_breath.cpp)
target_link_libraries(test_breath PRIVATE aoc_landscape_floor)











# ── test_crate_ground (what the server decides about a crate on the ground's row: the restore rule, the read-back verdicts of a pick-up whose outcome is not known,
# the expiry's row delete; src/features/commodity_crates/net/crate_ground.h, #646) -- a recording fake, no database; the relay's bodies are pinned by reading the source ──────────────
add_executable(test_crate_ground src/tests/test_crate_ground.cpp)
target_include_directories(test_crate_ground PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_crate_ground PRIVATE aoc_crate_ground)

# ── test_say_routing (who hears a SAY line; header-only say_listeners over the
# connection table; docs/remote-players.md "Chat") ─────────────────────────
add_executable(test_say_routing src/tests/test_say_routing.cpp)
target_include_directories(test_say_routing PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_say_routing PRIVATE aoc_connection)



set(AOC_TEST_TARGETS
    test_shop_handoff
    test_quiet_log_tags
    test_server_log
    test_ambient_ground_check
    test_upkeep_cadence
    test_move_speed_memo
    test_weapon_talent_party_auras
    test_nimble_dance_dispel
    test_protobuf_wire
    test_nav_file_validation
    test_nav_read_ahead
    test_nav_mesh_retry
    test_native_death_scopes
    test_character_native_death
    test_bug_report_ingest
    test_bug_report_notify
    test_player_controller_builder
    test_packet_parser
    test_packet_reader_serialize_int_overflow
    test_replayout_codecs
    test_simulation
    test_replication
    test_dispatcher
    test_live_server
    test_package_map_export
    test_freehold_upkeep
    test_quest_store
    test_covered_spawn_policy
    test_npc_projectile_aim_policy
    test_npc_hit_volume_policy
    test_stat_drain_coefficient
    test_leash_return_policy
    test_character_state_sync_gate
    test_driver_wake_schedule
    test_active_gatherable_views
    test_materialization_spatial_index
    test_population_relevancy_index
    test_zone_visibility_tracker
    test_active_ability_expiry_tracker
    test_effect_clock_index
    test_hate_reverse_index
    test_inbound_move_probe_cache
    test_party_frame_tick_gate
    test_patrol_routes
    test_gm_board_accept
    test_mayor_messages
    test_node_reputations
    test_game_clock
    test_warehouse_store
    test_friends_notice
    test_friends
    test_staging_inventory_repository
    test_corruption_rules
    test_lawless_zone_pins
    test_guild_bank_store
    test_guild_bank_service
    test_buy_order_store
    test_buy_order_turn_in
    test_marketplace_dev_command
    test_marketplace_closure_pins
    test_marketplace_store
    test_marketplace_store_reads
    test_marketplace_worker
    test_marketplace_write
    test_marketplace_plan
    test_marketplace_adoption_db
    test_marketplace_shared
    test_marketplace_async_writes
    test_mail_store
    test_mail_stored_steps
    test_mail
    test_tutorials
    test_tutorial_store
    test_node_maintenance_store
    test_node_mayor_service
    test_wagon_cargo_drop
    test_caravan_relic_recovery
    test_caravan_combat_pins
    test_caravan_event_wiring
    test_gm_wagon_row
    test_vehicle_turn_in
    test_caravan_destroy_store
    test_vehicle_crates
    test_crate_rules
    test_caravan_restore
    test_component_class_export
    test_caravan_wire_shared
    test_caravan_util
    test_name_match
    test_member_status_gate
    test_ability_refusal_gate
    test_leveling_baseline
    test_creature_cost
    test_creature_grid
    test_buff_icon_removal
    test_party_hit_targets
    test_heal_threat_pins
    test_cast_cancel_pins
    test_class_resource_cost_pins
    test_ride_position_pins
    test_rowboat_public_ride
    test_mule_storage_pins
    test_node_level_spawn_pins
    test_gathering_spawn_coverage
    test_population_site_hand_over
    test_atomic_call_sites
    test_item_rarity
    test_sport_fishing_call_sites
    test_corpse_reach
    test_login_refresh_pins
    test_login_weapon_passes
    test_cooldown_modify_pins
    test_player_harm_side_pins
    test_pvp_force_echo_pins
    test_pvp_opt_in_protection
    test_story_abandon_pins
    test_dialogue_exit_pins
    test_quest_spawn_pins
    test_gm_spawn_world_pins
    test_client_restart_chseq
    test_proxy_logger
    test_move_stream
    test_fall_tracker
    test_bit_copy
    test_movement_stamp
    test_bit_primitives
    test_breath
    test_crate_ground
    test_crate_ground_pins
    test_elevator_defaults
    test_say_routing
    test_sc_bunch_parser_edges
    test_xclient_locks
    test_random_hex
    test_tick_schedule
    test_point_grid
    test_tick_workers
    test_wait_ledger
    test_postgres_network_bounds
    test_slow_handler_timer
    test_precise_sleep
    test_secure_random
    test_money_text
    test_entry_tickets
    test_udp_tunnel_crypto
    test_replay_window
    test_handshake_flood
    test_udp_tunnel_loopback
    test_udp_outbox
    test_server_metrics
    test_suspect_log
    test_move_gate
    test_move_judge
    test_parked_cooldowns
    test_parked_effects_persist
    test_gm_send
    test_gm_log_feed
    test_gm_chat_feed
    test_gm_chat_filter
    test_gm_chat_archive
    test_gm_chat_delivery
    test_gm_moderation
    test_gm_chat_ban
    test_gm_permissions
    test_command_metadata
    test_restricted_names
    test_gm_permission_store
    test_gm_development_account
    test_destiny_store
    test_tick_profile
    test_tick_stage_guard
    test_relevancy_tiers
    test_metrics_endpoint
    test_tether_signal_handler
    test_tether_sent_ring
    test_tether_loopback
    test_tether_session_handoff
    test_game_server_stop
    test_death_crate_unknown_outcome
    test_carried_crate_drop
    test_inventory_write_block
    test_gatherable_spawn_worker_db_error
    test_level_visibility_ack_chseq
    test_generator_config
    test_sulv_ack_queue_gate
    test_sulv_scanner
    test_inbound_packet_scratch
    test_npc_walk_speed
    test_contender_floor_cache
    test_handshake_short_datagram
    test_pg_test_template
    test_connection_drivers
    test_inbound_queue
    test_world_bootstrap_stop
    test_db_functions
    test_atomic_purchase
    test_item_ledger_db
    test_boat_atomicity
    test_rowboat_save_after_commit
    test_inventory_store_staged
    test_purse_generation
    test_money_writers
    test_money_tag
    test_money_ledger_db
    test_player_trade_swap_db
    test_position_queue
    test_position_writer
    test_playtime_writer
    test_world_state_batch
    test_npc_class_pair_cache
    test_inventory_cache
    test_item_registry
    test_item_corrections_db
    test_ground_crate_store
    test_account_functions
    test_account_shared_address
    test_device_bans
    test_probation_functions
    test_probation_rules
    test_session_token
    test_username_rules
    test_restart_schedule
    test_xclient_auth
    test_launcher_service
    test_lobby_revocation_gate
    test_character_ownership
    test_character_list_equipment
    test_character_select_equipment
    test_crafting_reward_selection
    test_output_capacity
    test_certification_store
    test_node_tax_codec_edges
    test_citizenship_window_codec_edges
    test_mayor_commission_codec_edges
    test_item_stat_overrides
    test_processing_jobs_edges
    test_construction_codec_edges
    test_npc_placement_box
    test_npc_roster_rules
    test_item_giver_store
    test_store_refusal
    test_npc_reset_triggers
    test_npc_reset_pins
    test_npc_turn_pins
    test_offbalance_rotation_lock_pins
    test_npc_lunge_stop_pins
    test_zero_override_region_pins
    test_crate_quality
    test_actionbar_placement
    test_actionbar_updates
    test_walk_hold
    test_loot_pile_lost_ack
    test_player_ashes_pins
    test_dynamic_scaler
    test_phase2_balance_and_corruption
    test_world_season
    test_attached_character
    test_attached_character_service
    test_population_spacing
    test_ship_damage
    test_ship_combat_policy
    test_ship_weapons
    test_ship_radar
    test_npc_root_motion_feed
    test_npc_root_motion_pins
)
foreach(_aoc_test ${AOC_TEST_TARGETS})
    add_test(NAME ${_aoc_test} COMMAND ${_aoc_test})
endforeach()
set_tests_properties(test_connection_drivers PROPERTIES TIMEOUT 60)
# test_password_hash / test_auth_api / test_guard_api SKIP_RETURN_CODE 77 is set in modules/accounts-platform/CMakeLists.txt.
# test_caravan_destroy_store needs AOC_DATABASE_URL and exits 77 without one: ctest reports that as skipped, not as a pass it did not earn.
set_tests_properties(test_caravan_destroy_store PROPERTIES SKIP_RETURN_CODE 77)

# Standalone regression checks for level_visibility.
add_executable(test_level_visibility src/tests/test_level_visibility.cpp)
target_link_libraries(test_level_visibility PRIVATE aoc_emit_codecs)
target_include_directories(test_level_visibility PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_level_visibility COMMAND test_level_visibility)

# Standalone regression checks for client_restart.
add_executable(test_client_restart src/tests/test_client_restart.cpp)
target_link_libraries(test_client_restart PRIVATE aoc_emit_codecs)
target_include_directories(test_client_restart PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_client_restart COMMAND test_client_restart)


# Standalone regression checks for class_vitals.
add_executable(test_class_vitals src/tests/test_class_vitals.cpp)
target_link_libraries(test_class_vitals PRIVATE aoc_world_data)
target_include_directories(test_class_vitals PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_class_vitals COMMAND test_class_vitals)




# Devtools tests live in modules/management/CMakeLists.txt.

# A connection that has gone away: the idle limits, and what a teardown
# takes down and what it leaves to a newer session (docs/open-defects.md).
add_executable(test_connection_teardown src/tests/test_connection_teardown.cpp src/net/world_state/world_state.cpp src/protocol/wire/packet_parser.cpp)
target_include_directories(test_connection_teardown PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
# spdlog because client_state.h logs through it; the WSL runner's
# FMT_HEADER_ONLY hid a missing link that the vcpkg build does not forgive.
target_link_libraries(test_connection_teardown PRIVATE nlohmann_json::nlohmann_json spdlog::spdlog Threads::Threads aoc_abilities aoc_embersprings aoc_population_channels aoc_player_life aoc_emit_codecs aoc_world_data aoc_items aoc_connection aoc_net_guids aoc_gathering)
add_test(NAME test_connection_teardown COMMAND test_connection_teardown)
if(MSVC)
    target_compile_definitions(test_connection_teardown PRIVATE
        _CRT_SECURE_NO_WARNINGS
        WIN32_LEAN_AND_MEAN
        NOMINMAX
    )
endif()
# The periodic keepalive schedule: the per-connection interval and its
# guards (net/connection/periodic_keepalive.h), which is what lets
# GameServer::send_periodic_keepalives run after every packet as well as on
# the recv timeout without sending any one connection faster than before
# (docs/open-defects.md, "A client that goes away keeps its state").
add_executable(test_periodic_keepalive src/tests/test_periodic_keepalive.cpp)
target_include_directories(test_periodic_keepalive PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
# spdlog because client_state.h logs through it.
target_link_libraries(test_periodic_keepalive PRIVATE spdlog::spdlog aoc_abilities aoc_embersprings aoc_population_channels aoc_player_life aoc_emit_codecs aoc_world_data aoc_items aoc_connection aoc_net_guids aoc_gathering)
add_test(NAME test_periodic_keepalive COMMAND test_periodic_keepalive)
if(MSVC)
    target_compile_definitions(test_periodic_keepalive PRIVATE
        _CRT_SECURE_NO_WARNINGS
        WIN32_LEAN_AND_MEAN
        NOMINMAX
    )
endif()

# `ClientState::member_status_owed` (issue #3): the EMemberStatus bunch's
# gate is the pawn channel's own readiness (`CharacterReplicator::ready`) and
# the OwnerInfo export, not the stat sheet, and `init_sequences` must clear
# the sent flag, the export and that readiness for a fresh handshake on the
# same endpoint; `offer_member_status` is the call site's rule
# (net/connection/client_state.h, docs/gm-mode.md). Registered through
# AOC_TEST_TARGETS above, not with its own add_test here.
add_executable(test_member_status_gate src/tests/test_member_status_gate.cpp)
target_include_directories(test_member_status_gate PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
# spdlog because client_state.h logs through it.
target_link_libraries(test_member_status_gate PRIVATE spdlog::spdlog aoc_abilities aoc_embersprings aoc_population_channels aoc_player_life aoc_emit_codecs aoc_world_data aoc_items aoc_connection aoc_net_guids aoc_gathering)
if(MSVC)
    target_compile_definitions(test_member_status_gate PRIVATE
        _CRT_SECURE_NO_WARNINGS
        WIN32_LEAN_AND_MEAN
        NOMINMAX
    )
endif()

# `ClientState::refused_trigger_owed`/`end_refused_trigger`: a refusal ends
# the client's own predicted instance once per `ClientInstanceId`, since a
# held key repeats the same one every frame while refused
# (docs/open-question-block-attack-flicker.md). Registered through
# AOC_TEST_TARGETS above, not with its own add_test here.
add_executable(test_ability_refusal_gate src/tests/test_ability_refusal_gate.cpp)
target_include_directories(test_ability_refusal_gate PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
# spdlog because client_state.h logs through it.
target_link_libraries(test_ability_refusal_gate PRIVATE spdlog::spdlog aoc_embersprings aoc_population_channels aoc_player_life aoc_emit_codecs aoc_world_data aoc_items aoc_connection aoc_net_guids aoc_gathering aoc_abilities)
if(MSVC)
    target_compile_definitions(test_ability_refusal_gate PRIVATE
        _CRT_SECURE_NO_WARNINGS
        WIN32_LEAN_AND_MEAN
        NOMINMAX
    )
endif()

# ClientState::seed_leveling_baseline: what the heartbeat's level refreshes compare against, seeded once per
# connection, a bot's by its first refresh (MR 14 review). Linked like test_ability_refusal_gate, which also
# drives a bare ClientState.
add_executable(test_leveling_baseline src/tests/test_leveling_baseline.cpp)
target_include_directories(test_leveling_baseline PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_leveling_baseline PRIVATE spdlog::spdlog aoc_embersprings aoc_population_channels aoc_player_life aoc_emit_codecs aoc_world_data aoc_items aoc_connection aoc_net_guids aoc_gathering aoc_abilities)
if(MSVC)
    target_compile_definitions(test_leveling_baseline PRIVATE
        _CRT_SECURE_NO_WARNINGS
        WIN32_LEAN_AND_MEAN
        NOMINMAX
    )
endif()

# spdlog because client_state.h logs through it.
# ReplayPacketWriter::renumber_chseq_for_bootstrap, shared by the bootstrap
# loop and this test: it must read and write the same 10-bit field
# find_chseq_offsets locates, not 12, and its retransmit heuristic must not
# treat a later false positive as a retransmit of a channel's own false seed
# (game_server_bootstrap.inl, replay_packet_writer.h, docs/open-defects.md).

# packet_parser.cpp: find_chseq_offsets (replay_packet_writer.h) now walks
# each bunch header through parse_bunch_header there instead of its own copy.
add_executable(test_bootstrap_chseq_width
    src/tests/test_bootstrap_chseq_width.cpp
    src/protocol/wire/packet_parser.cpp
)
target_include_directories(test_bootstrap_chseq_width PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
# spdlog because client_state.h (pulled in by replay_packet_writer.h) logs through it.
target_link_libraries(test_bootstrap_chseq_width PRIVATE spdlog::spdlog aoc_abilities aoc_replay_packet_writer aoc_replay_data aoc_emit_codecs aoc_connection)
add_test(NAME test_bootstrap_chseq_width COMMAND test_bootstrap_chseq_width)
if(MSVC)
    target_compile_definitions(test_bootstrap_chseq_width PRIVATE
        _CRT_SECURE_NO_WARNINGS
        WIN32_LEAN_AND_MEAN
        NOMINMAX
    )
endif()

add_executable(test_pending_hit_release src/tests/test_pending_hit_release.cpp)
target_include_directories(test_pending_hit_release PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
# spdlog because client_state.h logs through it.
target_link_libraries(test_pending_hit_release PRIVATE spdlog::spdlog aoc_abilities aoc_embersprings aoc_population_channels aoc_player_life aoc_emit_codecs aoc_world_data aoc_items aoc_connection aoc_net_guids aoc_gathering)
add_test(NAME test_pending_hit_release COMMAND test_pending_hit_release)
if(MSVC)
    target_compile_definitions(test_pending_hit_release PRIVATE
        _CRT_SECURE_NO_WARNINGS
        WIN32_LEAN_AND_MEAN
        NOMINMAX
    )
endif()

add_executable(test_character_replication_codec src/tests/test_character_replication_codec.cpp)
target_include_directories(test_character_replication_codec PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_character_replication_codec PRIVATE nlohmann_json::nlohmann_json aoc_abilities aoc_world_data aoc_emit_codecs)
add_test(NAME test_character_replication_codec COMMAND test_character_replication_codec)

add_executable(test_appearance_replication_codec src/tests/test_appearance_replication_codec.cpp src/net/world_state/world_state.cpp)
target_include_directories(test_appearance_replication_codec PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_appearance_replication_codec PRIVATE nlohmann_json::nlohmann_json Threads::Threads aoc_abilities aoc_world_data aoc_emit_codecs aoc_items)
add_test(NAME test_appearance_replication_codec COMMAND test_appearance_replication_codec)


# Whether a character shows as stealthed: StealthInfo's bInStealth (handle 66)
# as a property block on the pawn's own channel, rebuilt from the two retail
# payloads (protocol/emit/stealth_codec.h). It is the only sender of that
# block since !repnotify and MountLinkCodec::stealth went.
add_executable(test_stealth_codec src/tests/test_stealth_codec.cpp)
target_include_directories(test_stealth_codec PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_stealth_codec PRIVATE nlohmann_json::nlohmann_json aoc_emit_codecs)
add_test(NAME test_stealth_codec COMMAND test_stealth_codec)

# A crate on the back sets stats handle 3, not a combat-info bool. The
# heartbeat call is pinned by reading the source.
add_executable(test_crate_carry_flag src/tests/test_crate_carry_flag.cpp)
target_include_directories(test_crate_carry_flag PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_crate_carry_flag PRIVATE aoc_emit_codecs)
target_compile_definitions(test_crate_carry_flag PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
add_test(NAME test_crate_carry_flag COMMAND test_crate_carry_flag)

# ClassNetCache FieldNetIndex -> RPC name table (generated).
add_executable(test_net_function_table src/tests/test_net_function_table.cpp)
target_include_directories(test_net_function_table PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_net_function_table COMMAND test_net_function_table)

add_executable(test_character_guid_codec src/tests/test_character_guid_codec.cpp)
target_include_directories(test_character_guid_codec PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_character_guid_codec PRIVATE nlohmann_json::nlohmann_json aoc_abilities aoc_world_data aoc_emit_codecs)
add_test(NAME test_character_guid_codec COMMAND test_character_guid_codec)

# The one protobuf writer and reader (XClient's replies, Character Select's field 101). Registered through AOC_TEST_TARGETS.
add_executable(test_protobuf_wire src/tests/test_protobuf_wire.cpp)
target_include_directories(test_protobuf_wire PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_protobuf_wire PRIVATE aoc_emit_codecs)

add_executable(test_experience src/tests/test_experience.cpp)
target_link_libraries(test_experience PRIVATE aoc_world_data)
target_include_directories(test_experience PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_experience COMMAND test_experience)



add_executable(test_character_rules src/tests/test_character_rules.cpp)
target_include_directories(test_character_rules PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_character_rules PRIVATE nlohmann_json::nlohmann_json aoc_abilities aoc_world_data aoc_emit_codecs)
add_test(NAME test_character_rules COMMAND test_character_rules)





add_executable(test_xclient_persistence src/tests/test_xclient_persistence.cpp)
target_include_directories(test_xclient_persistence PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_xclient_persistence PRIVATE ics_protos spdlog::spdlog nlohmann_json::nlohmann_json
                                                      gRPC::grpc++ protobuf::libprotobuf PostgreSQL::PostgreSQL
        aoc_accounts aoc_abilities aoc_config aoc_world_data aoc_postgres_connection aoc_util aoc_xclient_shop aoc_connection aoc_character_persistence aoc_emit_codecs aoc_items)
add_test(NAME test_xclient_persistence COMMAND test_xclient_persistence)

# The ICS launch recipe keeps EOS disabled, including when old extra arguments enable it.
add_executable(test_launcher_service src/tests/test_launcher_service.cpp src/services/launcher/launcher_service.cpp)
target_include_directories(test_launcher_service PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_launcher_service PRIVATE ics_protos spdlog::spdlog)

# test_xclient_auth: which account a lobby stream belongs to (AOC_AUTH, the game token, redacted logs). The stream rules run
# without a database (a lookup of the test's own); the part that resolves real tokens needs AOC_DATABASE_URL, works in a
# database of its own (OwnDatabase) and skips without one. Registered through AOC_TEST_TARGETS above.
add_executable(test_xclient_auth src/tests/test_xclient_auth.cpp src/services/auth/auth_service.cpp)
target_include_directories(test_xclient_auth PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_xclient_auth PRIVATE ics_protos spdlog::spdlog nlohmann_json::nlohmann_json
                                                gRPC::grpc++ protobuf::libprotobuf PostgreSQL::PostgreSQL
        aoc_accounts aoc_abilities aoc_config aoc_world_data aoc_postgres_connection aoc_util aoc_xclient_shop aoc_connection aoc_character_persistence aoc_emit_codecs aoc_items)

# The real stream regression above needs PostgreSQL; keep its dispatch gate covered without one too.
add_executable(test_lobby_revocation_gate src/tests/test_lobby_revocation_gate.cpp)
target_compile_definitions(test_lobby_revocation_gate PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")

# test_character_ownership: a player sees and touches only their own characters (migration 74, CharacterStore, the lobby over gRPC, the
# per-connection profile). Needs AOC_DATABASE_URL, works in a database of its own (OwnDatabase) and skips without one. Registered through
# AOC_TEST_TARGETS above.
add_executable(test_character_ownership src/tests/test_character_ownership.cpp)
target_include_directories(test_character_ownership PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_character_ownership PRIVATE ics_protos spdlog::spdlog nlohmann_json::nlohmann_json
                                                       gRPC::grpc++ protobuf::libprotobuf PostgreSQL::PostgreSQL
        aoc_accounts aoc_abilities aoc_config aoc_world_data aoc_postgres_connection aoc_util aoc_xclient_shop aoc_connection aoc_character_persistence aoc_emit_codecs aoc_items)

# test_character_list_equipment: GetCharactersReply dresses every character from its stored inventory (field 101), online or not.
# Needs AOC_DATABASE_URL (own database, skips without one). Registered through AOC_TEST_TARGETS above.
add_executable(test_character_list_equipment src/tests/test_character_list_equipment.cpp)
target_include_directories(test_character_list_equipment PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_character_list_equipment PRIVATE ics_protos spdlog::spdlog nlohmann_json::nlohmann_json
                                                       gRPC::grpc++ protobuf::libprotobuf PostgreSQL::PostgreSQL
        aoc_accounts aoc_abilities aoc_config aoc_world_data aoc_postgres_connection aoc_util aoc_xclient_shop aoc_connection aoc_character_persistence aoc_emit_codecs aoc_items)

add_executable(test_gm_give_item_codec src/tests/test_gm_give_item_codec.cpp)
target_link_libraries(test_gm_give_item_codec PRIVATE aoc_emit_codecs aoc_items)
target_include_directories(test_gm_give_item_codec PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_gm_give_item_codec COMMAND test_gm_give_item_codec)




add_executable(test_output_capacity src/tests/test_output_capacity.cpp)
target_link_libraries(test_output_capacity PRIVATE aoc_crafting_rewards)




# One-time move of a file-backed server's data/ into Postgres.
add_executable(import_character_data src/tools/import_character_data.cpp)
target_include_directories(import_character_data PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(import_character_data PRIVATE nlohmann_json::nlohmann_json PostgreSQL::PostgreSQL aoc_abilities aoc_emit_codecs aoc_items aoc_world_data aoc_postgres_connection)

# Maintenance CLIs (item_bag_repair_report, scan_oversized_stacks) live in modules/management/CMakeLists.txt.

# Postgres stores: skipped without AOC_DATABASE_URL (docs/persistence.md).
add_executable(test_postgres_storage src/tests/test_postgres_storage.cpp)
target_include_directories(test_postgres_storage PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_postgres_storage PRIVATE PostgreSQL::PostgreSQL nlohmann_json::nlohmann_json aoc_abilities aoc_emit_codecs aoc_items aoc_world_data aoc_postgres_connection)
add_test(NAME test_postgres_storage COMMAND test_postgres_storage)


# OwnDatabase pre-migrated template cloning (tests/pg_test_schema.h). Needs AOC_DATABASE_URL and skips without one.
add_executable(test_pg_test_template src/tests/test_pg_test_template.cpp)
target_include_directories(test_pg_test_template PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_pg_test_template PRIVATE PostgreSQL::PostgreSQL Threads::Threads aoc_postgres_connection)

# The checked functions of migration 30 (docs/persistence.md "Database functions"), called as SQL: economy.adjust and
# item.replace_inventory. Needs AOC_DATABASE_URL and skips without one; registered through AOC_TEST_TARGETS above. It
# works in a database of its own (tests/pg_test_schema.h's OwnDatabase).
add_executable(test_db_functions src/tests/test_db_functions.cpp)
target_include_directories(test_db_functions PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_db_functions PRIVATE PostgreSQL::PostgreSQL Threads::Threads aoc_postgres_connection)

# The C++ callers of those functions: InventorySession over PostgresInventoryRepository (stored revision, AR002), and a
# vendor buy, an item grant with WalletStore::adjust as its companion, that commits both or neither. Needs
# AOC_DATABASE_URL and skips without one; registered through AOC_TEST_TARGETS above; a database of its own (OwnDatabase).
add_executable(test_atomic_purchase src/tests/test_atomic_purchase.cpp)
target_include_directories(test_atomic_purchase PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_atomic_purchase PRIVATE PostgreSQL::PostgreSQL nlohmann_json::nlohmann_json
                      aoc_abilities aoc_emit_codecs aoc_items aoc_world_data aoc_postgres_connection)

# The item ledger (migration 83, docs/item-ledger.md): every save through PostgresInventoryRepository books its movements
# into item.ledger_entries in the same transaction, and the table refuses UPDATE, DELETE and TRUNCATE (AR003). Needs
# AOC_DATABASE_URL and skips without one; registered through AOC_TEST_TARGETS above; a database of its own
# (OwnDatabase). Linked as test_atomic_purchase is.
add_executable(test_item_ledger_db src/tests/test_item_ledger_db.cpp)
target_include_directories(test_item_ledger_db PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_item_ledger_db PRIVATE PostgreSQL::PostgreSQL nlohmann_json::nlohmann_json
                      aoc_abilities aoc_emit_codecs aoc_items aoc_world_data aoc_postgres_connection)

# The Rowboat deploy's wear save (boats.inl, rowboat_deploy) is revision guarded, also through TransientInventoryRepository: a stale save must not put a listed item back in the bags.
# The database part needs AOC_DATABASE_URL and skips without one (a database of its own, OwnDatabase); the source pin needs none. Linked as test_boat_atomicity is.
add_executable(test_rowboat_save_after_commit src/tests/test_rowboat_save_after_commit.cpp
               src/items/transient_inventory_repository.cpp)
target_include_directories(test_rowboat_save_after_commit PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(test_rowboat_save_after_commit PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(test_rowboat_save_after_commit PRIVATE PostgreSQL::PostgreSQL nlohmann_json::nlohmann_json spdlog::spdlog Threads::Threads
                      aoc_abilities aoc_boats aoc_character_persistence aoc_emit_codecs aoc_items aoc_world_data aoc_postgres_connection)

# WorldState::purse_generation: moves at every set_currency and at a login, for its own character only. Same link as test_native_death_store.
add_executable(test_purse_generation src/tests/test_purse_generation.cpp src/net/world_state/world_state.cpp)
target_include_directories(test_purse_generation PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_purse_generation PRIVATE nlohmann_json::nlohmann_json Threads::Threads aoc_abilities aoc_world_data aoc_emit_codecs)

# PostgresInventoryRepository::store_staged and the static reads (load_stored, WalletStore::load) on a caller's session: the market worker's store step.
# Needs AOC_DATABASE_URL and skips without one (a database of its own, OwnDatabase). Linked as test_boat_atomicity is.
add_executable(test_inventory_store_staged src/tests/test_inventory_store_staged.cpp)
target_include_directories(test_inventory_store_staged PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_inventory_store_staged PRIVATE PostgreSQL::PostgreSQL nlohmann_json::nlohmann_json spdlog::spdlog Threads::Threads
                      aoc_abilities aoc_boats aoc_character_persistence aoc_emit_codecs aoc_items aoc_world_data aoc_postgres_connection)

# The money ledger (migration 131, docs/item-ledger.md "Money"): economy.adjust and node.adjust_copper book economy.money_ledger, one transfer id per
# transaction, append-only, the opening balances of a database that stood at 126. Needs AOC_DATABASE_URL and skips without one; registered through
# AOC_TEST_TARGETS above; databases of its own (OwnDatabase).
add_executable(test_money_ledger_db src/tests/test_money_ledger_db.cpp)
target_include_directories(test_money_ledger_db PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_money_ledger_db PRIVATE PostgreSQL::PostgreSQL Threads::Threads aoc_postgres_connection)

# The ship changes of boats.inl as transactions (docs/boats.md 4.1; MR !142's correctness review): a purchase, a launch, a part installed and a crate into or out of a tank
# are an inventory change with the ship's row (StabledShipStore::save(Session&, ship)) and the purse as its companion, so a failure of either half leaves the bags, the purse and
# the row as they were. Needs AOC_DATABASE_URL and skips without one; registered through AOC_TEST_TARGETS above; a database of its own (OwnDatabase). Linked as test_atomic_purchase is.
add_executable(test_boat_atomicity src/tests/test_boat_atomicity.cpp)
target_include_directories(test_boat_atomicity PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_boat_atomicity PRIVATE PostgreSQL::PostgreSQL nlohmann_json::nlohmann_json spdlog::spdlog Threads::Threads
                      aoc_abilities aoc_boats aoc_character_persistence aoc_emit_codecs aoc_items aoc_world_data aoc_postgres_connection)


# The position writer: its coalescing queue (no database), then 500 and 2000 characters in one statement, the logout and
# shutdown flushes and a failed write against a database of its own (OwnDatabase; skips without AOC_DATABASE_URL).
# Registered through AOC_TEST_TARGETS above.
add_executable(test_position_queue src/tests/test_position_queue.cpp)
target_include_directories(test_position_queue PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_executable(test_position_writer src/tests/test_position_writer.cpp)
target_include_directories(test_position_writer PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_position_writer PRIVATE aoc_position_writer aoc_postgres_connection Threads::Threads)

# The playtime writer: off-thread delivery, coalescing under DB stalls, exception resilience and clean shutdown drain.
# No database required; registered through AOC_TEST_TARGETS above.
add_executable(test_playtime_writer src/tests/test_playtime_writer.cpp)
target_include_directories(test_playtime_writer PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_playtime_writer PRIVATE aoc_playtime_writer Threads::Threads)

# WorldState single-lock batch status operations, atomic heal_effect, and zero-alloc effect record checks.
# No database required; registered through AOC_TEST_TARGETS above.
add_executable(test_world_state_batch src/tests/test_world_state_batch.cpp)
target_include_directories(test_world_state_batch PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_world_state_batch PRIVATE aoc_world_state)

# Wave 4 AI hot-path helpers: NpcClassPairCache and zero-alloc Character stealth perception parity.
# No database required; registered through AOC_TEST_TARGETS above.
add_executable(test_npc_class_pair_cache src/tests/test_npc_class_pair_cache.cpp)
target_include_directories(test_npc_class_pair_cache PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_npc_class_pair_cache PRIVATE aoc_world_state aoc_abilities)

# Every money write with goods (CharacterPersistence::store_with_money, WarehouseStore::purchase): a failure of either half
# leaves the bags and both wallets as they were. Needs AOC_DATABASE_URL and skips without one; registered through
# AOC_TEST_TARGETS above; a database of its own (OwnDatabase).
add_executable(test_money_writers src/tests/test_money_writers.cpp src/net/world_state/world_state.cpp)
target_include_directories(test_money_writers PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_money_writers PRIVATE PostgreSQL::PostgreSQL nlohmann_json::nlohmann_json
                      spdlog::spdlog Threads::Threads
                      aoc_abilities aoc_character_persistence aoc_emit_codecs aoc_node_layouts aoc_world_data aoc_postgres_connection)

# The names of MoneyReason (storage/postgres/money_tag.h), the reasons of economy.money_ledger. No database; registered through AOC_TEST_TARGETS above.
add_executable(test_money_tag src/tests/test_money_tag.cpp)
target_include_directories(test_money_tag PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)

# The storing of a player trade (PostgresInventoryRepository::save_together, CharacterPersistence::store_trade): two
# inventories, the item-ledger rows they book and both wallets commit in ONE transaction or not at all, and the bot's
# half follows the commit. Needs AOC_DATABASE_URL and skips without one; registered through AOC_TEST_TARGETS above; a
# database of its own (OwnDatabase). Linked as test_money_writers is, plus the bots' in-memory inventory
# (items/transient_inventory_repository.cpp, which the server compiles itself and no library holds).
add_executable(test_player_trade_swap_db src/tests/test_player_trade_swap_db.cpp src/net/world_state/world_state.cpp
               src/items/transient_inventory_repository.cpp)
target_include_directories(test_player_trade_swap_db PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_player_trade_swap_db PRIVATE PostgreSQL::PostgreSQL nlohmann_json::nlohmann_json
                      spdlog::spdlog Threads::Threads
                      aoc_abilities aoc_character_persistence aoc_emit_codecs aoc_node_layouts aoc_world_data aoc_postgres_connection)


add_executable(test_relic_world_spawns src/tests/test_relic_world_spawns.cpp)
target_include_directories(test_relic_world_spawns PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(test_relic_world_spawns PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(test_relic_world_spawns PRIVATE aoc_node_layouts aoc_dynamic_events nlohmann_json::nlohmann_json)
add_test(NAME test_relic_world_spawns COMMAND test_relic_world_spawns)

# The inventory cache (docs/persistence.md "Inventory cache"): PostgresInventoryRepository answers an attached character's
# loads from memory and takes a new entry only from a successful commit; AR002 resyncs it. Counts the statements of a
# move, a vendor buy, a crate delivery and a warehouse deposit with and without it. Needs AOC_DATABASE_URL and skips
# without one; registered through AOC_TEST_TARGETS above; a database of its own (OwnDatabase).
add_executable(test_inventory_cache src/tests/test_inventory_cache.cpp)
target_include_directories(test_inventory_cache PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_inventory_cache PRIVATE PostgreSQL::PostgreSQL nlohmann_json::nlohmann_json
                      aoc_abilities aoc_emit_codecs aoc_items aoc_node_layouts aoc_world_data aoc_postgres_connection)

# An operator's quality correction (migration 218, docs/item-ledger.md "Corrections"): stage, apply in every place, skip, revert, the ledger chain.
# Needs AOC_DATABASE_URL and skips without one; registered through AOC_TEST_TARGETS above; a database of its own.
add_executable(test_item_corrections_db src/tests/test_item_corrections_db.cpp)
target_include_directories(test_item_corrections_db PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_item_corrections_db PRIVATE PostgreSQL::PostgreSQL aoc_postgres_connection)

# The item instance registry of migrations 31 and 48 (docs/persistence.md "One place per item"): the triggers, the
# deferred key (a move passes in either order, the same id in two tables fails at COMMIT with 23505) and the backfill.
# Needs AOC_DATABASE_URL and skips without one; registered through AOC_TEST_TARGETS above; databases of its own.
add_executable(test_item_registry src/tests/test_item_registry.cpp)
target_include_directories(test_item_registry PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_item_registry PRIVATE PostgreSQL::PostgreSQL aoc_postgres_connection)


# The account functions of migration 64 (docs/accounts.md): registration modes, invites and the cap, one launcher session
# per account and its NOTIFY, the five web sessions, the refresh rotation under 16 threads, suspension, retention. Needs
# AOC_DATABASE_URL and skips without one; registered through AOC_TEST_TARGETS above; a database of its own (OwnDatabase).
add_executable(test_account_functions src/tests/test_account_functions.cpp)
target_include_directories(test_account_functions PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_account_functions PRIVATE PostgreSQL::PostgreSQL Threads::Threads aoc_postgres_connection)
add_executable(test_account_shared_address src/tests/test_account_shared_address.cpp)
target_include_directories(test_account_shared_address PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_account_shared_address PRIVATE PostgreSQL::PostgreSQL Threads::Threads aoc_postgres_connection)

# The device ban of migration 114 (docs/accounts.md "Devices (migration 114)"), called as SQL: account.note_device, mod_device_ban / mod_device_unban, the check
# constraints, the admin view and the purge, with the NOTIFY of a hold. Needs AOC_DATABASE_URL and skips without one; a database of its own (OwnDatabase).
add_executable(test_device_bans src/tests/test_device_bans.cpp)
target_include_directories(test_device_bans PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_device_bans PRIVATE PostgreSQL::PostgreSQL Threads::Threads aoc_postgres_connection)

# test_audit_findings (the layer-3 detectors, migrations 155, 157 and 159, called as SQL) and test_audit_cases are the module's: modules/anticheat/CMakeLists.txt.

# Probation of migration 116 (docs/accounts.md "Probation"), called as SQL: account.probation_of, mod_probation, admin_probation(_set), note_suspects and the
# account view. Needs AOC_DATABASE_URL and skips without one; a database of its own (OwnDatabase).
add_executable(test_probation_functions src/tests/test_probation_functions.cpp)
target_include_directories(test_probation_functions PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_probation_functions PRIVATE PostgreSQL::PostgreSQL Threads::Threads aoc_postgres_connection)

# The probation rule (features/accounts/data/probation_rules.h): the played and age hours, linked and untrusted accounts, the exemptions, the overrides, fail closed.
# Pure; only aoc_accounts' include directory is needed (the header is the game token resolver's constants and nothing else).
add_executable(test_probation_rules src/tests/test_probation_rules.cpp)
target_include_directories(test_probation_rules PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_probation_rules PRIVATE aoc_accounts)



# ── aoc_live_rates: the poller of world.live_rates (src/features/live_rates/README.md); the data header is header-only and needs no library. Defined
# below the link-check list, as aoc_accounts and aoc_bug_reports are ──
add_library(aoc_live_rates STATIC
    src/features/live_rates/data/balance_settings.cpp
    src/features/live_rates/data/dynamic_scaler.cpp
    src/features/live_rates/storage/live_rates_poller.cpp)
target_include_directories(aoc_live_rates PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(aoc_live_rates PUBLIC nlohmann_json::nlohmann_json spdlog::spdlog aoc_postgres_connection Threads::Threads)
target_compile_features(aoc_live_rates PUBLIC cxx_std_20)


# Dynamic population & economy auto-tuner (features/live_rates/data/dynamic_scaler.{h,cpp}) and config/balance.json +
# config/dynamic-tuning.json parsing, log-space interpolation, EMA, closed-loop guard, combat-core invariance, and
# operator*dynamic rate composition. No database; registered through AOC_TEST_TARGETS above.
add_executable(test_dynamic_scaler src/tests/test_dynamic_scaler.cpp)
target_include_directories(test_dynamic_scaler PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(test_dynamic_scaler PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(test_dynamic_scaler PRIVATE aoc_live_rates nlohmann_json::nlohmann_json Threads::Threads)


# Phase 2: Corruption anti-laundering & fair Blight decay, UI-honest dynamic settlement build cost scaling,
# Sleep / GuardBreak player locks, Caravan utility slot 7 + combat boost softening, and retail-fallback invariance.
# No database; registered through AOC_TEST_TARGETS above.
add_executable(test_phase2_balance_and_corruption
    src/tests/test_phase2_balance_and_corruption.cpp)
target_include_directories(test_phase2_balance_and_corruption PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(test_phase2_balance_and_corruption PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(test_phase2_balance_and_corruption PRIVATE
    aoc_live_rates aoc_pvp aoc_caravans aoc_world_data aoc_items aoc_emit_codecs
    nlohmann_json::nlohmann_json spdlog::spdlog Threads::Threads)
if(WIN32)
    target_compile_definitions(test_phase2_balance_and_corruption PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
endif()



# ── aoc_webhook: one outbound webhook POST (net/webhook/webhook.h), the signup notice's and the bug report notice's ──
add_library(aoc_webhook STATIC src/net/webhook/webhook.cpp)
target_include_directories(aoc_webhook PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(aoc_webhook PUBLIC spdlog::spdlog PRIVATE cpp_httplib)
target_compile_features(aoc_webhook PUBLIC cxx_std_20)
# ── aoc_bug_reports: the Discord notice of a filed bug report (src/features/bug_reports/README.md) ──
add_library(aoc_bug_reports STATIC
    src/features/bug_reports/net/bug_report_notify.cpp
    src/features/bug_reports/net/sentry_envelope.cpp
    src/features/bug_reports/net/bug_report_ingest.cpp)
target_include_directories(aoc_bug_reports PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(aoc_bug_reports PUBLIC nlohmann_json::nlohmann_json spdlog::spdlog aoc_webhook aoc_postgres_connection PRIVATE cpp_httplib)
add_executable(test_bug_report_ingest src/tests/test_bug_report_ingest.cpp)
target_link_libraries(test_bug_report_ingest PRIVATE aoc_bug_reports cpp_httplib)
target_compile_features(aoc_bug_reports PUBLIC cxx_std_20)
add_executable(test_bug_report_notify src/tests/test_bug_report_notify.cpp)
target_link_libraries(test_bug_report_notify PRIVATE aoc_bug_reports cpp_httplib)

# aoc_guard and aoc_tpm_attest live in modules/anticheat/CMakeLists.txt when present.

# ── aoc_accounts: core game-server account identity primitives ─────────────────────────────────────────────
# Session token format, username rules, device id hashing, AccountStore, game token resolver, and session
# NOTIFY watch. Standalone edge services (arise_auth, arise_mailer, Support Desk, TOTP, Turnstile, email)
# live in the private modules/accounts-platform submodule.
add_library(aoc_accounts STATIC
    src/features/accounts/data/session_token.cpp
    src/features/accounts/data/username_rules.cpp
    src/features/accounts/data/device_id.cpp
    src/features/accounts/data/email_rules.cpp
    src/features/accounts/data/mail_message.cpp
    src/features/accounts/data/secret_box.cpp
    src/features/accounts/storage/account_store.cpp
    src/features/accounts/net/rate_limits.cpp
    src/features/accounts/net/game_token_resolver.cpp
    src/features/accounts/net/session_watch.cpp
)
target_include_directories(aoc_accounts PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(aoc_accounts PUBLIC OpenSSL::Crypto nlohmann_json::nlohmann_json spdlog::spdlog aoc_util aoc_postgres_connection)
target_compile_features(aoc_accounts PUBLIC cxx_std_20)
if(MSVC)
    target_compile_options(aoc_accounts PRIVATE /utf-8)
endif()

# cpp-httplib (third_party/cpp-httplib, v0.59.0, MIT): vendored header for metrics, devtools, auth, and shop HTTP APIs.
add_library(cpp_httplib INTERFACE)
target_include_directories(cpp_httplib SYSTEM INTERFACE ${CMAKE_CURRENT_SOURCE_DIR}/third_party/cpp-httplib)
target_link_libraries(cpp_httplib INTERFACE Threads::Threads OpenSSL::SSL OpenSSL::Crypto)
target_compile_definitions(cpp_httplib INTERFACE CPPHTTPLIB_OPENSSL_SUPPORT)
if(WIN32)
    target_link_libraries(cpp_httplib INTERFACE ws2_32)
endif()
if(MSVC)
    target_compile_definitions(cpp_httplib INTERFACE _CRT_SECURE_NO_WARNINGS WIN32_LEAN_AND_MEAN NOMINMAX)
endif()

# Optional private accounts-platform module (modules/accounts-platform/: arise_auth, arise_mailer, Support Desk).
# Absent or disabled (-DAOC_ENABLE_PRIVATE_MODULES=OFF): core builds standalone with local dev auth (AOC_AUTH=allow).
aoc_discover_module_dir(NAME accounts-platform OUT_VAR _aoc_accounts_platform_dir)
if(_aoc_accounts_platform_dir)
    add_subdirectory(${_aoc_accounts_platform_dir} ${CMAKE_BINARY_DIR}/modules/accounts-platform)
    target_link_libraries(aoc_server PRIVATE aoc_tunnel_service)
else()
    target_sources(aoc_server PRIVATE src/features/tunnel/net/no_tunnel_service.cpp)
endif()

# Optional private shop module (modules/shop/, discovered via AOC_MODULE_DIRS or modules/shop).
# Absent or disabled (-DAOC_ENABLE_PRIVATE_MODULES=OFF): aoc_server compiles the no-op core seam
# (src/features/shop/net/no_shop_module.cpp) and omits arise_shop, aoc_shop_*, and shop tests.
aoc_discover_module_dir(NAME shop OUT_VAR _aoc_shop_dir)
if(_aoc_shop_dir)
    add_subdirectory(${_aoc_shop_dir} ${CMAKE_BINARY_DIR}/modules/shop)
    target_sources(aoc_server_core PRIVATE "${_aoc_shop_dir}/src/features/shop/net/game_server_shop.cpp")
    target_link_libraries(aoc_server_core PUBLIC aoc_shop_wardrobe)
else()
    target_sources(aoc_server_core PRIVATE src/features/shop/net/no_shop_module.cpp)
endif()

# All optional modules have now registered their migrations; generate module_migrations_registry.cpp
# and link every registered migration archive into aoc_module_migrations.
aoc_finalize_module_migrations()

# Core account-identity unit tests (pure, no database; registered through AOC_TEST_TARGETS above).
add_executable(test_session_token src/tests/test_session_token.cpp)
target_link_libraries(test_session_token PRIVATE aoc_accounts)
add_executable(test_username_rules src/tests/test_username_rules.cpp)
target_link_libraries(test_username_rules PRIVATE aoc_accounts)

add_executable(test_shop_handoff src/tests/test_shop_handoff.cpp)
target_compile_definitions(test_shop_handoff PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(test_shop_handoff PRIVATE aoc_xclient_shop nlohmann_json::nlohmann_json)

# NodeLevelStore: runs in a database of its own (tests/pg_test_schema.h's
# OwnDatabase), created and dropped on the operator's server.
add_executable(test_node_level_store src/tests/test_node_level_store.cpp src/storage/postgres/node_level_store.cpp)
target_include_directories(test_node_level_store PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_node_level_store PRIVATE PostgreSQL::PostgreSQL aoc_postgres_connection)
add_test(NAME test_node_level_store COMMAND test_node_level_store)
add_executable(test_population_respawn_store src/tests/test_population_respawn_store.cpp src/storage/postgres/population_respawn_store.cpp)
target_include_directories(test_population_respawn_store PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_population_respawn_store PRIVATE PostgreSQL::PostgreSQL aoc_postgres_connection)
add_test(NAME test_population_respawn_store COMMAND test_population_respawn_store)

# LootPileStore: skipped without AOC_DATABASE_URL, runs in its own scratch
# schema (docs/persistence.md).
add_executable(test_loot_pile_store src/tests/test_loot_pile_store.cpp)
target_include_directories(test_loot_pile_store PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_loot_pile_store PRIVATE PostgreSQL::PostgreSQL nlohmann_json::nlohmann_json aoc_abilities aoc_items aoc_character_persistence aoc_world_data aoc_postgres_connection)
add_test(NAME test_loot_pile_store COMMAND test_loot_pile_store)

# GroundCrateStore (migration 190, #646): a crate on the ground kept across a restart; skipped without AOC_DATABASE_URL, runs in a database of its own.
# Registered through AOC_TEST_TARGETS above, not with its own add_test here.
add_executable(test_ground_crate_store src/tests/test_ground_crate_store.cpp)
target_include_directories(test_ground_crate_store PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_ground_crate_store PRIVATE PostgreSQL::PostgreSQL nlohmann_json::nlohmann_json aoc_abilities aoc_items aoc_character_persistence aoc_world_data aoc_postgres_connection)

# CharacterPersistence's per-store restored-this-session guard: skipped
# without AOC_DATABASE_URL, like test_postgres_storage, because its four
# stores and CharacterStore are all Postgres-backed (docs/persistence.md).
add_executable(test_character_persistence src/tests/test_character_persistence.cpp src/net/world_state/world_state.cpp)
target_include_directories(test_character_persistence PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_character_persistence PRIVATE PostgreSQL::PostgreSQL nlohmann_json::nlohmann_json
                                                         spdlog::spdlog Threads::Threads
        aoc_abilities aoc_character_persistence aoc_emit_codecs aoc_world_data aoc_postgres_connection)
add_test(NAME test_character_persistence COMMAND test_character_persistence)

# Migration 46 and the one wallet table (develop sync D1): the shipped list always; with AOC_DATABASE_URL, in a schema of
# its own, 46's wallet copy and clock shift, WalletStore on one table, 47's drop of character_wallet and CharacterPersistence::copper().
add_executable(test_wallet_migration src/tests/test_wallet_migration.cpp src/net/world_state/world_state.cpp)
target_include_directories(test_wallet_migration PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_wallet_migration PRIVATE PostgreSQL::PostgreSQL nlohmann_json::nlohmann_json
                                                    spdlog::spdlog Threads::Threads
        aoc_abilities aoc_character_persistence aoc_emit_codecs aoc_world_data aoc_postgres_connection)
add_test(NAME test_wallet_migration COMMAND test_wallet_migration)

# NodePlotStore: skipped without AOC_DATABASE_URL, runs in its own scratch
# schema (protocol notes "Plot model").
add_executable(test_node_plot_store src/tests/test_node_plot_store.cpp)
target_include_directories(test_node_plot_store PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_node_plot_store PRIVATE aoc_node_layouts PostgreSQL::PostgreSQL)
add_test(NAME test_node_plot_store COMMAND test_node_plot_store)


# MayorCommissionStore: skipped without AOC_DATABASE_URL, runs in its own scratch schema (docs/mayor-commissions.md).
add_executable(test_mayor_commission_store src/tests/test_mayor_commission_store.cpp)
target_include_directories(test_mayor_commission_store PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_mayor_commission_store PRIVATE aoc_node_layouts PostgreSQL::PostgreSQL)
add_test(NAME test_mayor_commission_store COMMAND test_mayor_commission_store)



add_executable(test_crafting_reward_selection src/tests/test_crafting_reward_selection.cpp)
target_link_libraries(test_crafting_reward_selection PRIVATE aoc_crafting_rewards)








# CertificationStore (features/professions/storage/certification_store.h, migration 83): skipped without
# AOC_DATABASE_URL, runs in a database of its own. Registered through AOC_TEST_TARGETS above.
add_executable(test_certification_store src/tests/test_certification_store.cpp)
target_include_directories(test_certification_store PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_certification_store PRIVATE aoc_node_layouts PostgreSQL::PostgreSQL)




# ProcessingJobStore (features/crafting/storage/processing_job_store.h, migration 17): skipped
# without AOC_DATABASE_URL, runs in its own scratch schema.
add_executable(test_processing_job_store src/tests/test_processing_job_store.cpp)
target_include_directories(test_processing_job_store PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_processing_job_store PRIVATE aoc_node_layouts PostgreSQL::PostgreSQL)
add_test(NAME test_processing_job_store COMMAND test_processing_job_store)



add_executable(test_warehouse_store src/tests/test_warehouse_store.cpp)
target_include_directories(test_warehouse_store PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_warehouse_store PRIVATE aoc_node_layouts PostgreSQL::PostgreSQL)




add_executable(test_dispatch_rpc_bounds src/tests/test_dispatch_rpc_bounds.cpp)
target_link_libraries(test_dispatch_rpc_bounds PRIVATE aoc_emit_codecs)
target_include_directories(test_dispatch_rpc_bounds PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_dispatch_rpc_bounds COMMAND test_dispatch_rpc_bounds)

add_executable(test_resource_bag_layout src/tests/test_resource_bag_layout.cpp)
target_include_directories(test_resource_bag_layout PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_resource_bag_layout PRIVATE nlohmann_json::nlohmann_json aoc_items)
add_test(NAME test_resource_bag_layout COMMAND test_resource_bag_layout)












# The rules of crates on the ground (docs/trading.md 4.8, "M5 as built";
# world/dropped_crates.h): config/trade.json's settings, where a dropped
# crate lands, who may pick one up, and the registry.
add_executable(test_dropped_crates src/tests/test_dropped_crates.cpp)
target_include_directories(test_dropped_crates PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(test_dropped_crates PRIVATE
    AOC_TEST_TRADE_SETTINGS="${CMAKE_CURRENT_SOURCE_DIR}/config/trade.json"
    AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(test_dropped_crates PRIVATE nlohmann_json::nlohmann_json aoc_emit_codecs aoc_items)
add_test(NAME test_dropped_crates COMMAND test_dropped_crates)



# A crate mule's cargo when the mule despawns (docs/trading.md 4.6 and
# section 6, "Mule cargo"; world/mule_cargo_drop.h): whether a despawn lays
# the crates down, where each lands beside the mule, and that the writes
# leave every crate in one place, never two, never none.
add_executable(test_mule_cargo_drop src/tests/test_mule_cargo_drop.cpp)
target_include_directories(test_mule_cargo_drop PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_mule_cargo_drop PRIVATE nlohmann_json::nlohmann_json aoc_emit_codecs aoc_items)
add_test(NAME test_mule_cargo_drop COMMAND test_mule_cargo_drop)

# A crate on the back when its carrier dies (docs/trading.md section 6, "A
# carrier's death"; world/death_crate_drop.h): once a death, retried while
# it cannot be made, what the switch does, and where the crate lands.
add_executable(test_death_crate_drop src/tests/test_death_crate_drop.cpp)
target_include_directories(test_death_crate_drop PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(test_death_crate_drop PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(test_death_crate_drop PRIVATE nlohmann_json::nlohmann_json aoc_emit_codecs aoc_items)
add_test(NAME test_death_crate_drop COMMAND test_death_crate_drop)
add_executable(test_carried_crate_drop src/tests/test_carried_crate_drop.cpp)
target_include_directories(test_carried_crate_drop PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_carried_crate_drop PRIVATE aoc_items)

# The transfer's failure classifier is CharacterPersistence::nothing_committed (the driver's sink answers it), so the
# test links as test_player_trade_swap_db does: world_state.cpp is what character_persistence.cpp's other members call.
add_executable(test_death_crate_unknown_outcome src/tests/test_death_crate_unknown_outcome.cpp
    src/net/world_state/world_state.cpp src/items/transient_inventory_repository.cpp)
target_include_directories(test_death_crate_unknown_outcome PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(test_death_crate_unknown_outcome PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(test_death_crate_unknown_outcome PRIVATE PostgreSQL::PostgreSQL nlohmann_json::nlohmann_json spdlog::spdlog
                      Threads::Threads aoc_abilities aoc_character_persistence aoc_emit_codecs aoc_items aoc_node_layouts
                      aoc_world_data aoc_postgres_connection)

# Every writer of a stored inventory honours the carried crate drop's write block: save, save_from and save_together
# refuse a blocked owner before a statement is sent, and the marketplace plan refuses one for the static store_staged.
# The source pins need nothing; the repository's checks need AOC_DATABASE_URL and skip without one; a database of its
# own (OwnDatabase). The refusal is classified by CharacterPersistence::nothing_committed, so the test links as
# test_character_persistence does: world_state.cpp is what character_persistence.cpp's other members call.
add_executable(test_inventory_write_block src/tests/test_inventory_write_block.cpp src/net/world_state/world_state.cpp)
target_include_directories(test_inventory_write_block PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(test_inventory_write_block PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(test_inventory_write_block PRIVATE PostgreSQL::PostgreSQL nlohmann_json::nlohmann_json spdlog::spdlog
                      Threads::Threads aoc_abilities aoc_boats aoc_character_persistence aoc_emit_codecs aoc_items
                      aoc_world_data aoc_postgres_connection)





# The crates of a killed wagon (features/caravans/net/wagon_cargo_drop.h, world/mule_cargo_drop.h `wagon_crate_spot`; docs/caravans-kill.md): every crate laid on the ground BEFORE the destroy
# transaction, each crate in exactly one place whatever the transaction answers (done, refused, healed while still Active, healed and gone, healed and done, unresolved), a retry that lays nothing twice, a spot for every
# slot a wagon has, an empty wagon and an offline owner, and GameServer's side pinned at its call sites by reading the source. CaravanService calls it (test_caravan_death). Registered through AOC_TEST_TARGETS above.
add_executable(test_wagon_cargo_drop src/tests/test_wagon_cargo_drop.cpp)
target_include_directories(test_wagon_cargo_drop PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(test_wagon_cargo_drop PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(test_wagon_cargo_drop PRIVATE aoc_caravans aoc_mount_link spdlog::spdlog nlohmann_json::nlohmann_json aoc_emit_codecs aoc_items aoc_world_data aoc_abilities)

# Where GameServer's strike roads meet a trade wagon's body (publish_npc_health, burn, the pet's two roads, credit_kill, award_kill, the three
# permission questions, pair_permissions, npc_observed) and where the service tells its sink the body stands, moves and goes -- pinned by reading the source, like
# test_class_pass_pins (AOC_REPO_ROOT; GameServer needs a database). Registered through AOC_TEST_TARGETS above.
add_executable(test_caravan_combat_pins src/tests/test_caravan_combat_pins.cpp)
target_include_directories(test_caravan_combat_pins PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(test_caravan_combat_pins PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")

# What GameServer does with the caravan event (src/net/game_server/caravans.inl): its call sites pinned like test_class_pass_pins (a thin relay, one event owned, 950/951 to join/leave, the drop, field 8 through the
# quest component's one writer, the alignments into the pawn's list), ClientState's field 8 keys reset with the quest keys, and the three toasts bit for bit against design generator.
# Registered through AOC_TEST_TARGETS above.
add_executable(test_caravan_event_wiring src/tests/test_caravan_event_wiring.cpp)
target_include_directories(test_caravan_event_wiring PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(test_caravan_event_wiring PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(test_caravan_event_wiring PRIVATE aoc_connection aoc_caravans aoc_mount_link nlohmann_json::nlohmann_json aoc_emit_codecs aoc_items)








# The restart's restore of the vehicles that stand in the world (features/caravans/net/caravan_restore.h, CaravanRestore; the reviewer review CR4a of the caravans, finding 5), against a recording sink with a
# read that fails: pending until a read has answered once, a retry every 5 s with an error line each failure, the world stood once when it answers and never again, a restore nobody began never tried, and
# GameServer's call sites (start(), the tick, the relay) pinned by reading the source. Registered through AOC_TEST_TARGETS above.
add_executable(test_caravan_restore src/tests/test_caravan_restore.cpp)
target_include_directories(test_caravan_restore PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(test_caravan_restore PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(test_caravan_restore PRIVATE aoc_caravans aoc_stabled_vehicles aoc_mount_link nlohmann_json::nlohmann_json aoc_emit_codecs aoc_items)





# What a GM's `!caravan` wagon is in the database (features/caravans/storage/stabled_vehicle_store.h, docs/caravans.md M7.4 slice 5): a row Active from its first moment, written with its six parts in
# ONE transaction (StabledVehicleStore::add_active, CharacterPersistence::add_active_vehicle), each half failing leaving nothing, memory following the commit, and read back by `load` and
# `load_world` exactly. Needs AOC_DATABASE_URL and skips without one; registered through AOC_TEST_TARGETS above; a database of its own (OwnDatabase). Linked as test_stabled_vehicle_placement is.
add_executable(test_gm_wagon_row src/tests/test_gm_wagon_row.cpp src/net/world_state/world_state.cpp)
target_include_directories(test_gm_wagon_row PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_gm_wagon_row PRIVATE PostgreSQL::PostgreSQL nlohmann_json::nlohmann_json
                      spdlog::spdlog Threads::Threads
                      aoc_abilities aoc_caravans aoc_character_persistence aoc_emit_codecs aoc_node_layouts aoc_world_data aoc_postgres_connection)


# What a TURN-IN is in the database (features/caravans/storage/stabled_vehicle_store.h `turn_in`, `load_vehicle`; net/character/character_persistence.h `turn_in_vehicle`; docs/caravans.md M7.6): an Active caravan becomes Stabled
# at the node in ONE compare-and-set, its crates and parts exactly where they were and the item registry unchanged, the node's limit the purchase's rule, idempotent, memory following the commit, an owner who is not connected
# turned in from the row, and an unknown outcome read again once. Needs AOC_DATABASE_URL and skips without one; registered through AOC_TEST_TARGETS above; a database of its own (OwnDatabase). Linked as
# test_stabled_vehicle_placement is.
add_executable(test_vehicle_turn_in src/tests/test_vehicle_turn_in.cpp src/net/world_state/world_state.cpp)
target_include_directories(test_vehicle_turn_in PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_vehicle_turn_in PRIVATE PostgreSQL::PostgreSQL nlohmann_json::nlohmann_json
                      spdlog::spdlog Threads::Threads
                      aoc_abilities aoc_caravans aoc_character_persistence aoc_emit_codecs aoc_node_layouts aoc_world_data aoc_postgres_connection)

# What DESTROYING a wagon is in the database (features/caravans/storage/stabled_vehicle_store.h `destroy`; net/character/character_persistence.h `destroy_vehicle`): an Active caravan becomes
# Destroyed (state 5) in ONE compare-and-set, its parked place cleared and its crates and their registry entries taken out in the same commit, every other row and instance where it was, idempotent, a Stabled wagon
# refused, an owner who is not connected destroyed from the row, load_world not standing it, its slot freed, and an unknown outcome read again once. Needs AOC_DATABASE_URL and exits 77 (skipped, set above) without one;
# registered through AOC_TEST_TARGETS above; a database of its own (OwnDatabase). Linked as test_vehicle_turn_in is.
add_executable(test_caravan_destroy_store src/tests/test_caravan_destroy_store.cpp src/net/world_state/world_state.cpp)
target_include_directories(test_caravan_destroy_store PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_caravan_destroy_store PRIVATE PostgreSQL::PostgreSQL nlohmann_json::nlohmann_json
                      spdlog::spdlog Threads::Threads
                      aoc_abilities aoc_caravans aoc_character_persistence aoc_emit_codecs aoc_node_layouts aoc_world_data aoc_postgres_connection)


# The crates in a vehicle's store (features/caravans/storage/stabled_vehicle_store.h `write_crates`, `save_crates`, `load_crates`; net/character/character_persistence.h `store_vehicle_crates_with_goods`,
# `store_vehicle_crates_with_rows`; docs/caravans-master.md C.7, docs/caravans.md M7.4 slice 5 part 2): a crate moves between the back and a vehicle's store -- and between a warehouse's crate tab and a stabled
# vehicle's store -- in ONE transaction, each half failing leaving the rows, the bag, the registry and memory as they were, the same instance in two places refused at the commit, a vehicle that is not the
# character's never written, an unknown outcome healed from the database, `load` and `load_world` reading the crates back. Needs AOC_DATABASE_URL and skips without one; registered through AOC_TEST_TARGETS
# above; a database of its own (OwnDatabase). Linked as test_stabled_vehicle_reset is (the warehouse's rows are aoc_node_layouts').
add_executable(test_vehicle_crates src/tests/test_vehicle_crates.cpp src/net/world_state/world_state.cpp)
target_include_directories(test_vehicle_crates PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_vehicle_crates PRIVATE PostgreSQL::PostgreSQL nlohmann_json::nlohmann_json
                      spdlog::spdlog Threads::Threads
                      aoc_abilities aoc_caravans aoc_character_persistence aoc_emit_codecs aoc_node_layouts aoc_world_data aoc_postgres_connection)


# What a crate store allows (features/caravans/net/crate_rules.h; docs/caravans.md M7.4 slice 5 part 2): the five questions the wagon's window and Pack Crates both ask of a store and of the back, as
# values in and a refusal out -- the grid, a free slot, a slot that holds the crate named, the crate on the back, a back that is free -- each with its status and its reason, and the two
# components' sources read to see that neither carries a copy of them. Registered through AOC_TEST_TARGETS above.
add_executable(test_crate_rules src/tests/test_crate_rules.cpp)
target_include_directories(test_crate_rules PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(test_crate_rules PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(test_crate_rules PRIVATE aoc_caravans aoc_items)

















# The ONE builder of the export of a resource-bag-family component's class (protocol/emit/resource_storage_replication_codec.h, component_class_export), which the
# warehouse's tab and chunk classes and the wagon's container's class are exported with (docs/caravans.md M7.4, the cleanup): the builder, the three exports as they were,
# the sections serialised -- the wagon's and the warehouse's differ in ONE bit, the class entry's no-load flag -- and the two codecs' sources calling the builder and no
# longer building the package. Registered through AOC_TEST_TARGETS above.
add_executable(test_component_class_export src/tests/test_component_class_export.cpp)
target_include_directories(test_component_class_export PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(test_component_class_export PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(test_component_class_export PRIVATE aoc_caravans aoc_mount_link aoc_node_layouts nlohmann_json::nlohmann_json aoc_emit_codecs aoc_items)

# The caravans' wire writes through develop's codecs and keeps no copy of them (the whole-branch /review, S2, S5, S6): the wagon's container created by the shared dynamic
# component block of the warehouse's tab class, the turn-in's 282 StabledVehicleCodec's, the controller fields the flows share declared once -- held by reading the sources,
# because a copy that came back would write the same bits. Registered through AOC_TEST_TARGETS above.
add_executable(test_caravan_wire_shared src/tests/test_caravan_wire_shared.cpp)
target_include_directories(test_caravan_wire_shared PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(test_caravan_wire_shared PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")

# The caravans' small net helpers, each written once (features/caravans/net/caravan_util.h; the whole-branch /review, S16): what they compute, and -- by reading the sources -- that no
# caravan file keeps a copy of one. Registered through AOC_TEST_TARGETS above.
# The recover-only road of the automatic relic delivery (features/caravans/net/caravan_relic_recovery.h; GameServer::deliver_caravan_relics): the owner's vehicles are read first and always, the Reliquaries refreshed after them
# in a try of their own, so that a server without Reliquaries or with one that cannot be read never holds a wreck's crates -- and GameServer's call site pinned by reading the source. Registered through AOC_TEST_TARGETS above.
add_executable(test_caravan_relic_recovery src/tests/test_caravan_relic_recovery.cpp)
target_include_directories(test_caravan_relic_recovery PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(test_caravan_relic_recovery PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(test_caravan_relic_recovery PRIVATE aoc_caravans aoc_mount_link spdlog::spdlog nlohmann_json::nlohmann_json aoc_emit_codecs aoc_items)

add_executable(test_caravan_util src/tests/test_caravan_util.cpp)
target_include_directories(test_caravan_util PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(test_caravan_util PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(test_caravan_util PRIVATE aoc_caravans aoc_mount_link nlohmann_json::nlohmann_json aoc_emit_codecs aoc_items)

# Behavioral edge cases for the shared crate-back transfer and placement validation.
# Registered through AOC_TEST_TARGETS above.
foreach(_caravan_edge_test
        test_crate_back_move_edges
        test_caravan_placement_edges)
    add_executable(${_caravan_edge_test}
        src/tests/${_caravan_edge_test}.cpp)
    target_include_directories(${_caravan_edge_test} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(${_caravan_edge_test} PRIVATE aoc_caravans)
endforeach()

# The crate helper also reaches CaravanCargo's container writer, as test_crate_packing does.









# GmSpawnBook (net/npc/gm_spawn_book.h): the placements a GM has asked for
# and the queue waiting for the combat tick, without a GameServer.
add_executable(test_gm_spawn_book src/tests/test_gm_spawn_book.cpp)
target_include_directories(test_gm_spawn_book PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_gm_spawn_book PRIVATE nlohmann_json::nlohmann_json aoc_gm_spawn_book aoc_population_channels aoc_net_guids aoc_emit_codecs)
if(WIN32)
    target_compile_definitions(test_gm_spawn_book PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
endif()
add_test(NAME test_gm_spawn_book COMMAND test_gm_spawn_book)


# Who rides what: the property blocks MountLinkCodec writes (handles 15, 22,
# 9..13, 52..63, 66, and the open's CreatureOwnerGuid 22..25 and
# ItemInstanceGuid 5..8) and where a mount's open on a used channel starts
# (docs/mounts.md). It reads the login's and the seats' send sites for the
# pawn's Owner, hence the repository root.
add_executable(test_mount_link_codec src/tests/test_mount_link_codec.cpp)
target_include_directories(test_mount_link_codec PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(test_mount_link_codec PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(test_mount_link_codec PRIVATE spdlog::spdlog nlohmann_json::nlohmann_json aoc_mount_link aoc_population_channels aoc_net_guids aoc_emit_codecs)
add_test(NAME test_mount_link_codec COMMAND test_mount_link_codec)

# Where the first bunch bit of a data packet is: the PacketInfo rule the
# receive path, the relay and the packet parser share
# (net/connection/packet_info.h).
add_executable(test_packet_info src/tests/test_packet_info.cpp)
target_include_directories(test_packet_info PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_packet_info PRIVATE spdlog::spdlog aoc_emit_codecs aoc_connection)
add_test(NAME test_packet_info COMMAND test_packet_info)


# Ship damage (docs/boats.md 4.15): the repair rule, its config/boats.json switches and pins on the server's hull.
add_executable(test_ship_damage src/tests/test_ship_damage.cpp src/net/boats/parked_ships.cpp)
target_include_directories(test_ship_damage PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_ship_damage PRIVATE aoc_boats aoc_items aoc_emit_codecs)
target_compile_definitions(test_ship_damage PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
# Ship combat lock and PvP recall gates (world/boats/ship_combat_policy.h).
add_executable(test_ship_combat_policy src/tests/test_ship_combat_policy.cpp)
target_include_directories(test_ship_combat_policy PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_ship_combat_policy PRIVATE aoc_boats aoc_items)
target_compile_definitions(test_ship_combat_policy PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
# A ship's weapon seat (docs/boats.md 4.16): the crew, the shot, the design records it reads and pins on the server's seat.
add_executable(test_ship_weapons src/tests/test_ship_weapons.cpp src/net/boats/ship_view.cpp)
target_include_directories(test_ship_weapons PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_ship_weapons PRIVATE aoc_emit_codecs aoc_boats)
target_compile_definitions(test_ship_weapons PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
# Ship radar tracking on UActorTrackingComponent::ActorLocations (docs/boats.md 4.16, #1929): bit-exact retail
# ShipMapVisuals (variant 2) and ARadarStation::bIsOperated (handle 80) proofs, 2D range/cap/deadband planner,
# failed-send retry, shared FastArray interleaving with fishing grounds, and source pins.
add_executable(test_ship_radar src/tests/test_ship_radar.cpp)
target_include_directories(test_ship_radar PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_ship_radar PRIVATE aoc_boats aoc_items)
target_compile_definitions(test_ship_radar PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")

# ActiveBoat::forget_actors, which a recovery calls (net/boats/boat_state.h, boats.inl boat_recover_placed): what a recovered boat keeps
# and what starts again. No database.
add_executable(test_boat_state src/tests/test_boat_state.cpp)
target_include_directories(test_boat_state PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_boat_state PRIVATE aoc_boats aoc_items)
add_test(NAME test_boat_state COMMAND test_boat_state)









# Covered SnapToGround placements under low roofs/canopies receive bExactLocationSpawn (#1935).
add_executable(test_covered_spawn_policy src/tests/test_covered_spawn_policy.cpp)
target_include_directories(test_covered_spawn_policy PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_covered_spawn_policy PRIVATE aoc_world_data nlohmann_json::nlohmann_json)
if(WIN32)
    target_compile_definitions(test_covered_spawn_policy PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
endif()


# NPC leash/walk-home destination snap and preemption policy (#1933).
add_executable(test_leash_return_policy src/tests/test_leash_return_policy.cpp)
target_include_directories(test_leash_return_policy PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_leash_return_policy PRIVATE aoc_world_data)
if(WIN32)
    target_compile_definitions(test_leash_return_policy PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
endif()


# Mob ability fix Wave 1 unit tests: Kill Shot aim refresh, degenerate 0-radius hit volume guard,
# and DamageMod-scaled Mana/Stamina drain coefficient extraction (Arcane Pollen / ArcaneBlast).
add_executable(test_npc_projectile_aim_policy src/tests/test_npc_projectile_aim_policy.cpp)
target_include_directories(test_npc_projectile_aim_policy PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_npc_projectile_aim_policy PRIVATE aoc_abilities)
if(WIN32)
    target_compile_definitions(test_npc_projectile_aim_policy PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
endif()

add_executable(test_npc_hit_volume_policy src/tests/test_npc_hit_volume_policy.cpp)
target_include_directories(test_npc_hit_volume_policy PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_npc_hit_volume_policy PRIVATE aoc_abilities)
if(WIN32)
    target_compile_definitions(test_npc_hit_volume_policy PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
endif()

add_executable(test_stat_drain_coefficient src/tests/test_stat_drain_coefficient.cpp)
target_include_directories(test_stat_drain_coefficient PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_stat_drain_coefficient PRIVATE aoc_abilities)
if(WIN32)
    target_compile_definitions(test_stat_drain_coefficient PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
endif()

# Perf/OOP Wave 8 unit tests: character sync gate, driver wake schedule,
# active gatherable views, materialization proximity grid, population relevancy index.
add_executable(test_character_state_sync_gate src/tests/test_character_state_sync_gate.cpp)
target_include_directories(test_character_state_sync_gate PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_character_state_sync_gate PRIVATE aoc_player_life)
if(WIN32)
    target_compile_definitions(test_character_state_sync_gate PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
endif()

add_executable(test_driver_wake_schedule src/tests/test_driver_wake_schedule.cpp)
target_include_directories(test_driver_wake_schedule PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_driver_wake_schedule PRIVATE aoc_connection)
if(WIN32)
    target_compile_definitions(test_driver_wake_schedule PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
endif()

add_executable(test_active_gatherable_views src/tests/test_active_gatherable_views.cpp)
target_include_directories(test_active_gatherable_views PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_active_gatherable_views PRIVATE aoc_world_data)
if(WIN32)
    target_compile_definitions(test_active_gatherable_views PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
endif()

add_executable(test_materialization_spatial_index src/tests/test_materialization_spatial_index.cpp)
target_include_directories(test_materialization_spatial_index PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_materialization_spatial_index PRIVATE aoc_world_data)
if(WIN32)
    target_compile_definitions(test_materialization_spatial_index PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
endif()

add_executable(test_population_relevancy_index src/tests/test_population_relevancy_index.cpp)
target_include_directories(test_population_relevancy_index PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_population_relevancy_index PRIVATE aoc_world_data)
if(WIN32)
    target_compile_definitions(test_population_relevancy_index PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
endif()

# Perf/OOP Wave 9 unit tests: lingering zone visibility tracker, active ability expiry tracker,
# effect clock min-heap index, hate reverse index, inbound move probe cache, party frame tick gate.
add_executable(test_zone_visibility_tracker src/tests/test_zone_visibility_tracker.cpp)
target_include_directories(test_zone_visibility_tracker PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_zone_visibility_tracker PRIVATE aoc_world_data aoc_abilities)
if(WIN32)
    target_compile_definitions(test_zone_visibility_tracker PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
endif()

add_executable(test_active_ability_expiry_tracker src/tests/test_active_ability_expiry_tracker.cpp)
target_include_directories(test_active_ability_expiry_tracker PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_active_ability_expiry_tracker PRIVATE aoc_connection)
if(WIN32)
    target_compile_definitions(test_active_ability_expiry_tracker PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
endif()

add_executable(test_effect_clock_index src/tests/test_effect_clock_index.cpp)
target_include_directories(test_effect_clock_index PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_effect_clock_index PRIVATE aoc_abilities)
if(WIN32)
    target_compile_definitions(test_effect_clock_index PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
endif()

add_executable(test_hate_reverse_index src/tests/test_hate_reverse_index.cpp)
target_include_directories(test_hate_reverse_index PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_hate_reverse_index PRIVATE aoc_world_data)
if(WIN32)
    target_compile_definitions(test_hate_reverse_index PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
endif()

add_executable(test_inbound_move_probe_cache src/tests/test_inbound_move_probe_cache.cpp)
target_include_directories(test_inbound_move_probe_cache PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_inbound_move_probe_cache PRIVATE aoc_connection)
if(WIN32)
    target_compile_definitions(test_inbound_move_probe_cache PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
endif()

add_executable(test_party_frame_tick_gate src/tests/test_party_frame_tick_gate.cpp src/net/party_frame_tick_gate.cpp)
target_include_directories(test_party_frame_tick_gate PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
if(WIN32)
    target_compile_definitions(test_party_frame_tick_gate PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
endif()

# NpcPlacement::interactable's heap box (world/npc.h Boxed): the placement
# stays small and the box copies like the optional it replaced.
add_executable(test_npc_placement_box src/tests/test_npc_placement_box.cpp)
target_include_directories(test_npc_placement_box PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_npc_placement_box PRIVATE nlohmann_json::nlohmann_json aoc_abilities aoc_world_data aoc_emit_codecs aoc_util)





# GmBoardAccept (features/commissions/net/gm_board_accept.h): a game master's `!commission accept` of a node-board row off the window's
# list, against the shipped design/ files. Registered through AOC_TEST_TARGETS above.
add_executable(test_gm_board_accept src/tests/test_gm_board_accept.cpp)
target_include_directories(test_gm_board_accept PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(test_gm_board_accept PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(test_gm_board_accept PRIVATE aoc_node_layouts nlohmann_json::nlohmann_json aoc_items aoc_world_data)







# How EquipmentService's refusal words are read (src/items/store_refusal.h, src/features/commodity_crates/net/crate_sale.h payout_refusal_callout): each wording is still thrown by
# equipment_service.cpp and is read as a plot craft and a crate sale tell it. Registered through AOC_TEST_TARGETS above.
add_executable(test_store_refusal src/tests/test_store_refusal.cpp)
target_include_directories(test_store_refusal PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(test_store_refusal PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(test_store_refusal PRIVATE aoc_commodity_crates aoc_items)





# The quality of a packed commodity crate (src/world/crate_quality.h, docs/trading.md "Where the captures differ from what is built"): the five captured node packs' stacks
# entry by entry, the rule's edges and its widest denominators. That the planners call it is held by test_outpost_station_craft and test_harbour_crate_trade.
# Registered through AOC_TEST_TARGETS above.
add_executable(test_crate_quality src/tests/test_crate_quality.cpp)
target_include_directories(test_crate_quality PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_crate_quality PRIVATE aoc_items aoc_world_data)


# Where a slot goes on the action bar (src/net/character/actionbar_placement.h): the free-slot walk an automatic skill's place asks, and the Drop Crate button's place,
# held to Kal Torhum's and Joeva's bank 2 as the captures show them. That GameServer::hotbar_slot_for calls the walk is pinned in test_atomic_call_sites.
# Registered through AOC_TEST_TARGETS above.
add_executable(test_actionbar_placement src/tests/test_actionbar_placement.cpp)
target_include_directories(test_actionbar_placement PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_actionbar_placement PRIVATE aoc_player_life aoc_emit_codecs)

add_executable(test_actionbar_updates src/tests/test_actionbar_updates.cpp)
target_include_directories(test_actionbar_updates PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(test_actionbar_updates PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(test_actionbar_updates PRIVATE aoc_player_life aoc_emit_codecs)


if(MSVC)
endif()








# The loot rarity audit's driver (docs/loot-rarity-audit.md): the production
# loot roll, run by tools/check_loot_rarity.py --driver against the script's
# own quality oracle.
add_executable(check_loot_rarity tools/check_loot_rarity.cpp)
target_include_directories(check_loot_rarity PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(check_loot_rarity PRIVATE aoc_items)

# wiki_drop_rates + test_wiki_drop_rates live in modules/management/CMakeLists.txt.




add_executable(test_chat_commands src/tests/test_chat_commands.cpp)
target_link_libraries(test_chat_commands PRIVATE aoc_chat_commands)
target_include_directories(test_chat_commands PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_chat_commands COMMAND test_chat_commands)

add_executable(test_dev_command_gate src/tests/test_dev_command_gate.cpp src/net/chat_commands.cpp)
target_include_directories(test_dev_command_gate PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_dev_command_gate COMMAND test_dev_command_gate)
add_executable(test_gm_send src/tests/test_gm_send.cpp src/net/chat_commands.cpp)
target_include_directories(test_gm_send PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(test_gm_send PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")





add_executable(test_freehold_mob_clearance src/tests/test_freehold_mob_clearance.cpp)
target_include_directories(test_freehold_mob_clearance PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(test_freehold_mob_clearance PRIVATE
    AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(test_freehold_mob_clearance PRIVATE aoc_node_layouts spdlog::spdlog nlohmann_json::nlohmann_json aoc_chat_commands aoc_emit_codecs)
if(WIN32)
    target_compile_definitions(test_freehold_mob_clearance PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
endif()
add_test(NAME test_freehold_mob_clearance COMMAND test_freehold_mob_clearance)



# test_freehold_upkeep: weekly freehold upkeep settings, tiered billing, service state machine, and
# Postgres integration (migration 220: charge, grace, recovery, atomic eviction with chest-to-mail return).
add_executable(test_freehold_upkeep src/tests/test_freehold_upkeep.cpp)
target_include_directories(test_freehold_upkeep PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_freehold_upkeep PRIVATE aoc_node_layouts PostgreSQL::PostgreSQL Threads::Threads)
target_compile_definitions(test_freehold_upkeep PRIVATE
    AOC_TEST_CONFIG_FREEHOLDS="${CMAKE_CURRENT_SOURCE_DIR}/config/freeholds.json")

# ── test_patrol_routes (world/patrol_route.h: the next waypoint by strategy) ──
add_executable(test_patrol_routes src/tests/test_patrol_routes.cpp)
target_include_directories(test_patrol_routes PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_patrol_routes PRIVATE aoc_world_data)











# NodeReputations and the connection's key chain: rows read once, a committed grant, the whole map then one change at a time.
add_executable(test_node_reputations src/tests/test_node_reputations.cpp)
target_include_directories(test_node_reputations PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_node_reputations PRIVATE aoc_node_layouts spdlog::spdlog aoc_emit_codecs)

# MayorMessages: who may set a node's message, what is refused, the cooldown, and who is told.
add_executable(test_mayor_messages src/tests/test_mayor_messages.cpp)
target_include_directories(test_mayor_messages PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_mayor_messages PRIVATE aoc_node_layouts spdlog::spdlog nlohmann_json::nlohmann_json aoc_emit_codecs)

# MayorMessageStore: skipped without AOC_DATABASE_URL, runs in its own scratch schema (migration 49).
add_executable(test_mayor_message_store src/tests/test_mayor_message_store.cpp)
target_include_directories(test_mayor_message_store PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_mayor_message_store PRIVATE aoc_node_layouts PostgreSQL::PostgreSQL)
add_test(NAME test_mayor_message_store COMMAND test_mayor_message_store)

add_executable(test_mayor_election_store src/tests/test_mayor_election_store.cpp)
target_include_directories(test_mayor_election_store PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_mayor_election_store PRIVATE aoc_node_layouts PostgreSQL::PostgreSQL)
add_test(NAME test_mayor_election_store COMMAND test_mayor_election_store)

# PlaytimeStore: skipped without AOC_DATABASE_URL, runs in a database of its own (migration 81).
add_executable(test_playtime_store src/tests/test_playtime_store.cpp)
target_include_directories(test_playtime_store PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_playtime_store PRIVATE aoc_node_layouts PostgreSQL::PostgreSQL nlohmann_json::nlohmann_json)
add_test(NAME test_playtime_store COMMAND test_playtime_store)

# QuestStore: a character's commissions, with the second objective of migration 104 and the reached points of migration 107. Skipped
# without AOC_DATABASE_URL, runs in a database of its own; registered through AOC_TEST_TARGETS above, not with its own add_test here.
add_executable(test_quest_store src/tests/test_quest_store.cpp)
target_include_directories(test_quest_store PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_quest_store PRIVATE aoc_node_layouts PostgreSQL::PostgreSQL nlohmann_json::nlohmann_json)

# NodeReputationStore: skipped without AOC_DATABASE_URL, runs in its own scratch database (migration 36).
add_executable(test_node_reputation_store src/tests/test_node_reputation_store.cpp)
target_include_directories(test_node_reputation_store PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_node_reputation_store PRIVATE aoc_node_layouts PostgreSQL::PostgreSQL)
add_test(NAME test_node_reputation_store COMMAND test_node_reputation_store)















# Mayoral elections (src/features/elections, docs/mayor-elections.md): the 397 / 763 codec against the captured 763, the
# calendar against retail's SEEN boundaries, the cycle against a fake sink and clock, and fill() re-encoding retail's
# two ActiveElection 209s bit for bit. No database. Registered through AOC_TEST_TARGETS above.











# Corruption (docs/pvp-corruption.md): the kill's and the death's formulas (GameStatProfile 0x636A8AD25678), and
# NotifyCorruptionDeltaForKill / NotifyCorruptionLostForDying against four retail packets (net/captured_pvp_corruption.h)
# with PvpFlags' rule of when a kill gives Corruption and what a death takes, against the recording sink.
add_executable(test_corruption_rules src/tests/test_corruption_rules.cpp)
target_link_libraries(test_corruption_rules PRIVATE aoc_pvp)





# Where GameServer calls the lawless zones, pinned at the call sites by reading the source (AOC_REPO_ROOT, as test_class_pass_pins does; GameServer
# needs a database): the catalog from LawlessZoneCatalog::kFile, tick in the combat loop under client_mu_, disconnected on the logout path, the sink's
# zone from the voxel map. Registered through AOC_TEST_TARGETS above.
add_executable(test_lawless_zone_pins src/tests/test_lawless_zone_pins.cpp)
target_include_directories(test_lawless_zone_pins PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(test_lawless_zone_pins PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")

# The world events' pure core (src/features/dynamic_events/README.md), M1: the catalog and the sets on the committed generated
# files (Goblin Grave Robbers as DESIGN.md M1 states it, the 95 roots and 104 slots), the interpreter on Goblin's and the
# Firebrand lockout's trees and on small trees of its own (the six triggers, completes_quest, locals without case, the NOT
# group), the spawn book (the budget, Refill 60 +/- 15 s over 10,000 draws, close, the gate, respawn 0), the membership (the
# extents, the 10% edge, Leave Event, the dead), the state file's round trip, and the runtime end to end on Goblin with a fake
# sink and a fake clock (start, 17 stands, kills, respawn only in stage 1, the 600 s reward, the end, stop, restart cleanup,
# the Firebrand lockout across a restart), and the wire held to the protocol observations (test_global_quest_codec: GameState field
# 32's open, participants and delete records, Goblin's join and leave -- toast, fields 2 + 4 -- bit for bit, on the fixtures
# design generator cuts). No database, no socket. Registered through AOC_TEST_TARGETS above.
# M2: the calendar's crons (test_event_schedule: the five shapes the slots use, R drawn once a period, wrapping ranges),
# the objectives' map circles (test_event_markers: the Grem boss's, packs, merge, cap, clamp), the stages end to end
# (test_event_stages: Grem's stage change in retail's order, Arbor's expiry and its reward as a cooldown, the field-32
# stage items, the 600 s switch) and the schedule (test_event_scheduler: both clocks, R kept over a restart, a retail
# day, housekeeping with the schedule off, pauses, the realm clock).
# M3: the rewards (test_world_event_rewards: the reward tables in the reward-table catalog's schema, the 89 chests'
# interaction, the operator file's reward keys, the formulas at fixed levels, the roll at a quest's start, the reward
# stage, the chest as an object, the press, the take and the end, with a fake sink and clock).
# M4a: the 19 kill, timer and stage events (test_event_kill_events: the 17 that can be done here played to their end, the
# two that cannot refused without force, idle runs, the approximated kill pools, the info lines, their retail slots).
# M4b: the 24 DefendNPC, turn-in and participants events (test_event_defend_events: played, a defended NPC's death, the
# held trackers of rule 2.3.9, refusals, skips, idle runs, their retail slots).
# M4c: Lawless PvP, Firebrand and its lockout, Innocent Favor and Skla'Risha (test_event_effect_events: the effects and
# Combatant on the participants and off again, one run per level zone, run numbers, the area-map variable set back, the
# lockout's 64 hours, the slotless boss at her place, idle runs, info, the retail hour).
# M4d: the eight GM-only events (test_event_gm_only_events: marked and placed by the data, never scheduled, the two
# node-war events refused for want of a place, the six others started, played, skipped and left idle).
# Runtime parity (2026-11-23; test_event_runtime_parity: one run a place, the stage Timeout as a safety net only, KaBloom's
# borrowed census, Pyrespire's closed slot, the end line's stage and won flag, the operator file's modes).
# Harbinger H0: the Master by GM start only (test_harbinger_rules: region words, the core alone and no spread, the held
# chests, the phases in turn, the lockout, the region's box and field-32 place, never scheduled, a restart); H0b the
# region filters; H1 the Exterior standing with a run, P0's bar filled by its kills, the harbinger_exterior modes,
# exterior_always_on and the runtime's load with the Exterior up; H4 P1's three waves, their countdowns, refills and
# leftovers in every region; H5a P2's Ancient Commander per region, its kill to P3, its timeout to Victory, and what a GM
# is told when it cannot count (an uncounted death, a despawn, a refused stand), over a restart and a crash too.
foreach(_aoc_dynamic_events_test test_event_state_file test_event_schedule test_event_markers)
    add_executable(${_aoc_dynamic_events_test} src/tests/${_aoc_dynamic_events_test}.cpp)
    target_include_directories(${_aoc_dynamic_events_test} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(${_aoc_dynamic_events_test} PRIVATE aoc_dynamic_events nlohmann_json::nlohmann_json)
    target_compile_definitions(${_aoc_dynamic_events_test} PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
endforeach()

# The creatures an effect stands (src/features/creature_adds/README.md): test_spawn_location (the evaluator over every location
# expression of design/spawn-npcs.json, exact values, the spawn point of each location type) and test_creature_adds (the tracker
# against a fake sink: stands, cap, retirements, threat). No database, no socket. Registered through AOC_TEST_TARGETS above.











# GuildBankStore (migration 78): a transfer as one transaction with the wallet, the floor at zero, the ledger, the cascade of a disband.
# Needs AOC_DATABASE_URL and skips without one; a database of its own (OwnDatabase).
# GuildBankService through a fake sink, no database: the parse edges, the rights (the leader holds all), every refusal code, the rate limit,
# the 900-character reply, the cache after a failed transfer, the new state pushed to the other online members after a move (#1442).
add_executable(test_guild_bank_service src/tests/test_guild_bank_service.cpp)
target_include_directories(test_guild_bank_service PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(test_guild_bank_service PRIVATE
    AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(test_guild_bank_service PRIVATE aoc_node_layouts)

# Devtools/GM API tests live in modules/management/CMakeLists.txt.
add_executable(test_gm_records src/tests/test_gm_records.cpp)
target_include_directories(test_gm_records PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_gm_records PRIVATE aoc_gm_tools)
add_test(NAME test_gm_records COMMAND test_gm_records)
add_executable(test_gm_chat_feed src/tests/test_gm_chat_feed.cpp)
add_executable(test_gm_chat_filter src/tests/test_gm_chat_filter.cpp)
target_include_directories(test_gm_chat_filter PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_gm_chat_filter PRIVATE aoc_gm_tools)
target_include_directories(test_gm_chat_feed PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_gm_chat_feed PRIVATE aoc_gm_tools Threads::Threads)
add_executable(test_gm_chat_archive src/tests/test_gm_chat_archive.cpp)
target_include_directories(test_gm_chat_archive PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_gm_chat_archive PRIVATE aoc_gm_tools Threads::Threads)
add_executable(test_gm_chat_delivery src/tests/test_gm_chat_delivery.cpp)
target_include_directories(test_gm_chat_delivery PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_gm_chat_delivery PRIVATE aoc_emit_codecs aoc_connection)
add_executable(test_gm_log_feed src/tests/test_gm_log_feed.cpp)
target_include_directories(test_gm_log_feed PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_gm_log_feed PRIVATE aoc_gm_tools Threads::Threads)
add_executable(test_gm_moderation src/tests/test_gm_moderation.cpp)
target_include_directories(test_gm_moderation PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_gm_moderation PRIVATE aoc_gm_tools)

add_executable(test_gm_chat_ban src/tests/test_gm_chat_ban.cpp)
target_include_directories(test_gm_chat_ban PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_gm_chat_ban PRIVATE aoc_gm_tools)
add_executable(test_gm_permissions src/tests/test_gm_permissions.cpp)
target_include_directories(test_gm_permissions PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(test_gm_permissions PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(test_gm_permissions PRIVATE aoc_gm_tools)
# Every registered GM command has one catalog entry with its power and arguments (features/gm_tools/data/command_catalog.h).
# Restricted character names: folding, the trigger on every name write and the store (migration 144).
add_executable(test_restricted_names src/tests/test_restricted_names.cpp)
target_include_directories(test_restricted_names PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_restricted_names PRIVATE aoc_gm_tools)
add_executable(test_command_metadata src/tests/test_command_metadata.cpp)
target_include_directories(test_command_metadata PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(test_command_metadata PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(test_command_metadata PRIVATE aoc_gm_tools)
add_executable(test_gm_permission_store src/tests/test_gm_permission_store.cpp)
target_include_directories(test_gm_permission_store PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_gm_permission_store PRIVATE aoc_gm_tools)
# The development account's GM line on a local dev instance (permissions.h development_account_trusted); GameServer's
# four gates are pinned by text. Registered through AOC_TEST_TARGETS above.
add_executable(test_gm_development_account src/tests/test_gm_development_account.cpp)
target_include_directories(test_gm_development_account PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(test_gm_development_account PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(test_gm_development_account PRIVATE aoc_gm_tools)

add_executable(test_guild_bank_store src/tests/test_guild_bank_store.cpp)
target_include_directories(test_guild_bank_store PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_guild_bank_store PRIVATE aoc_node_layouts PostgreSQL::PostgreSQL)




# BuyOrderStore (migration 62) against a real database; needs AOC_DATABASE_URL.
add_executable(test_buy_order_store src/tests/test_buy_order_store.cpp)
target_include_directories(test_buy_order_store PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_buy_order_store PRIVATE aoc_node_layouts PostgreSQL::PostgreSQL Threads::Threads)


# A turn-in's one transaction against a real database (the bags, Node_Currency, the order, the stock); needs AOC_DATABASE_URL.
add_executable(test_buy_order_turn_in src/tests/test_buy_order_turn_in.cpp src/net/world_state/world_state.cpp)
target_include_directories(test_buy_order_turn_in PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_buy_order_turn_in PRIVATE PostgreSQL::PostgreSQL nlohmann_json::nlohmann_json
                      spdlog::spdlog Threads::Threads
                      aoc_abilities aoc_character_persistence aoc_emit_codecs aoc_node_layouts aoc_world_data aoc_postgres_connection)


add_executable(test_tutorials src/tests/test_tutorials.cpp)
target_link_libraries(test_tutorials PRIVATE aoc_tutorials)
add_executable(test_tutorial_store src/tests/test_tutorial_store.cpp)
target_link_libraries(test_tutorial_store PRIVATE aoc_tutorials nlohmann_json::nlohmann_json Threads::Threads)




# The `!market` dev command's words and the requests it builds (features/marketplace/dev/marketplace_dev_command.h).
add_executable(test_marketplace_dev_command src/tests/test_marketplace_dev_command.cpp)
target_include_directories(test_marketplace_dev_command PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_marketplace_dev_command PRIVATE aoc_node_layouts spdlog::spdlog nlohmann_json::nlohmann_json aoc_emit_codecs)
target_compile_definitions(test_marketplace_dev_command PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")

# Where GameServer joins the marketplace's closing rule to the world (docs/marketplace.md "When the Manager goes"): the two node_changed calls,
# what the relay answers the rule with, the closed return's one transaction and the setting. Reads GameServer's source; links nothing.
add_executable(test_marketplace_closure_pins src/tests/test_marketplace_closure_pins.cpp)
target_include_directories(test_marketplace_closure_pins PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(test_marketplace_closure_pins PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")


# The in-game mail service with a recording sink and an in-memory store, no GameServer: the window's open, the reads, the
# deletes, the claims in retail's order, the full bag and retail's checks (docs/mail.md).
add_executable(test_mail src/tests/test_mail.cpp)
target_include_directories(test_mail PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(test_mail PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(test_mail PRIVATE aoc_node_layouts spdlog::spdlog nlohmann_json::nlohmann_json aoc_emit_codecs)

# MailStore (migration 111) against a real database; needs AOC_DATABASE_URL and skips without it.
add_executable(test_mail_store src/tests/test_mail_store.cpp)
target_include_directories(test_mail_store PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_mail_store PRIVATE aoc_node_layouts aoc_postgres_connection PostgreSQL::PostgreSQL Threads::Threads)

# The mail's stored steps as GameServer composes them (a claim through store_with_money, an expired listing's return, a sale
# paid by mail) against a real database; needs AOC_DATABASE_URL and skips without it.
add_executable(test_mail_stored_steps src/tests/test_mail_stored_steps.cpp src/net/world_state/world_state.cpp)
target_include_directories(test_mail_stored_steps PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_mail_stored_steps PRIVATE PostgreSQL::PostgreSQL nlohmann_json::nlohmann_json
                      spdlog::spdlog Threads::Threads
                      aoc_abilities aoc_character_persistence aoc_emit_codecs aoc_node_layouts aoc_world_data aoc_postgres_connection)

# MarketplaceStore (migration 110) against a real database; needs AOC_DATABASE_URL and skips without it.
add_executable(test_marketplace_store src/tests/test_marketplace_store.cpp)
target_include_directories(test_marketplace_store PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_marketplace_store PRIVATE aoc_node_layouts aoc_postgres_connection PostgreSQL::PostgreSQL Threads::Threads)

# MarketplaceStoreReads (the worker's own connection, statement_timeout, reconnect) against a real database; needs AOC_DATABASE_URL.
add_executable(test_marketplace_store_reads src/tests/test_marketplace_store_reads.cpp)
target_include_directories(test_marketplace_store_reads PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_marketplace_store_reads PRIVATE aoc_node_layouts aoc_postgres_connection PostgreSQL::PostgreSQL Threads::Threads)

# Two Marketplace instances with a pool each on one database: what one lists the other shows, and the races end with one winner.
# Needs AOC_DATABASE_URL; red until the listings leave the service's memory (feature/market-listings-db).
add_executable(test_marketplace_shared src/tests/test_marketplace_shared.cpp)
target_include_directories(test_marketplace_shared PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_marketplace_shared PRIVATE aoc_node_layouts aoc_emit_codecs spdlog::spdlog aoc_postgres_connection PostgreSQL::PostgreSQL Threads::Threads)

# MarketplaceWorker (the market's database thread): FIFO, the two bounds, stop with queued jobs, a throwing job, drain on the caller; no database.
add_executable(test_marketplace_worker src/tests/test_marketplace_worker.cpp)
target_include_directories(test_marketplace_worker PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_marketplace_worker PRIVATE aoc_node_layouts spdlog::spdlog Threads::Threads)

# One stored step of the market (listing, purchase, removal, description) as one transaction on the worker's connection, on the real stores;
# needs AOC_DATABASE_URL and skips without it.
add_executable(test_marketplace_write src/tests/test_marketplace_write.cpp)
target_include_directories(test_marketplace_write PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_marketplace_write PRIVATE aoc_node_layouts aoc_items aoc_postgres_connection PostgreSQL::PostgreSQL
                      nlohmann_json::nlohmann_json spdlog::spdlog Threads::Threads)

# The plan and the adoption of a stored market step on the game thread (marketplace_plan.h, marketplace_adoption.h): grant_all over pinned bags with no
# database, NoRoom, the relog and logout in flight, the purse generation rule, and the plan functions' call site in marketplace.inl (AOC_REPO_ROOT, as
# test_class_pass_pins does). Needs no database.
add_executable(test_marketplace_plan src/tests/test_marketplace_plan.cpp)
target_include_directories(test_marketplace_plan PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(test_marketplace_plan PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(test_marketplace_plan PRIVATE aoc_node_layouts spdlog::spdlog nlohmann_json::nlohmann_json)

# The adoption on the real stores: memory equals the database whichever writer of a purse (the buyer's, the seller's, the node treasury) committed first.
# Needs AOC_DATABASE_URL and skips without it. WorldState is compiled in as test_purse_generation does.
add_executable(test_marketplace_adoption_db src/tests/test_marketplace_adoption_db.cpp src/net/world_state/world_state.cpp)
target_include_directories(test_marketplace_adoption_db PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_marketplace_adoption_db PRIVATE aoc_node_layouts aoc_items aoc_postgres_connection PostgreSQL::PostgreSQL
                      nlohmann_json::nlohmann_json spdlog::spdlog Threads::Threads aoc_abilities aoc_world_data aoc_emit_codecs)

# The market's writes off the game thread (800-803: prefetch, plan, store job, adopt) on the real Marketplace, plan, adoption and write, one hop at a time with the
# game's moves in the gaps (a save, a logout, a relog, a killed connection, a stop, a full queue, a row lock); needs AOC_DATABASE_URL for the scenarios. The call-site pins run without it.
add_executable(test_marketplace_async_writes src/tests/test_marketplace_async_writes.cpp)
target_include_directories(test_marketplace_async_writes PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(test_marketplace_async_writes PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(test_marketplace_async_writes PRIVATE aoc_node_layouts aoc_emit_codecs aoc_items aoc_postgres_connection PostgreSQL::PostgreSQL
                      nlohmann_json::nlohmann_json spdlog::spdlog Threads::Threads)










# node.maintenance_charge and node.maintenance_latest (migration 205) through NodeMaintenanceStore; needs AOC_DATABASE_URL, skips without it.
# Registered through AOC_TEST_TARGETS above.
add_executable(test_node_maintenance_store src/tests/test_node_maintenance_store.cpp)
target_include_directories(test_node_maintenance_store PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_node_maintenance_store PRIVATE aoc_node_layouts PostgreSQL::PostgreSQL Threads::Threads)




# NodeExperienceStore: skipped without AOC_DATABASE_URL, runs in a database of its own (migration 37).
add_executable(test_node_experience_store src/tests/test_node_experience_store.cpp)
target_include_directories(test_node_experience_store PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_node_experience_store PRIVATE aoc_node_layouts PostgreSQL::PostgreSQL)
add_test(NAME test_node_experience_store COMMAND test_node_experience_store)


# NodeMayorService (src/features/nodes/net/node_mayor_service.h): one write path for `!mayor` and `!setmayor` -- the base row
# is the stored one, the displaced mayor is re-read and told, a failure changes nothing -- against a fake sink, plus a
# source pin on node_commands.inl. Needs no database; registered through AOC_TEST_TARGETS above.
add_executable(test_node_mayor_service src/tests/test_node_mayor_service.cpp)
target_include_directories(test_node_mayor_service PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(test_node_mayor_service PRIVATE
    AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(test_node_mayor_service PRIVATE aoc_node_layouts spdlog::spdlog nlohmann_json::nlohmann_json aoc_chat_commands aoc_emit_codecs)
if(WIN32)
    target_compile_definitions(test_node_mayor_service PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
endif()





add_executable(test_name_match src/tests/test_name_match.cpp src/world/name_match.cpp)
target_include_directories(test_name_match PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)




add_executable(test_ability_trigger_codec src/tests/test_ability_trigger_codec.cpp)
target_link_libraries(test_ability_trigger_codec PRIVATE aoc_emit_codecs)
target_include_directories(test_ability_trigger_codec PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_ability_trigger_codec COMMAND test_ability_trigger_codec)

add_executable(test_rpc_parameters src/tests/test_rpc_parameters.cpp)
target_link_libraries(test_rpc_parameters PRIVATE aoc_emit_codecs)
target_include_directories(test_rpc_parameters PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_rpc_parameters COMMAND test_rpc_parameters)

# The mount's own action bar and the rider/mount link blocks written around a
# ride (protocol/emit/actionbar_codec.h, mount_link_codec.h). It links the same
# two libraries test_mount_link_codec does, so a case moved between the two
# files, or a net/npc header either one comes to include, needs nothing here.
add_executable(test_mount_codecs src/tests/test_mount_codecs.cpp)
target_include_directories(test_mount_codecs PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_mount_codecs PRIVATE spdlog::spdlog nlohmann_json::nlohmann_json aoc_mount_link aoc_population_channels aoc_net_guids aoc_emit_codecs)
add_test(NAME test_mount_codecs COMMAND test_mount_codecs)

add_executable(test_actionbar_codec src/tests/test_actionbar_codec.cpp)
target_include_directories(test_actionbar_codec PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_actionbar_codec PRIVATE nlohmann_json::nlohmann_json aoc_emit_codecs aoc_character_persistence)
add_test(NAME test_actionbar_codec COMMAND test_actionbar_codec)

# util::write_json_file: whole file or none, and one failure rule (throw,
# no temporary left) for every writer that shares it.
add_executable(test_json_file src/tests/test_json_file.cpp)
target_link_libraries(test_json_file PRIVATE aoc_util)
add_test(NAME test_json_file COMMAND test_json_file)











# A player's death: the CombatInfo flag, the last death location and the
# client's respawn requests, each held against the protocol observations; and the
# per-connection reconciler with its auto-revive timer (docs/abilities.md).
add_executable(test_player_death_codec src/tests/test_player_death_codec.cpp)
target_include_directories(test_player_death_codec PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_player_death_codec PRIVATE nlohmann_json::nlohmann_json aoc_abilities aoc_player_life aoc_emit_codecs aoc_world_data)
add_test(NAME test_player_death_codec COMMAND test_player_death_codec)



add_executable(test_player_death src/tests/test_player_death.cpp)
target_include_directories(test_player_death PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_player_death PRIVATE nlohmann_json::nlohmann_json aoc_abilities aoc_player_life aoc_world_data)
add_test(NAME test_player_death COMMAND test_player_death)

# Moving a player: the correction retail moves one with, rebuilt against eight
# protocol observations; and the conversation a teleport has with the client's moves,
# with the Emberspring !goto names, fed the shipped config/world/embersprings.json
# (docs/moving-a-player.md).
add_executable(test_move_response_codec src/tests/test_move_response_codec.cpp)
target_link_libraries(test_move_response_codec PRIVATE aoc_emit_codecs)
target_include_directories(test_move_response_codec PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_move_response_codec COMMAND test_move_response_codec)





# A lock's walk hold and the release it owes (net/character/walk_hold.h; docs/moving-a-player.md, "A lock's walk hold and its release"):
# the rules driven on a clock of the test's own, and GameServer's call sites pinned by reading the source (AOC_REPO_ROOT, as
# test_login_refresh_pins does). Registered through AOC_TEST_TARGETS above, not with its own add_test here.
add_executable(test_walk_hold src/tests/test_walk_hold.cpp)
target_include_directories(test_walk_hold PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(test_walk_hold PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(test_walk_hold PRIVATE aoc_player_life)

# Respawning at an Emberspring: the respawn window's two RPCs rebuilt against
# three protocol observations; and the choice list, the judging of a choice and the
# order -- placed, then revived, then let fall -- fed the shipped
# config/world/embersprings.json (docs/moving-a-player.md).
add_executable(test_respawn_choices_codec src/tests/test_respawn_choices_codec.cpp)
target_link_libraries(test_respawn_choices_codec PRIVATE aoc_emit_codecs)
target_include_directories(test_respawn_choices_codec PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_respawn_choices_codec COMMAND test_respawn_choices_codec)


# The mount cosmetic a player wears, on its PlayerInfo (handles 44/47/50),
# against retail's "equip costume mount" and "unequip costume mount"
# (protocol/emit/mount_cosmetic_codec.h, docs/mounts.md "Mount cosmetics").
add_executable(test_mount_cosmetic_codec src/tests/test_mount_cosmetic_codec.cpp)
target_include_directories(test_mount_cosmetic_codec PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_mount_cosmetic_codec PRIVATE aoc_emit_codecs)
add_test(NAME test_mount_cosmetic_codec COMMAND test_mount_cosmetic_codec)






# NpcRootMotionFeed (net/npc/npc_root_motion_feed.h): which update of a creature's swing carries RepRootMotion's montage
# reference, per watcher, against a fake sink. It needs only the codec (aoc_emit_codecs); the montage type is a header.
# Registered through AOC_TEST_TARGETS above.
add_executable(test_npc_root_motion_feed src/tests/test_npc_root_motion_feed.cpp src/net/npc/npc_root_motion_feed.cpp)
target_include_directories(test_npc_root_motion_feed PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_npc_root_motion_feed PRIVATE aoc_emit_codecs)

# Where GameServer feeds a creature's swing to NpcRootMotionFeed, pinned at the call sites by reading the source (AOC_REPO_ROOT,
# as test_gm_spawn_world_pins does; GameServer needs a database): the relay, begin at the three announces, end, attach in
# send_npc_movement and no thinning while the feed is active. Registered through AOC_TEST_TARGETS above.
add_executable(test_npc_root_motion_pins src/tests/test_npc_root_motion_pins.cpp)
target_compile_definitions(test_npc_root_motion_pins PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")

# Compile the production ground methods against a recording transport. Keep the
# methods verbatim so expiry regressions fail at runtime without a live server.
set(_sport_ground_source "${CMAKE_CURRENT_SOURCE_DIR}/src/net/game_server/sport_fishing.cpp")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_sport_ground_source}")
file(READ "${_sport_ground_source}" _sport_ground_body)
set(_sport_ground_methods "")
foreach(_sport_ground_span IN ITEMS
    "std::optional<size_t> GameServer::sport_ground_at(|std::string GameServer::sport_ground_label("
    "void GameServer::sport_track_grounds(|aoc::world::fishing::SportNetRef GameServer::sport_ground_actor("
    "aoc::world::fishing::SportNetRef GameServer::sport_ground_actor(|void GameServer::tick_sport_fishing(")
    string(REPLACE "|" ";" _sport_ground_markers "${_sport_ground_span}")
    list(GET _sport_ground_markers 0 _sport_ground_begin)
    list(GET _sport_ground_markers 1 _sport_ground_end)
    string(FIND "${_sport_ground_body}" "${_sport_ground_begin}" _sport_ground_first)
    string(FIND "${_sport_ground_body}" "${_sport_ground_end}" _sport_ground_last)
    if(_sport_ground_first LESS 0 OR _sport_ground_last LESS_EQUAL _sport_ground_first)
        message(FATAL_ERROR "Sport fishing ground test method boundaries changed")
    endif()
    math(EXPR _sport_ground_length "${_sport_ground_last} - ${_sport_ground_first}")
    string(SUBSTRING "${_sport_ground_body}" ${_sport_ground_first} ${_sport_ground_length} _sport_ground_method)
    string(REPLACE "GameServer::" "" _sport_ground_method "${_sport_ground_method}")
    string(APPEND _sport_ground_methods "${_sport_ground_method}\n")
endforeach()
string(REPLACE "std::optional<aoc::world::fishing::SportWater> water,"
               "std::optional<aoc::world::fishing::SportWater> water = std::nullopt,"
               _sport_ground_methods "${_sport_ground_methods}")
string(REPLACE "double slack_cm)" "double slack_cm = 0)" _sport_ground_methods "${_sport_ground_methods}")
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/sport_fishing_ground_methods.inc" "${_sport_ground_methods}")










# The lifts (world/elevator_catalog.h, net/emitters/elevator_shaft_emitter.h,
# docs/elevators.md "The lifts"): the shipped config/world/elevators.json and
# config/elevators.json, the shaft's cycle, its open taken apart bit by bit,
# and a move made on a platform put in the world.
foreach(_aoc_elevator_test test_elevator_clock)
    add_executable(${_aoc_elevator_test} src/tests/${_aoc_elevator_test}.cpp)
    target_include_directories(${_aoc_elevator_test} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_compile_definitions(${_aoc_elevator_test} PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
    target_link_libraries(${_aoc_elevator_test} PRIVATE nlohmann_json::nlohmann_json)
    if(WIN32)
        target_compile_definitions(${_aoc_elevator_test} PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    endif()
    add_test(NAME ${_aoc_elevator_test} COMMAND ${_aoc_elevator_test})
endforeach()
add_executable(test_elevator_defaults src/tests/test_elevator_defaults.cpp)
target_include_directories(test_elevator_defaults PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(test_elevator_defaults PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(test_elevator_defaults PRIVATE nlohmann_json::nlohmann_json)
if(WIN32)
    target_compile_definitions(test_elevator_defaults PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
endif()




add_executable(test_commission_delivery src/tests/test_commission_delivery.cpp)
target_include_directories(test_commission_delivery PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_commission_delivery PRIVATE nlohmann_json::nlohmann_json aoc_emit_codecs aoc_items aoc_world_data)
add_test(NAME test_commission_delivery COMMAND test_commission_delivery)


# Exercise the starter station's exact production claim method with a memory
# inventory and recording I/O, so placement regressions fail at runtime.
set(_processing_claim_source "${CMAKE_CURRENT_SOURCE_DIR}/src/net/game_server/processing_jobs.cpp")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_processing_claim_source}")
file(READ "${_processing_claim_source}" _processing_claim_body)
set(_processing_claim_methods "")
foreach(_processing_claim_span IN ITEMS
    "size_t GameServer::send_made_batches(|std::string GameServer::made_places_text("
    "aoc::world::ProcessingQueue* GameServer::processing_queue(|void GameServer::store_processing_job("
    "void GameServer::claim_processing_job(|std::string GameServer::plot_processing_station_text(")
    string(REPLACE "|" ";" _processing_claim_markers "${_processing_claim_span}")
    list(GET _processing_claim_markers 0 _processing_claim_begin)
    list(GET _processing_claim_markers 1 _processing_claim_end)
    string(FIND "${_processing_claim_body}" "${_processing_claim_begin}" _processing_claim_first)
    string(FIND "${_processing_claim_body}" "${_processing_claim_end}" _processing_claim_last)
    if(_processing_claim_first LESS 0 OR _processing_claim_last LESS_EQUAL _processing_claim_first)
        message(FATAL_ERROR "Starter processing claim test method boundaries changed")
    endif()
    math(EXPR _processing_claim_length "${_processing_claim_last} - ${_processing_claim_first}")
    string(SUBSTRING "${_processing_claim_body}" ${_processing_claim_first} ${_processing_claim_length} _processing_claim_method)
    string(REPLACE "GameServer::" "" _processing_claim_method "${_processing_claim_method}")
    string(APPEND _processing_claim_methods "${_processing_claim_method}\n")
endforeach()
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/processing_claim_method.inc" "${_processing_claim_methods}")








add_executable(test_player_rotation_codec src/tests/test_player_rotation_codec.cpp)
target_link_libraries(test_player_rotation_codec PRIVATE aoc_emit_codecs)
target_include_directories(test_player_rotation_codec PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_player_rotation_codec COMMAND test_player_rotation_codec)



# Where a mount's health is wired into GameServer (docs/mounts.md, "Health"), read out of the source.
add_executable(test_mount_health_pins src/tests/test_mount_health_pins.cpp)
target_compile_features(test_mount_health_pins PRIVATE cxx_std_20)
target_compile_definitions(test_mount_health_pins PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
add_test(NAME test_mount_health_pins COMMAND test_mount_health_pins)




add_executable(test_schema_migrations src/tests/test_schema_migrations.cpp)
target_include_directories(test_schema_migrations PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_schema_migrations COMMAND test_schema_migrations)

# Config-overlay resolution (--config-overlay / AOC_CONFIG_OVERLAYS; util/runtime_paths.h). No database.
add_executable(test_config_overlay src/tests/test_config_overlay.cpp src/util/runtime_paths.cpp)
target_include_directories(test_config_overlay PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_config_overlay COMMAND test_config_overlay)

# Layered ItemsTuning merge (core + modules/content + modules/qol). No design data or database.
add_executable(test_items_tuning_layered src/tests/test_items_tuning_layered.cpp)
target_include_directories(test_items_tuning_layered PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_items_tuning_layered PRIVATE aoc_items)
add_test(NAME test_items_tuning_layered COMMAND test_items_tuning_layered)












add_executable(test_npc_landing_range_policy src/tests/test_npc_landing_range_policy.cpp)
target_include_directories(test_npc_landing_range_policy PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_npc_landing_range_policy PRIVATE aoc_abilities aoc_world_data aoc_util)
if(WIN32)
    target_compile_definitions(test_npc_landing_range_policy PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
endif()
add_test(NAME test_npc_landing_range_policy COMMAND test_npc_landing_range_policy)


add_executable(test_npc_chase_goal_resolver src/tests/test_npc_chase_goal_resolver.cpp)
target_include_directories(test_npc_chase_goal_resolver PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_npc_chase_goal_resolver PRIVATE aoc_abilities aoc_world_data aoc_util)
if(WIN32)
    target_compile_definitions(test_npc_chase_goal_resolver PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
endif()
add_test(NAME test_npc_chase_goal_resolver COMMAND test_npc_chase_goal_resolver)

add_executable(test_npc_swing_motion_policy src/tests/test_npc_swing_motion_policy.cpp)
target_include_directories(test_npc_swing_motion_policy PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_npc_swing_motion_policy PRIVATE aoc_abilities aoc_world_data aoc_util)
if(WIN32)
    target_compile_definitions(test_npc_swing_motion_policy PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
endif()
add_test(NAME test_npc_swing_motion_policy COMMAND test_npc_swing_motion_policy)

add_executable(test_npc_sight_policy src/tests/test_npc_sight_policy.cpp)
target_include_directories(test_npc_sight_policy PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_npc_sight_policy PRIVATE aoc_abilities aoc_world_data aoc_util)
if(WIN32)
    target_compile_definitions(test_npc_sight_policy PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
endif()
add_test(NAME test_npc_sight_policy COMMAND test_npc_sight_policy)

add_executable(test_npc_volume_scale_policy src/tests/test_npc_volume_scale_policy.cpp)
target_include_directories(test_npc_volume_scale_policy PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_npc_volume_scale_policy PRIVATE aoc_abilities aoc_util)
if(WIN32)
    target_compile_definitions(test_npc_volume_scale_policy PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
endif()
add_test(NAME test_npc_volume_scale_policy COMMAND test_npc_volume_scale_policy)



add_executable(test_creature_zone_lifecycle_policy src/tests/test_creature_zone_lifecycle_policy.cpp)
target_include_directories(test_creature_zone_lifecycle_policy PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_creature_zone_lifecycle_policy PRIVATE aoc_abilities aoc_util)
if(WIN32)
    target_compile_definitions(test_creature_zone_lifecycle_policy PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
endif()
add_test(NAME test_creature_zone_lifecycle_policy COMMAND test_creature_zone_lifecycle_policy)


add_executable(test_zone_expiry_gate src/tests/test_zone_expiry_gate.cpp)
target_include_directories(test_zone_expiry_gate PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_zone_expiry_gate PRIVATE aoc_abilities aoc_util)
if(WIN32)
    target_compile_definitions(test_zone_expiry_gate PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
endif()
add_test(NAME test_zone_expiry_gate COMMAND test_zone_expiry_gate)


add_executable(test_trigger_aim_parser src/tests/test_trigger_aim_parser.cpp)
target_include_directories(test_trigger_aim_parser PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_trigger_aim_parser PRIVATE aoc_emit_codecs)
if(WIN32)
    target_compile_definitions(test_trigger_aim_parser PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
endif()
add_test(NAME test_trigger_aim_parser COMMAND test_trigger_aim_parser)


# How fast a creature standing in a fight turns (world/npc_turn.h;
# docs/creature-ai.md, "Aggro gates: turning"): retail's AoC Rotate To, at
# most RotationSpeed x DeltaTime, the short way. Header-only.
add_executable(test_npc_turn src/tests/test_npc_turn.cpp)
target_include_directories(test_npc_turn PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_npc_turn COMMAND test_npc_turn)

# For how long it turns ("Turning: for how long"): the GameServer lines that hand
# a Rotate To's RotationDuration and the fight's turn clock to that rule, pinned at
# their call sites by reading the source (AOC_REPO_ROOT, as test_class_pass_pins
# does). No database. Registered through AOC_TEST_TARGETS above.
add_executable(test_npc_turn_pins src/tests/test_npc_turn_pins.cpp)
target_compile_definitions(test_npc_turn_pins PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")

# Rogue Acrobatic Strike (Status_OffBalance) rotation-lock regressions:
# NPC wire CrowdControlState.StatusFlags, NPC chase/stop rotation locks,
# and PvP player take_move_aim guard. No database. Registered through AOC_TEST_TARGETS above.
add_executable(test_offbalance_rotation_lock_pins src/tests/test_offbalance_rotation_lock_pins.cpp)
target_include_directories(test_offbalance_rotation_lock_pins PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(test_offbalance_rotation_lock_pins PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(test_offbalance_rotation_lock_pins PRIVATE nlohmann_json::nlohmann_json aoc_abilities aoc_emit_codecs aoc_world_data aoc_util)
if(WIN32)
    target_compile_definitions(test_offbalance_rotation_lock_pins PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
endif()

# How far from its target a lunge window stops (#1876, docs/creature-lunges.md, "A window's
# own stop"): the GameServer lines that carry a window's `stop_short_cm` to the walker and
# start no walker for a creature already within it, pinned at their call sites by reading
# the source (AOC_REPO_ROOT, as test_npc_turn_pins does). No database. Registered through
# AOC_TEST_TARGETS above.
add_executable(test_npc_lunge_stop_pins src/tests/test_npc_lunge_stop_pins.cpp)
target_compile_definitions(test_npc_lunge_stop_pins PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")

# Aelan Ruins Upper's zero-radius spawns notice players (docs/creature-ai.md, "Aelan Ruins
# Upper aggroes anyway"): the two GameServer lines that ask `notice.ignore_zero_override_regions`
# through world/npc_perception.h, pinned at their call sites by reading the source
# (AOC_REPO_ROOT, as test_class_pass_pins does). No database. Registered through
# AOC_TEST_TARGETS above.
add_executable(test_zero_override_region_pins src/tests/test_zero_override_region_pins.cpp)
target_compile_definitions(test_zero_override_region_pins PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")







add_executable(test_actor_movement_codec src/tests/test_actor_movement_codec.cpp)
target_link_libraries(test_actor_movement_codec PRIVATE aoc_emit_codecs)
target_include_directories(test_actor_movement_codec PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_actor_movement_codec COMMAND test_actor_movement_codec)

add_executable(test_npc_walk src/tests/test_npc_walk.cpp)
target_include_directories(test_npc_walk PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_npc_walk COMMAND test_npc_walk)



# The fight-back verdict and the gate the server and the fight-back audit
# share (world/npc_fight_back.h, in aoc_world_data): the order its gates are
# asked in, and, read from npc_attacks.inl, that the server asks that same gate.
add_executable(test_npc_fight_back src/tests/test_npc_fight_back.cpp)
target_include_directories(test_npc_fight_back PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_npc_fight_back PRIVATE aoc_world_data)
target_compile_definitions(test_npc_fight_back PRIVATE
    AOC_TEST_SOURCE_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
add_test(NAME test_npc_fight_back COMMAND test_npc_fight_back)

# What a fight asks of a creature on a tick (world/npc_fight_course.h): a
# synthetic fight through the hate map and the leash together, with the
# combat tick's own clock -- a hit from outside the aggro radius, two hated
# players and the target leaves, one who dies or leaves, and `!calm`
# (docs/creature-leash.md). Both .cpp files are plain SERVER_SOURCES files,
# compiled here directly the way test_npc_leash compiles world/npc_leash.cpp.
add_executable(test_npc_fight_course src/tests/test_npc_fight_course.cpp
    src/world/npc_fight_course.cpp src/world/npc_leash.cpp src/world/hate_reverse_index.cpp)
target_include_directories(test_npc_fight_course PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_npc_fight_course COMMAND test_npc_fight_course)

# A party peeling off one by one -- death, logout, out of range -- and the creature
# turning to the next hated player until nobody is left (test_npc_reset_triggers); the
# GameServer half of the reset, pinned at its call sites by reading the source
# (AOC_REPO_ROOT, as test_class_pass_pins does; test_npc_reset_pins). Neither needs a
# database. Registered through AOC_TEST_TARGETS above, not with its own add_test here.
add_executable(test_npc_reset_triggers src/tests/test_npc_reset_triggers.cpp
    src/world/npc_fight_course.cpp src/world/npc_leash.cpp src/world/hate_reverse_index.cpp)
target_include_directories(test_npc_reset_triggers PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_executable(test_npc_reset_pins src/tests/test_npc_reset_pins.cpp)
target_include_directories(test_npc_reset_pins PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(test_npc_reset_pins PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")


# This server's creature AI switches (world/creature_ai_tuning.h,
# config/creature-ai.json, docs/creature-ai.md): a missing file, the shipped
# one, a partial one and a malformed one. creature_ai_tuning.cpp is a plain
# SERVER_SOURCES file, compiled here directly the way test_npc_leash
# compiles world/npc_leash.cpp.
add_executable(test_creature_ai_tuning src/tests/test_creature_ai_tuning.cpp src/world/creature_ai_tuning.cpp)
target_include_directories(test_creature_ai_tuning PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_creature_ai_tuning PRIVATE nlohmann_json::nlohmann_json spdlog::spdlog)
target_compile_definitions(test_creature_ai_tuning PRIVATE
    AOC_TEST_CREATURE_AI_JSON="${CMAKE_CURRENT_SOURCE_DIR}/config/creature-ai.json")
if(WIN32)
    target_compile_definitions(test_creature_ai_tuning PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
endif()
add_test(NAME test_creature_ai_tuning COMMAND test_creature_ai_tuning)

# The player's grounded trail (world/ground_trail.h): appended every 50 cm,
# cut where the walked ground does not join, and the floor a player stands
# on now (docs/creature-ai.md). Header-only.
add_executable(test_ground_trail src/tests/test_ground_trail.cpp)
target_include_directories(test_ground_trail PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_ground_trail COMMAND test_ground_trail)

# What a creature can tell of a player's floor, and whether it may notice
# them (world/contender_ground.h): a rider is on a floor while the mount's
# own moves walk, so creatures notice riders as retail's do (Discord bug #16);
# a mount in flight is still passed over, and walkers are judged as before.
# Header-only; it also reads the server's three lines that feed and ask it
# (the receive path, ride_mount, contender_floor) from AOC_REPO_ROOT.
add_executable(test_contender_ground src/tests/test_contender_ground.cpp src/world/hate_reverse_index.cpp)
target_include_directories(test_contender_ground PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(test_contender_ground PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
if(WIN32)
    target_compile_definitions(test_contender_ground PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
endif()
add_test(NAME test_contender_ground COMMAND test_contender_ground)

# Reach and noticing with the floors counted, and an evaded player dropped
# and ignored (world/npc_aggro.h; docs/creature-ai.md). Header-only.
add_executable(test_npc_aggro_3d src/tests/test_npc_aggro_3d.cpp src/world/hate_reverse_index.cpp)
target_include_directories(test_npc_aggro_3d PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_npc_aggro_3d COMMAND test_npc_aggro_3d)


# A walk along several legs (world/npc_walk.h, `step_walk_path`): step_walk
# itself with one leg; corners carried within a step; only the last leg
# stops short. Header-only.
add_executable(test_npc_walk_path src/tests/test_npc_walk_path.cpp)
target_include_directories(test_npc_walk_path PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_npc_walk_path COMMAND test_npc_walk_path)

# The grounded chase (world/npc_ground_chase.h): a ledge, a ramp, a corner, a
# loop, a gryphon and Kraken's Belly's two floors, each walked with the
# server's own multi-leg walk and checked never to leave the walked floors.
# npc_ground_chase.cpp is a plain SERVER_SOURCES file, compiled here directly.
add_executable(test_npc_ground_chase src/tests/test_npc_ground_chase.cpp src/world/npc_ground_chase.cpp)
target_include_directories(test_npc_ground_chase PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_npc_ground_chase COMMAND test_npc_ground_chase)



# The load's spacing of population points (world::space_population, docs/monster-population.md "Spacing").
add_executable(test_population_spacing src/tests/test_population_spacing.cpp)
target_include_directories(test_population_spacing PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_population_spacing PRIVATE nlohmann_json::nlohmann_json aoc_abilities aoc_world_data aoc_emit_codecs aoc_util)


# A creature's own footsteps for the way back (world/npc_footsteps.h).
# Header-only.
add_executable(test_npc_footsteps src/tests/test_npc_footsteps.cpp)
target_include_directories(test_npc_footsteps PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_npc_footsteps COMMAND test_npc_footsteps)

# A walk detoured round a Tank Wall after it was planned (world/npc_walk_detour.h).
add_executable(test_npc_walk_detour src/tests/test_npc_walk_detour.cpp src/world/npc_walk_detour.cpp)
target_include_directories(test_npc_walk_detour PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(test_npc_walk_detour PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
add_test(NAME test_npc_walk_detour COMMAND test_npc_walk_detour)

# Which swing a creature throws next and how a throw is counted
# (abilities/npc_swing_cycle.h): the timer and plain cycles of a rotation
# built by hand, through the same three functions the combat tick calls.
add_executable(test_npc_swing_cycle src/tests/test_npc_swing_cycle.cpp src/world/hate_reverse_index.cpp)
target_include_directories(test_npc_swing_cycle PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_npc_swing_cycle PRIVATE nlohmann_json::nlohmann_json spdlog::spdlog aoc_abilities)
add_test(NAME test_npc_swing_cycle COMMAND test_npc_swing_cycle)


# What the creatures cost (docs/monster-ai-cost-results.md): the idle index in
# world/npc_combat.h against the walk over every creature, a fight's walk thinned
# (world/move_thin.h) and `!ai`'s switches (abilities/combat_settings.h). The
# world/*.cpp file is a plain SERVER_SOURCES file, compiled here directly the
# way test_npc_teleport compiles world/npc_teleport.cpp. Registered through
# AOC_TEST_TARGETS above.
add_executable(test_creature_cost src/tests/test_creature_cost.cpp src/world/move_thin.cpp)
target_include_directories(test_creature_cost PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_creature_cost PRIVATE nlohmann_json::nlohmann_json aoc_abilities aoc_emit_codecs aoc_world_data aoc_util)

add_executable(test_creature_grid src/tests/test_creature_grid.cpp)
target_include_directories(test_creature_grid PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_creature_grid PRIVATE nlohmann_json::nlohmann_json aoc_abilities aoc_emit_codecs aoc_world_data aoc_util)


add_executable(test_terrain_heights src/tests/test_terrain_heights.cpp)
target_link_libraries(test_terrain_heights PRIVATE aoc_world_data)
target_include_directories(test_terrain_heights PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_terrain_heights COMMAND test_terrain_heights)

# Structure collision and the ground it makes with the landscape (world/structure_collision.h,
# world/world_ground.h), on files the test writes itself.
add_executable(test_structure_collision src/tests/test_structure_collision.cpp)
target_link_libraries(test_structure_collision PRIVATE aoc_world_data Threads::Threads)
target_include_directories(test_structure_collision PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_structure_collision COMMAND test_structure_collision)


# A wander's leg judged on the ground the walker walks (world/ambient_ground_check.h): a wall, a ledge, a steep face refuse it.
add_executable(test_ambient_ground_check src/tests/test_ambient_ground_check.cpp)
target_link_libraries(test_ambient_ground_check PRIVATE aoc_world_data)
target_include_directories(test_ambient_ground_check PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)

# The heartbeat's character state step, every other heartbeat while the combat loop is behind (net/connection/upkeep_cadence.h).
add_executable(test_upkeep_cadence src/tests/test_upkeep_cadence.cpp)
target_include_directories(test_upkeep_cadence PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(test_upkeep_cadence PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")

# The MoveSpeedMult the wander's path check strides at is kept for the creature it was read for (world/move_speed_memo.h).
add_executable(test_move_speed_memo src/tests/test_move_speed_memo.cpp)
target_link_libraries(test_move_speed_memo PRIVATE aoc_world_data)
target_include_directories(test_move_speed_memo PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)

# The node towns' own heights file's reader (world/platform_heights.h) and its place in NodePlatforms.
add_executable(test_platform_heights src/tests/test_platform_heights.cpp)
target_link_libraries(test_platform_heights PRIVATE aoc_world_data)
target_include_directories(test_platform_heights PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_platform_heights COMMAND test_platform_heights)



add_executable(test_landscape_slope src/tests/test_landscape_slope.cpp)
target_link_libraries(test_landscape_slope PRIVATE aoc_world_data)
target_include_directories(test_landscape_slope PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_landscape_slope COMMAND test_landscape_slope)



# Where a summoned mount stands on that ground (world/creature_ground.h `mount_spawn_spot`).
add_executable(test_mount_spawn_spot src/tests/test_mount_spawn_spot.cpp)
target_link_libraries(test_mount_spawn_spot PRIVATE aoc_world_data)
target_include_directories(test_mount_spawn_spot PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(test_mount_spawn_spot PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
add_test(NAME test_mount_spawn_spot COMMAND test_mount_spawn_spot)


# Structure collision on real extracted samples, Kraken's Belly and the Aela ruins (fixtures/collision).
add_executable(test_structure_collision_samples src/tests/test_structure_collision_samples.cpp)
target_link_libraries(test_structure_collision_samples PRIVATE aoc_world_data)
target_include_directories(test_structure_collision_samples PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(test_structure_collision_samples PRIVATE
    AOC_TEST_COLLISION_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/fixtures/collision")
add_test(NAME test_structure_collision_samples COMMAND test_structure_collision_samples)








# The hits one notify fires beyond its HitKey (abilities/notify_hits.h): each
# AdditionalHitKeys key's own record, and which of them land on the enemy.
add_executable(test_pet_command_wire src/tests/test_pet_command_wire.cpp)
target_include_directories(test_pet_command_wire PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_pet_command_wire COMMAND test_pet_command_wire)




add_executable(test_pet_struck src/tests/test_pet_struck.cpp)
target_include_directories(test_pet_struck PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(test_pet_struck PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
add_test(NAME test_pet_struck COMMAND test_pet_struck)
# Summoner pass: a creature's blow on the pet draws a number for its owner (off-retail, cosmetic).
add_executable(test_pet_blow_numbers src/tests/test_pet_blow_numbers.cpp)
target_include_directories(test_pet_blow_numbers PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(test_pet_blow_numbers PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(test_pet_blow_numbers PRIVATE nlohmann_json::nlohmann_json aoc_abilities)
add_test(NAME test_pet_blow_numbers COMMAND test_pet_blow_numbers ${CMAKE_CURRENT_SOURCE_DIR})
add_executable(test_pet_resummon_bar src/tests/test_pet_resummon_bar.cpp)
target_include_directories(test_pet_resummon_bar PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(test_pet_resummon_bar PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
add_test(NAME test_pet_resummon_bar COMMAND test_pet_resummon_bar)


add_executable(test_npc_movement_codec src/tests/test_npc_movement_codec.cpp)
target_include_directories(test_npc_movement_codec PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_npc_movement_codec PRIVATE aoc_emit_codecs)
add_test(NAME test_npc_movement_codec COMMAND test_npc_movement_codec)

add_executable(test_npc_brain src/tests/test_npc_brain.cpp)
target_include_directories(test_npc_brain PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_npc_brain COMMAND test_npc_brain)
add_executable(test_pet_idle src/tests/test_pet_idle.cpp)
target_include_directories(test_pet_idle PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_pet_idle PRIVATE nlohmann_json::nlohmann_json)
add_test(NAME test_pet_idle COMMAND test_pet_idle)










# The [Ability] trace lines (net/ability_trace.h).
add_executable(test_ability_trace src/tests/test_ability_trace.cpp src/net/ability_trace.cpp
    src/abilities/timing_log.cpp)
target_include_directories(test_ability_trace PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_ability_trace COMMAND test_ability_trace)



# The party frame's pacing, against a recording sink (net/party_frame.h).
add_executable(test_party_frame src/tests/test_party_frame.cpp src/net/party_frame.cpp src/net/party_frame_tick_gate.cpp src/protocol/emit/group_update_codec.cpp)
target_include_directories(test_party_frame PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_party_frame PRIVATE nlohmann_json::nlohmann_json aoc_emit_codecs)
add_test(NAME test_party_frame COMMAND test_party_frame)

# FriendsNotice (features/friends/net/friends_notice.h): the friend RPCs' fields against the generated function table, and the per-connection rate limit.
# Header only. Registered through AOC_TEST_TARGETS above.
add_executable(test_friends src/tests/test_friends.cpp)
target_include_directories(test_friends PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_friends PRIVATE aoc_friends)
target_compile_definitions(test_friends PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")

add_executable(test_friends_notice src/tests/test_friends_notice.cpp)
target_include_directories(test_friends_notice PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)





# The record of what the sides of a trade are to become (items/staging_inventory_repository.h, step S4): loads come from the
# base, a save is only recorded, an owner is saved once. In memory, no database and no fixture.
# Registered through AOC_TEST_TARGETS above.
add_executable(test_staging_inventory_repository src/tests/test_staging_inventory_repository.cpp)
target_include_directories(test_staging_inventory_repository PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_staging_inventory_repository PRIVATE aoc_items)










# !where / !worldfeed / !face and the [World] line (net/world_view.h), against a recording sink.
add_executable(test_world_view src/tests/test_world_view.cpp src/net/world_view.cpp)
target_include_directories(test_world_view PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_world_view PRIVATE nlohmann_json::nlohmann_json)
target_compile_definitions(test_world_view PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
add_test(NAME test_world_view COMMAND test_world_view)
# !bot / !party (net/test_bots.h): Help/Harm, Party, cleanup, against a recording sink.
add_executable(test_test_bots src/tests/test_test_bots.cpp src/net/test_bots.cpp)
target_include_directories(test_test_bots PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_test_bots PRIVATE nlohmann_json::nlohmann_json aoc_abilities)
add_test(NAME test_test_bots COMMAND test_test_bots)
# !reset / !clear / !arena (net/test_stage.h) and the zone cut, against a recording sink; GameServer's sink is pinned
# in its source (AOC_REPO_ROOT, as test_class_pass_pins does).
add_executable(test_test_stage src/tests/test_test_stage.cpp src/net/test_stage.cpp)
target_include_directories(test_test_stage PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(test_test_stage PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(test_test_stage PRIVATE aoc_util nlohmann_json::nlohmann_json)
add_test(NAME test_test_stage COMMAND test_test_stage)
# !bot login|logout|list (net/test_player.h): the identity, spot precedence, the loadout file,
# against a recording sink; test_bots.cpp for canonical_class/bot_character_guid;
# client_state.h for has_socket (spdlog/Threads: what it pulls in, as in test_connection_teardown).
add_executable(test_test_player src/tests/test_test_player.cpp src/net/test_player.cpp src/net/test_bots.cpp)
target_include_directories(test_test_player PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(test_test_player PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(test_test_player PRIVATE nlohmann_json::nlohmann_json spdlog::spdlog Threads::Threads)
add_test(NAME test_test_player COMMAND test_test_player)
# The outbox of a test bot: what its client would have been sent (net/bot_outbox.h).
add_executable(test_bot_outbox src/tests/test_bot_outbox.cpp)
target_include_directories(test_bot_outbox PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_bot_outbox PRIVATE Threads::Threads)
add_test(NAME test_bot_outbox COMMAND test_bot_outbox)
# The rules every character must keep while a bot is logged in (net/bot_invariants.h).
add_executable(test_bot_invariants src/tests/test_bot_invariants.cpp)
target_include_directories(test_bot_invariants PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_bot_invariants PRIVATE Threads::Threads)
add_test(NAME test_bot_invariants COMMAND test_bot_invariants)
# A bot's fight, one pass at a time (net/bot_fight.h).
add_executable(test_bot_fight src/tests/test_bot_fight.cpp)
target_include_directories(test_bot_fight PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_bot_fight PRIVATE nlohmann_json::nlohmann_json Threads::Threads)
add_test(NAME test_bot_fight COMMAND test_bot_fight)
# Orders for player bots (net/bot_orders.h): parsing, the move and follow steps, the order book's events.
add_executable(test_bot_orders src/tests/test_bot_orders.cpp src/net/bot_orders.cpp src/net/bot_mind.cpp src/net/bot_poi.cpp)
target_include_directories(test_bot_orders PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_bot_orders PRIVATE aoc_util nlohmann_json::nlohmann_json Threads::Threads)
add_test(NAME test_bot_orders COMMAND test_bot_orders)
# The bots' role book (config/bot_roles.json) and real places (design generator's output, config/bot_poi.json)
# go beside a dev server, where BotOrders reads them when the data folder has none.
if(AOC_DEV_TOOLS)
    add_custom_target(aoc_bot_config ALL
        COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:aoc_server>/config"
        COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:aoc_server>/config")
    if(EXISTS "${AOC_GAME_DATA_DIR}/config/bot_roles.json")
        add_custom_command(TARGET aoc_server POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    "${AOC_GAME_DATA_DIR}/config/bot_roles.json"
                    "$<TARGET_FILE_DIR:aoc_server>/config/bot_roles.json")
    endif()
    if(EXISTS "${AOC_GAME_DATA_DIR}/config/bot_poi.json")
        add_custom_command(TARGET aoc_server POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    "${AOC_GAME_DATA_DIR}/config/bot_poi.json"
                    "$<TARGET_FILE_DIR:aoc_server>/config/bot_poi.json")
    endif()
    add_dependencies(aoc_server aoc_bot_config)
endif()
# [Event] lines and !events (net/event_log.h): the JSON shape, the kept window, the reply.
add_executable(test_event_log src/tests/test_event_log.cpp src/net/event_log.cpp)
target_include_directories(test_event_log PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_event_log PRIVATE nlohmann_json::nlohmann_json)
add_test(NAME test_event_log COMMAND test_event_log)
# The combat jsonl (net/combat_log.h): key order, cast_id following, effect apply/refresh/expire.
add_executable(test_combat_log src/tests/test_combat_log.cpp src/net/combat_log.cpp)
target_include_directories(test_combat_log PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_combat_log PRIVATE nlohmann_json::nlohmann_json)
add_test(NAME test_combat_log COMMAND test_combat_log)
# The events built from plain facts (net/combat_log_events.h): each line's fields, the finisher and missing marks.
add_executable(test_combat_log_events src/tests/test_combat_log_events.cpp src/net/combat_log_events.cpp src/net/combat_log.cpp)
target_include_directories(test_combat_log_events PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_combat_log_events PRIVATE nlohmann_json::nlohmann_json)
add_test(NAME test_combat_log_events COMMAND test_combat_log_events)















# Every case lives in main(), whose MSVC frame is 1 027 736 bytes (the __chkstk
# size in test_effect_engine.cpp.obj, 2026-10-21) of MSVC's 1 MB default
# stack: its first calls overflowed it (0xC00000FD). Linux gives it 8 MB.
# Weapon talents 6/10 (t_23a9435c): party auras (Unstoppable, Swordmaster's Swiftness, Bullseye) -- the
# Weapon_Proc_Aura 3500 cm octree sphere vs its 500 cm ValidDistance, native boundary, and authored payloads.
add_executable(test_weapon_talent_party_auras src/tests/test_weapon_talent_party_auras.cpp)
target_include_directories(test_weapon_talent_party_auras PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(test_weapon_talent_party_auras PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(test_weapon_talent_party_auras PRIVATE nlohmann_json::nlohmann_json spdlog::spdlog
    Threads::Threads aoc_abilities)


# #1210: a Nimble Dance tick takes one debuff stack off, or the crowd control holding its target.
add_executable(test_nimble_dance_dispel src/tests/test_nimble_dance_dispel.cpp src/net/world_state/world_state.cpp
    src/net/effect_engine.cpp src/abilities/timing_log.cpp)
target_include_directories(test_nimble_dance_dispel PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(test_nimble_dance_dispel PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(test_nimble_dance_dispel PRIVATE nlohmann_json::nlohmann_json spdlog::spdlog Threads::Threads aoc_abilities aoc_player_life aoc_world_data)













add_executable(test_cast_target_capsules src/tests/test_cast_target_capsules.cpp
    src/features/combat/net/cast_target_capsules.cpp)
target_include_directories(test_cast_target_capsules PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_cast_target_capsules PRIVATE aoc_emit_codecs)
add_test(NAME test_cast_target_capsules COMMAND test_cast_target_capsules)




add_executable(test_healing_critical src/tests/test_healing_critical.cpp)
target_link_libraries(test_healing_critical PRIVATE aoc_abilities)
add_test(NAME test_healing_critical COMMAND test_healing_critical)

add_executable(test_zone_actor_receipt src/tests/test_zone_actor_receipt.cpp)
target_link_libraries(test_zone_actor_receipt PRIVATE aoc_abilities)
add_test(NAME test_zone_actor_receipt COMMAND test_zone_actor_receipt)















add_executable(test_pet_actor_views src/tests/test_pet_actor_views.cpp
    src/features/combat/net/pet_actor_view.cpp)
target_include_directories(test_pet_actor_views PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_pet_actor_views PRIVATE aoc_emit_codecs)
add_test(NAME test_pet_actor_views COMMAND test_pet_actor_views ${CMAKE_CURRENT_SOURCE_DIR})

add_executable(test_ship_views src/tests/test_ship_views.cpp src/net/boats/ship_view.cpp src/net/boats/parked_ships.cpp)
target_include_directories(test_ship_views PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_ship_views PRIVATE aoc_emit_codecs aoc_boats)
add_test(NAME test_ship_views COMMAND test_ship_views ${CMAKE_CURRENT_SOURCE_DIR})

add_executable(test_rowboat_public_ride src/tests/test_rowboat_public_ride.cpp)
target_include_directories(test_rowboat_public_ride PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_rowboat_public_ride PRIVATE aoc_emit_codecs aoc_boats)
target_compile_definitions(test_rowboat_public_ride PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")

add_executable(test_target_geometry src/tests/test_target_geometry.cpp)
target_include_directories(test_target_geometry PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_target_geometry PRIVATE aoc_abilities)
add_test(NAME test_target_geometry COMMAND test_target_geometry)









add_executable(test_hit_confirmation_cohort src/tests/test_hit_confirmation_cohort.cpp)
target_include_directories(test_hit_confirmation_cohort PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_hit_confirmation_cohort PRIVATE aoc_abilities aoc_emit_codecs)
add_test(NAME test_hit_confirmation_cohort COMMAND test_hit_confirmation_cohort)

add_executable(test_hit_transaction src/tests/test_hit_transaction.cpp)
target_include_directories(test_hit_transaction PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_hit_transaction PRIVATE aoc_abilities aoc_emit_codecs)
add_test(NAME test_hit_transaction COMMAND test_hit_transaction)

# Native player death: value kernel, Character behavior, session-bound store
# and the actual batch phase coordinator. Store tests compile WorldState's
# production body, without linking the GameServer or EffectEngine.
add_executable(test_native_death_scopes src/tests/test_native_death_scopes.cpp)
target_include_directories(test_native_death_scopes PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_native_death_scopes PRIVATE aoc_abilities)

add_executable(test_character_native_death src/tests/test_character_native_death.cpp)
target_include_directories(test_character_native_death PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_character_native_death PRIVATE aoc_world_data)

foreach(_native_death_test test_native_death_store test_native_player_death_batch)
    add_executable(${_native_death_test} src/tests/${_native_death_test}.cpp src/net/world_state/world_state.cpp)
    target_include_directories(${_native_death_test} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(${_native_death_test} PRIVATE aoc_abilities aoc_world_data Threads::Threads)
endforeach()
target_sources(test_native_player_death_batch PRIVATE src/features/combat/net/native_player_death_batch.cpp)
target_link_libraries(test_native_player_death_batch PRIVATE nlohmann_json::nlohmann_json)








# Match test_effect_engine's 8 MB stack for the real-server fixture matrix.

foreach(_chat_ignore_test test_chat_ignore_codec test_chat_ignore test_chat_ignore_store)
    add_executable(${_chat_ignore_test} src/tests/${_chat_ignore_test}.cpp)
    target_link_libraries(${_chat_ignore_test} PRIVATE aoc_chat_ignore)
    add_test(NAME ${_chat_ignore_test} COMMAND ${_chat_ignore_test})
endforeach()
set_tests_properties(test_chat_ignore_store PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 120)


# Alone: these two sample Slam's real ~0.12 s notify window on the wall clock, and a loaded ctest -j stalls
# the process past it (#998: stalls of 0.16-0.44 s with nothing loading).





































# Buff-icon removal lives inside GameServer too. The pins are the wire: end
# then add on a refresh, and the same end to observers, including on death.
add_executable(test_buff_icon_removal src/tests/test_buff_icon_removal.cpp)
target_include_directories(test_buff_icon_removal PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(test_buff_icon_removal PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")

# Who sets HitCandidate::party (PartyService for players, TestBots for creatures) and the Bard-only gates, read from the
# source as test_class_pass_pins does. Registered through AOC_TEST_TARGETS above.
add_executable(test_party_hit_targets src/tests/test_party_hit_targets.cpp)
target_compile_definitions(test_party_hit_targets PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")

# Heal threat is dealt inside GameServer as well, at each place a heal lands on a player: pinned at the call sites.
add_executable(test_heal_threat_pins src/tests/test_heal_threat_pins.cpp)
target_compile_definitions(test_heal_threat_pins PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")

# Where a press keeps the lingering zones it stands up, with the notify that leaves each, and the cancel that takes back
# those whose notify it came before, before it settles (#86), pinned at the GameServer call sites; the rule itself is
# driven in test_cast_cancel.
add_executable(test_cast_cancel_pins src/tests/test_cast_cancel_pins.cpp)
target_compile_definitions(test_cast_cancel_pins PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")

# Esc, taking the reins of a wagon and a lock on the caster put a use receipt through one test, aoc::net::cancellable_use
# (driven in test_cast_cancel): pinned at the three GameServer call sites.

# A class resource (Divine Power, Momentum, Courage) that falls short refuses no press: pay_for_use pays what stands,
# since retail's EAbilityFailureType has no entry for one (docs/abilities.md "A class resource never refuses a press").
# The pools keep their refusal.
add_executable(test_class_resource_cost_pins src/tests/test_class_resource_cost_pins.cpp)
target_compile_definitions(test_class_resource_cost_pins PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")


# A ridden mount's grounded move is handed to the position writer as the rider's seat, so a logout in the saddle comes
# back where the ride was (docs/persistence.md "Positions"); the dismount and the boat's unseat share the seat height.
add_executable(test_ride_position_pins src/tests/test_ride_position_pins.cpp)
target_include_directories(test_ride_position_pins PRIVATE src)
target_compile_definitions(test_ride_position_pins PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")

# A crate mule's MuleStorageState is kept on its owner's mount for the players watching it (docs/trading.md 4.6): the
# summon seeds it and both senders record what they send, and no third sender forgets it. Registered through
# AOC_TEST_TARGETS above.
add_executable(test_mule_storage_pins src/tests/test_mule_storage_pins.cpp)
target_compile_definitions(test_mule_storage_pins PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")

# GameServer needs a database too: a respawned NPC keeps its sites only if move_population_sites moves every
# NPC site map, so the source is read (AOC_REPO_ROOT, as test_class_pass_pins does). Registered through AOC_TEST_TARGETS above.
add_executable(test_population_site_hand_over src/tests/test_population_site_hand_over.cpp)
target_compile_definitions(test_population_site_hand_over PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")

# The spawn's own NPCs stand once: while the bundled world population is up it stands them, and the NPC roster (config/npcs.json) is not stood on
# top (net/npc/npc_roster_rules.h, which aoc_population_channels holds). The rule is driven over its eight inputs; the NativeNpcs row's question
# (world_bootstrap_emitter.cpp) and GameServer's answer cannot be driven, so they are pinned by reading the source (AOC_REPO_ROOT, as
# test_class_pass_pins does). So is the GM's default archetype: its rule (the roster's first ambient entry, in the file's order) is driven, and
# GameServer's use of it is pinned. Registered through AOC_TEST_TARGETS above.
add_executable(test_npc_roster_rules src/tests/test_npc_roster_rules.cpp)
target_include_directories(test_npc_roster_rules PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(test_npc_roster_rules PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(test_npc_roster_rules PRIVATE aoc_population_channels)


# The ship, fishing and harbour writes of MR !142's correctness review are single transactions, and the server calls them that way: boats.inl, sport_fishing.inl and harbours.inl
# live inside GameServer, which needs a database to construct, so the call sites are pinned by reading the source. No database. Registered through AOC_TEST_TARGETS above.
add_executable(test_atomic_call_sites src/tests/test_atomic_call_sites.cpp)
target_include_directories(test_atomic_call_sites PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(test_atomic_call_sites PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")

# The six rarities' quality floors, written once (items/item_rarity.h) where the sport lane's lure link and the harbour commands both read them. Header only, no
# libraries. Registered through AOC_TEST_TARGETS above.
add_executable(test_item_rarity src/tests/test_item_rarity.cpp)
target_include_directories(test_item_rarity PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)

# The two call sites the live round of 2026-10-08 found missing (docs/sport-fishing.md 11): the counters join KnownAbilities with the sport cast, and a landed
# fish's corpse is its fisher's to take from wherever the client shows it. Both live inside GameServer, so the calls are pinned by reading the source; the
# reach rule itself is header only (world/corpse_reach.h). No libraries. Registered through AOC_TEST_TARGETS above.
add_executable(test_sport_fishing_call_sites src/tests/test_sport_fishing_call_sites.cpp)
target_compile_definitions(test_sport_fishing_call_sites PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
# Configurable extra sport fishing population areas (bounds, open-ocean and min-depth filtering). Zero-data standalone test.
add_executable(test_sport_fishing_extra_areas src/tests/test_sport_fishing_extra_areas.cpp)
target_include_directories(test_sport_fishing_extra_areas PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(test_sport_fishing_extra_areas PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(test_sport_fishing_extra_areas PRIVATE aoc_fishing aoc_emit_codecs nlohmann_json::nlohmann_json)
add_test(NAME test_sport_fishing_extra_areas COMMAND test_sport_fishing_extra_areas)
add_executable(test_corpse_reach src/tests/test_corpse_reach.cpp)
target_include_directories(test_corpse_reach PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)

# The login's second ability and weapon refresh: what GameServer does with `TeleportMoves::login_hold_over` is a call and a few lines, pinned by
# reading the source. Registered through AOC_TEST_TARGETS above.
add_executable(test_login_refresh_pins src/tests/test_login_refresh_pins.cpp)
target_compile_definitions(test_login_refresh_pins PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
# When the login's refresh and weapon nudge run, from the first send and from the end of the login hold (R3-2: the run
# after the hold comes at once). Header only (net/character/login_weapon_passes.h), no libraries. Registered through
# AOC_TEST_TARGETS above.
add_executable(test_login_weapon_passes src/tests/test_login_weapon_passes.cpp)
target_include_directories(test_login_weapon_passes PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
# A hit's ModifyCooldownsIds as far as GameServer has a part in it (R3-5): the relay, the running entry's InitialCooldown, the move, and the refill that
# empties a full pool's entry, pinned by reading the source. Registered through AOC_TEST_TARGETS above.
add_executable(test_cooldown_modify_pins src/tests/test_cooldown_modify_pins.cpp)
target_compile_definitions(test_cooldown_modify_pins PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
# A player's area and capped hits ask the player's own side, PvP tier included, before they strike.
# Pinned by reading the source. Registered through AOC_TEST_TARGETS above.
add_executable(test_player_harm_side_pins src/tests/test_player_harm_side_pins.cpp)
target_include_directories(test_player_harm_side_pins PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(test_player_harm_side_pins PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
# Every class's client hears the PvP force flag it toggled (replicate_character_state), not only a Cleric's: the call
# is not gated on the class. Pinned by reading the source. Registered through AOC_TEST_TARGETS above.
add_executable(test_pvp_force_echo_pins src/tests/test_pvp_force_echo_pins.cpp)
target_include_directories(test_pvp_force_echo_pins PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(test_pvp_force_echo_pins PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
# PvP opt-in protection (features/pvp/data/opt_in_protection.h, docs/pvp-flag.md "Opt-in protection"): retail's
# HasPVPOptInProtection order, the removal while a crate is on the back or a crate mule is out, our re-grant delay and
# zone rule; GameServer's half pinned by reading the source. Registered through AOC_TEST_TARGETS above.
add_executable(test_pvp_opt_in_protection src/tests/test_pvp_opt_in_protection.cpp)
target_include_directories(test_pvp_opt_in_protection PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(test_pvp_opt_in_protection PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
# A story quest's abandon as far as GameServer has a part in it: StoryQuestBook::abandoned_with's quests, all refused
# when one cannot be abandoned, each abandoned as one quest is. Pinned by reading the source. Registered through
# AOC_TEST_TARGETS above.
add_executable(test_story_abandon_pins src/tests/test_story_abandon_pins.cpp)
target_compile_definitions(test_story_abandon_pins PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
# GameServer's part in it, pinned by reading the source: story_node_shown visits a node before its early return and every
# place that shows one asks it; close_dialogue takes the visited list out, resets, and then runs the exits. Registered
# through AOC_TEST_TARGETS above.
add_executable(test_dialogue_exit_pins src/tests/test_dialogue_exit_pins.cpp)
target_compile_definitions(test_dialogue_exit_pins PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
# What GameServer does with the owner of a quest spawn, pinned at the call sites because it needs a database: an object's
# presence and use per character, one actor per owner opened to its owner alone, the notice and area-hit gates, the kill's
# credit and the logout drop (the rule itself is driven in test_quest_spawns and test_quest_spawn_actors).
add_executable(test_quest_spawn_pins src/tests/test_quest_spawn_pins.cpp)
target_compile_definitions(test_quest_spawn_pins PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
# A GM's creature-class spawn stands in the world for everyone (`spawn_for_gm`, `stand_placed_creature`), pinned at the call
# sites because GameServer needs a database: a `!spawn` template and a dummy through their class, the queue only for a bot's
# body or a server with no world population, the gates' population exemption, the !despawn, the corpse and the spawner leaving (the book's own part is
# driven in test_gm_spawn_book).
add_executable(test_gm_spawn_world_pins src/tests/test_gm_spawn_world_pins.cpp)
target_compile_definitions(test_gm_spawn_world_pins PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
# Tumok's totem tree: the companion stand, the seated_on attach, and the close-with-owner, pinned by reading the source,
# plus the AttachmentReplication bytes. Registered through AOC_TEST_TARGETS above.
add_executable(test_attached_character src/tests/test_attached_character.cpp)
target_include_directories(test_attached_character PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(test_attached_character PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(test_attached_character PRIVATE spdlog::spdlog aoc_mount_link aoc_emit_codecs)
# The same tree's component (net/npc/attached_character_service.h): stand, detach, deaths, offer, owner_watched, held_back,
# follow_gate and forget_sent, driven on a model of what GameServer gives its sink. Registered through AOC_TEST_TARGETS above.
add_executable(test_attached_character_service src/tests/test_attached_character_service.cpp)
target_include_directories(test_attached_character_service PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_attached_character_service PRIVATE spdlog::spdlog aoc_population_channels aoc_emit_codecs)
add_executable(test_client_restart_chseq src/tests/test_client_restart_chseq.cpp)
target_compile_definitions(test_client_restart_chseq PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")

# The capture logger (issue #31): opt-in, no per-line flush, complete after close().
# Registered through AOC_TEST_TARGETS above.
add_executable(test_proxy_logger src/tests/test_proxy_logger.cpp)
target_include_directories(test_proxy_logger PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_proxy_logger PRIVATE aoc_config ics_protos nlohmann_json::nlohmann_json spdlog::spdlog)


















add_executable(test_reliable_resend src/tests/test_reliable_resend.cpp)
target_include_directories(test_reliable_resend PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_reliable_resend PRIVATE aoc_connection)
add_test(NAME test_reliable_resend COMMAND test_reliable_resend)

# The outgoing-burst window (src/net/connection/world_traffic_window.h):
# the window arithmetic, standalone against the aoc_connection library --
# no ClientState, no GameServer (test_gatherable_actors' own new case covers
# the tick-level behaviour instead).
add_executable(test_world_traffic_window src/tests/test_world_traffic_window.cpp)
target_include_directories(test_world_traffic_window PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_world_traffic_window PRIVATE aoc_connection)
add_test(NAME test_world_traffic_window COMMAND test_world_traffic_window)

add_executable(test_bot_world_view src/tests/test_bot_world_view.cpp)
target_include_directories(test_bot_world_view PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(test_bot_world_view PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
add_test(NAME test_bot_world_view COMMAND test_bot_world_view)


add_executable(test_tick_batch_slab src/tests/test_tick_batch_slab.cpp)
target_include_directories(test_tick_batch_slab PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_tick_batch_slab PRIVATE aoc_connection aoc_abilities aoc_embersprings aoc_population_channels aoc_player_life aoc_emit_codecs aoc_world_data aoc_items aoc_replay_data aoc_net_guids aoc_gathering)
add_test(NAME test_tick_batch_slab COMMAND test_tick_batch_slab)

add_executable(test_stealth_state_probe
    src/tests/test_stealth_state_probe.cpp
    src/world/stealth_state_probe.cpp)
target_include_directories(test_stealth_state_probe PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_stealth_state_probe PRIVATE aoc_world_data aoc_abilities aoc_items nlohmann_json::nlohmann_json)
add_test(NAME test_stealth_state_probe COMMAND test_stealth_state_probe)

add_executable(test_population_channel_pool src/tests/test_population_channel_pool.cpp)
target_link_libraries(test_population_channel_pool PRIVATE aoc_population_channels)
target_include_directories(test_population_channel_pool PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(test_population_channel_pool PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(test_population_channel_pool PRIVATE aoc_connection)
add_test(NAME test_population_channel_pool COMMAND test_population_channel_pool)








add_executable(test_lingering_effect_codec src/tests/test_lingering_effect_codec.cpp)
target_link_libraries(test_lingering_effect_codec PRIVATE aoc_emit_codecs aoc_mount_link)
target_include_directories(test_lingering_effect_codec PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_lingering_effect_codec COMMAND test_lingering_effect_codec)


add_executable(test_game_clock src/tests/test_game_clock.cpp)
target_include_directories(test_game_clock PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)

# The time of day (world/world_time.h, docs/time-of-day.md): the client's game clock at 6x by day and 9x by
# night against retail's ClientSetTime pairs, the next time an hour comes round, the scalars a client holds.
add_executable(test_world_time src/tests/test_world_time.cpp)
target_include_directories(test_world_time PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_world_time PRIVATE nlohmann_json::nlohmann_json)
target_compile_definitions(test_world_time PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
add_test(NAME test_world_time COMMAND test_world_time)

# The world season (world/season.h, docs/seasons.md): GetSeason's quarter of the game year against retail's G values.
# Registered through AOC_TEST_TARGETS above, not with its own add_test here.
add_executable(test_world_season src/tests/test_world_season.cpp)
target_include_directories(test_world_season PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)




add_executable(test_world_clock_codec src/tests/test_world_clock_codec.cpp)
target_link_libraries(test_world_clock_codec PRIVATE aoc_emit_codecs)
target_include_directories(test_world_clock_codec PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_world_clock_codec COMMAND test_world_clock_codec)

# GameTimeScalar (28) and GameTimeNightAccelerationScalar (29) on the game state, bit for bit against retail's open.
add_executable(test_game_time_codec src/tests/test_game_time_codec.cpp)
target_link_libraries(test_game_time_codec PRIVATE aoc_emit_codecs)
target_include_directories(test_game_time_codec PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_game_time_codec COMMAND test_game_time_codec)

add_executable(test_cooldown_codec src/tests/test_cooldown_codec.cpp)
target_link_libraries(test_cooldown_codec PRIVATE aoc_emit_codecs)
target_include_directories(test_cooldown_codec PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_cooldown_codec COMMAND test_cooldown_codec)

add_executable(test_client_time_codec src/tests/test_client_time_codec.cpp)
target_link_libraries(test_client_time_codec PRIVATE aoc_emit_codecs)
target_include_directories(test_client_time_codec PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_client_time_codec COMMAND test_client_time_codec)

add_executable(test_animation_gate src/tests/test_animation_gate.cpp)
target_include_directories(test_animation_gate PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_animation_gate COMMAND test_animation_gate)

# The one queued-trigger slot a press refused by admit is parked in
# (abilities/parked_trigger.h), retried by GameServer's own combat tick.
add_executable(test_parked_trigger src/tests/test_parked_trigger.cpp)
target_include_directories(test_parked_trigger PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_parked_trigger PRIVATE aoc_abilities aoc_emit_codecs aoc_world_data)
add_test(NAME test_parked_trigger COMMAND test_parked_trigger)

# A press while another cast plays: queued behind it, then parked, never refused
# with a reason (retail has none); the running cast's clock is untouched.
add_executable(test_press_during_cast src/tests/test_press_during_cast.cpp)
target_include_directories(test_press_during_cast PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_press_during_cast PRIVATE aoc_abilities aoc_emit_codecs aoc_world_data)
add_test(NAME test_press_during_cast COMMAND test_press_during_cast)


# A connection's confirmed uses and projectile launches, which Ranger_Dash's
# activation requirement asks about (abilities/ability_history.h).
add_executable(test_ability_history src/tests/test_ability_history.cpp)
target_include_directories(test_ability_history PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_ability_history PRIVATE aoc_abilities)
add_test(NAME test_ability_history COMMAND test_ability_history)


# A cooldown pool's spend and its spent counter (abilities/charged_cooldown.h).
add_executable(test_charged_cooldown src/tests/test_charged_cooldown.cpp src/abilities/charged_cooldown.cpp)
target_include_directories(test_charged_cooldown PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_charged_cooldown COMMAND test_charged_cooldown)

# The `[Timing]` log lines' own text (abilities/timing_log.h).
add_executable(test_timing_log src/tests/test_timing_log.cpp src/abilities/timing_log.cpp)
target_include_directories(test_timing_log PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_timing_log COMMAND test_timing_log)


# Each landing carries the inputs it was priced with, however many equal
# numbers other abilities made before it lands (P222).
add_executable(test_landing_inputs src/tests/test_landing_inputs.cpp src/abilities/impact_landing.cpp)
target_include_directories(test_landing_inputs PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_landing_inputs PRIVATE nlohmann_json::nlohmann_json spdlog::spdlog aoc_abilities aoc_world_data)
add_test(NAME test_landing_inputs COMMAND test_landing_inputs)

# What one impact lands on one enemy (abilities/impact_landing.h): the key's
# own blow or a bare landing, a held ability's full charge, the extra keys.
add_executable(test_impact_landing src/tests/test_impact_landing.cpp src/abilities/impact_landing.cpp)
target_include_directories(test_impact_landing PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_impact_landing COMMAND test_impact_landing)









add_executable(test_transient_inventory src/tests/test_transient_inventory.cpp src/items/transient_inventory_repository.cpp)
target_include_directories(test_transient_inventory PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_transient_inventory PRIVATE aoc_items)
add_test(NAME test_transient_inventory COMMAND test_transient_inventory)

add_executable(test_active_target_codec src/tests/test_active_target_codec.cpp)
target_link_libraries(test_active_target_codec PRIVATE aoc_emit_codecs)
target_include_directories(test_active_target_codec PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_active_target_codec COMMAND test_active_target_codec)

add_executable(test_floating_text_codec src/tests/test_floating_text_codec.cpp)
target_link_libraries(test_floating_text_codec PRIVATE aoc_emit_codecs)
target_include_directories(test_floating_text_codec PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_floating_text_codec COMMAND test_floating_text_codec)





add_executable(test_gathering_montage src/tests/test_gathering_montage.cpp)
target_include_directories(test_gathering_montage PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_gathering_montage PRIVATE nlohmann_json::nlohmann_json aoc_items aoc_gathering)
add_test(NAME test_gathering_montage COMMAND test_gathering_montage)

# "Equip a Tool": when a gathering tool counts as put on (items/gathering_
# tools.h), and that the drag and the right-click both ask it.
add_executable(test_gathering_tools src/tests/test_gathering_tools.cpp)
target_include_directories(test_gathering_tools PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(test_gathering_tools PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(test_gathering_tools PRIVATE nlohmann_json::nlohmann_json aoc_items)
add_test(NAME test_gathering_tools COMMAND test_gathering_tools)

# The ground loot pile (src/world/loot_pile.h, docs/gathering-wire.md "Loot
# piles across all captures"): owner/slot/instance checks, top_rarity, take,
# empty. Pure logic, no design-data file needed -- a two-item inline catalog.
add_executable(test_loot_pile src/tests/test_loot_pile.cpp)
target_include_directories(test_loot_pile PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_loot_pile PRIVATE nlohmann_json::nlohmann_json aoc_items aoc_world_data)
add_test(NAME test_loot_pile COMMAND test_loot_pile)
add_executable(test_gathering_overflow src/tests/test_gathering_overflow.cpp)
target_include_directories(test_gathering_overflow PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_gathering_overflow PRIVATE nlohmann_json::nlohmann_json aoc_items aoc_gathering aoc_world_data)
add_test(NAME test_gathering_overflow COMMAND test_gathering_overflow)




add_executable(test_fishing_wire src/tests/test_fishing_wire.cpp src/net/server_cast.cpp)
target_include_directories(test_fishing_wire PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(test_fishing_wire PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(test_fishing_wire PRIVATE nlohmann_json::nlohmann_json aoc_abilities aoc_emit_codecs aoc_fishing)
add_test(NAME test_fishing_wire COMMAND test_fishing_wire)











# Audit ECON-02: a loot take or a new pile's save whose COMMIT answer was lost, against a storage stub that commits and then reports a failure -- a memory-only
# pile's take is never paid twice (PlayerPile::lost_take) and no pile row is left that memory does not know of (PlayerPile::save_new_pile). Registered through
# AOC_TEST_TARGETS above.
add_executable(test_loot_pile_lost_ack src/tests/test_loot_pile_lost_ack.cpp)
target_link_libraries(test_loot_pile_lost_ack PRIVATE aoc_player_pile)

# What a killed player's death does to their bags, at the places the server calls it (docs/player-death-ashes.md, stage H): settle_player_death asks for
# the ashes before the Corruption comes off, revive_player asks once more, the native batch road reaches both, and the relay writes the pile as the companion
# of the inventory save -- pinned by reading the source (AOC_REPO_ROOT, as test_class_pass_pins does; GameServer needs a database). Registered through AOC_TEST_TARGETS above.
add_executable(test_player_ashes_pins src/tests/test_player_ashes_pins.cpp)
target_include_directories(test_player_ashes_pins PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(test_player_ashes_pins PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")

# What a crate on the ground does to its row (#646, migration 190), at the places the server's source does it: the lay writes the row as the companion of the inventory save that takes the crate
# off the back, the pick-up takes it with the save that puts the crate on the back, the expiry deletes it after the one door out of memory, a mule's crates are memory only until step 7, Collect Cargo takes
# it in the wagon's transaction, and no other file adds a crate to the ground or lets one off it -- pinned by reading the source (AOC_REPO_ROOT, as test_player_ashes_pins does; GameServer needs a
# database). Registered through AOC_TEST_TARGETS above.
add_executable(test_crate_ground_pins src/tests/test_crate_ground_pins.cpp)
target_include_directories(test_crate_ground_pins PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(test_crate_ground_pins PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")


add_executable(test_foliage_regrowth_index src/tests/test_foliage_regrowth_index.cpp)
target_include_directories(test_foliage_regrowth_index PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_foliage_regrowth_index PRIVATE aoc_gathering)
add_test(NAME test_foliage_regrowth_index COMMAND test_foliage_regrowth_index)


# Shipped-data seeded diagnostic Add evidence, not retail/live coverage.
# Registered once through AOC_TEST_TARGETS; no database or worker thread.
add_executable(test_gathering_spawn_coverage src/tests/test_gathering_spawn_coverage.cpp
    src/world/city_node_catalog.cpp src/world/name_match.cpp)
target_include_directories(test_gathering_spawn_coverage PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(test_gathering_spawn_coverage PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(test_gathering_spawn_coverage PRIVATE aoc_gathering aoc_abilities aoc_embersprings
    aoc_population_channels aoc_player_life aoc_world_data aoc_emit_codecs aoc_items aoc_connection aoc_net_guids)


# The node level's way to the spawn worker (docs/gathering-wire.md "Node level and T2/T3 spawns"): GameServer's
# three call sites, pinned by reading the source, and what the shipped config/gathering-tuning.json turns on.
# Registered through AOC_TEST_TARGETS above.
add_executable(test_node_level_spawn_pins src/tests/test_node_level_spawn_pins.cpp)
target_include_directories(test_node_level_spawn_pins PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(test_node_level_spawn_pins PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(test_node_level_spawn_pins PRIVATE aoc_gathering)

# The GM resource-node controls (`!res`, net/gathering/resource_controls.h)
# against a recording sink: node ids, spawning on a spiral, the circle
# actions, the GM-hidden foliage spots, reset and the console's status list.
add_executable(test_resource_controls src/tests/test_resource_controls.cpp)
target_include_directories(test_resource_controls PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_resource_controls PRIVATE aoc_gathering aoc_items)
add_test(NAME test_resource_controls COMMAND test_resource_controls)


add_executable(test_gatherable_spawn_worker_db_error src/tests/test_gatherable_spawn_worker_db_error.cpp)
target_include_directories(test_gatherable_spawn_worker_db_error PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_gatherable_spawn_worker_db_error PRIVATE aoc_gathering aoc_abilities aoc_embersprings aoc_population_channels aoc_player_life aoc_world_data aoc_emit_codecs aoc_items aoc_connection aoc_net_guids)



# skill_repair_report lives in modules/management/CMakeLists.txt.



add_executable(test_alignment_codec src/tests/test_alignment_codec.cpp)
target_include_directories(test_alignment_codec PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_alignment_codec PRIVATE nlohmann_json::nlohmann_json aoc_emit_codecs)
add_test(NAME test_alignment_codec COMMAND test_alignment_codec)


add_executable(test_quiet_log_tags src/tests/test_quiet_log_tags.cpp)
target_include_directories(test_quiet_log_tags PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_quiet_log_tags PRIVATE spdlog::spdlog Threads::Threads)
add_executable(test_server_log src/tests/test_server_log.cpp)
target_include_directories(test_server_log PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_server_log PRIVATE spdlog::spdlog Threads::Threads)

add_executable(test_dev_settings src/tests/test_dev_settings.cpp)
target_include_directories(test_dev_settings PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_dev_settings PRIVATE spdlog::spdlog Threads::Threads aoc_config)
add_test(NAME test_dev_settings COMMAND test_dev_settings)


# The Python tools have their own checks; they were never run by the suite.
find_package(Python3 COMPONENTS Interpreter QUIET)
if(Python3_Interpreter_FOUND)
    foreach(_aoc_py test_cleric_exports test_hit_resurrections test_hit_critical test_targeting_sorting test_add_dropped_terms test_effect_dispellable
                    test_population_assets test_verify_population_cycle
                    test_population_panel_page test_design_records test_audit_craft_staffing
                    test_import_embersprings test_phase1_parser_packet_info
                    test_import_population_counts test_statetree_rotations
                    test_extract_gravehide_population test_import_goblin_population
                    test_mount_records test_mount_components test_mount_cosmetics test_mount_stats test_find_xrefs test_chat_commands_doc
                    test_tests_registered test_dev_tools_gate test_console_deploy test_game_bundle_install test_navmesh_build test_class_registration test_ci_progress
                    test_crowd_control_records test_montage_lunges test_ability_audit test_add_refused_hits
                    test_standing_heights test_population_placement test_population_platform_ground_table
                    test_population_cave_ground_table
                    test_add_finisher_reaction_once test_add_hit_progress_modifiers
                    test_add_hit_modify_cooldowns test_postgres_backup
                    test_class_kit_map test_explain_ability test_capture_index test_bard_oracle
                    test_ability_aim test_ability_los test_bard_passives test_group_update test_pcap_actor_opens
                    test_other_player_layout test_ability_branches test_tank_lingering_controls test_tank_parity_exports
                    test_effect_reaction_terms test_tank_effect_context test_relationship_immunity
                    test_pcap_actor_updates test_rebuild_effect_records test_sync_effect_records_cachedb
                    test_generated_headers_declared test_site_content test_re_creature_ai_records test_re_spawn_contracts
                    test_population_placements test_re_population_gates test_population_name_layers test_cachedb_curve_tangents
                    test_trading_tracer_portable test_caravan_fixtures
                    test_runes_to_tier_floor test_aoc_launcher test_check_loot_rarity
                    test_client_manifest test_destiny_reward_tables test_release_health
                    test_node_commissions_cachedb test_node_board_lists test_mayoral_commissions_cachedb test_crafting_reward_export
                    test_recipe_distributions
                    test_audit_equippable_stats test_patch_parity_spawns test_cdb_struct test_cachedb_splice test_cachedb_patch test_pvp_tier_nameplates
                    test_make_node_layout_population
                    test_node_platforms test_generate_node_yield_report test_town_camps_population
                    test_export_node_relics test_road_presets test_mayor_elections_design test_new_aela_spawns test_population_ambient
                    test_census_world_population test_town_npc_preservation test_starter_npc_levels test_check_event_ground
                    test_make_world_events test_audit_town_quest_npcs)
        add_test(NAME ${_aoc_py}
                 COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/${_aoc_py}.py)
    endforeach()
    # design/boats.json is what design generator writes, and the
    # boats fixtures still rebuild from their values (docs/boats.md).
    add_test(NAME test_make_boats
             COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/re/boats/test_make_boats.py)
    # The NPC classes the captures open (docs/npc-capture-inventory.md); runs
    # on fixtures/reference trace and made-up captures only.
    add_test(NAME test_npc_capture_inventory
             COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/re/test_npc_capture_inventory.py)
    add_test(NAME test_blueprint_bytecode
             COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/re/test_blueprint_bytecode.py)
    add_test(NAME test_no_hardwired_design_data
             COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/test_no_hardwired_design_data.py)
endif()

# Standalone regression checks for bunch reassembler.
add_executable(test_bunch_reassembler src/tests/test_bunch_reassembler.cpp src/protocol/wire/bunch_reassembler.cpp src/protocol/wire/packet_parser.cpp)
target_link_libraries(test_bunch_reassembler PRIVATE aoc_emit_codecs aoc_connection)
target_include_directories(test_bunch_reassembler PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_bunch_reassembler COMMAND test_bunch_reassembler)

# Standalone regression checks for stack size rule.
add_executable(test_stack_size_rule src/tests/test_stack_size_rule.cpp)
target_link_libraries(test_stack_size_rule PRIVATE aoc_items nlohmann_json::nlohmann_json)
target_include_directories(test_stack_size_rule PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(test_stack_size_rule PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
add_test(NAME test_stack_size_rule COMMAND test_stack_size_rule)

# Standalone regression checks for stat float array codec.
add_executable(test_stat_float_array_codec src/tests/test_stat_float_array_codec.cpp)
target_link_libraries(test_stat_float_array_codec PRIVATE aoc_emit_codecs)
target_include_directories(test_stat_float_array_codec PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_stat_float_array_codec COMMAND test_stat_float_array_codec)

# Standalone regression checks for held items replication codec.
add_executable(test_held_items_replication_codec src/tests/test_held_items_replication_codec.cpp)
target_link_libraries(test_held_items_replication_codec PRIVATE aoc_emit_codecs)
target_include_directories(test_held_items_replication_codec PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_held_items_replication_codec COMMAND test_held_items_replication_codec)

# Standalone regression checks for bunch buffer.
add_executable(test_bunch_buffer src/tests/test_bunch_buffer.cpp)
target_link_libraries(test_bunch_buffer PRIVATE aoc_emit_codecs)
target_include_directories(test_bunch_buffer PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_bunch_buffer COMMAND test_bunch_buffer)

# Standalone regression checks for component block.
add_executable(test_component_block src/tests/test_component_block.cpp)
target_link_libraries(test_component_block PRIVATE aoc_emit_codecs)
target_include_directories(test_component_block PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_component_block COMMAND test_component_block)

# Standalone regression checks for netguid allocator.
add_executable(test_netguid_allocator src/tests/test_netguid_allocator.cpp)
target_link_libraries(test_netguid_allocator PRIVATE aoc_net_guids)
target_include_directories(test_netguid_allocator PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_netguid_allocator COMMAND test_netguid_allocator)

# Standalone regression checks for move speed mult.
add_executable(test_move_speed_mult src/tests/test_move_speed_mult.cpp)
target_link_libraries(test_move_speed_mult PRIVATE aoc_world_data aoc_abilities)
target_include_directories(test_move_speed_mult PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_move_speed_mult COMMAND test_move_speed_mult)

# Standalone regression checks for inventory session.
add_executable(test_inventory_session src/tests/test_inventory_session.cpp)
target_link_libraries(test_inventory_session PRIVATE aoc_items)
target_include_directories(test_inventory_session PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_inventory_session COMMAND test_inventory_session)

# The item ledger's derivation (src/items/inventory_ledger.h): the movements between two inventories and the refusal
# of one instance in two slots. No database.
add_executable(test_inventory_ledger src/tests/test_inventory_ledger.cpp)
target_link_libraries(test_inventory_ledger PRIVATE aoc_items)
target_include_directories(test_inventory_ledger PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_inventory_ledger COMMAND test_inventory_ledger)


# Standalone regression checks for bunch generator.
add_executable(test_bunch_generator src/tests/test_bunch_generator.cpp)
target_link_libraries(test_bunch_generator PRIVATE aoc_emit_codecs)
target_include_directories(test_bunch_generator PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_bunch_generator COMMAND test_bunch_generator)

add_executable(test_generator_config src/tests/test_generator_config.cpp)
target_link_libraries(test_generator_config PRIVATE aoc_generators)

# Standalone regression checks for mount channels, and the summon ring's pick
# asked of the real resend record (aoc_connection's ReliableResend).
add_executable(test_mount_channels src/tests/test_mount_channels.cpp)
target_link_libraries(test_mount_channels PRIVATE aoc_population_channels aoc_connection)
target_include_directories(test_mount_channels PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_mount_channels COMMAND test_mount_channels)

# A mount's Dash as retail answers it (net/npc/mount_sprint.h): the Cooldowns
# keys and items, the 30 s window, retail's Drake and Terror Bird blocks bit for
# bit, and -- read out of the source -- that the server sends what it returns.
add_executable(test_mount_sprint src/tests/test_mount_sprint.cpp)
target_link_libraries(test_mount_sprint PRIVATE aoc_emit_codecs aoc_mount_link)
target_include_directories(test_mount_sprint PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(test_mount_sprint PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
add_test(NAME test_mount_sprint COMMAND test_mount_sprint)

# Standalone regression checks for schema value.
add_executable(test_schema_value src/tests/test_schema_value.cpp)
target_link_libraries(test_schema_value PRIVATE aoc_emit_codecs)
target_include_directories(test_schema_value PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_schema_value COMMAND test_schema_value)

# An item's quality (so its rarity) survives equip, unequip, swap, replace and a relog (patch parity: "items became Rare after unequipping").
add_executable(test_equip_quality_roundtrip src/tests/test_equip_quality_roundtrip.cpp)
target_link_libraries(test_equip_quality_roundtrip PRIVATE aoc_emit_codecs)
target_include_directories(test_equip_quality_roundtrip PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_equip_quality_roundtrip COMMAND test_equip_quality_roundtrip)

# Standalone regression checks for package map exporter.
add_executable(test_package_map_exporter src/tests/test_package_map_exporter.cpp)
target_link_libraries(test_package_map_exporter PRIVATE aoc_emit_codecs)
target_include_directories(test_package_map_exporter PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_package_map_exporter COMMAND test_package_map_exporter)

# Standalone regression checks for actor schema.
add_executable(test_actor_schema src/tests/test_actor_schema.cpp src/protocol/schema/actor_schema.cpp)
target_include_directories(test_actor_schema PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_actor_schema COMMAND test_actor_schema)

# Standalone regression checks for monster definition.
add_executable(test_monster_definition src/tests/test_monster_definition.cpp)
target_include_directories(test_monster_definition PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_monster_definition COMMAND test_monster_definition)

# Standalone regression checks for character profile.
add_executable(test_character_profile src/tests/test_character_profile.cpp)
target_link_libraries(test_character_profile PRIVATE aoc_net_guids)
target_include_directories(test_character_profile PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_character_profile COMMAND test_character_profile)

# Standalone regression checks for damage mod coefficient.
add_executable(test_damage_mod_coefficient src/tests/test_damage_mod_coefficient.cpp)
target_link_libraries(test_damage_mod_coefficient PRIVATE aoc_abilities)
target_include_directories(test_damage_mod_coefficient PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_damage_mod_coefficient COMMAND test_damage_mod_coefficient)

# Standalone regression checks for starting equipment json.
add_executable(test_starting_equipment_json src/tests/test_starting_equipment_json.cpp)
target_link_libraries(test_starting_equipment_json PRIVATE aoc_items)
target_include_directories(test_starting_equipment_json PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_starting_equipment_json COMMAND test_starting_equipment_json)

# Standalone regression checks for rpc block bounds.
add_executable(test_rpc_block_bounds src/tests/test_rpc_block_bounds.cpp)
target_link_libraries(test_rpc_block_bounds PRIVATE aoc_emit_codecs)
target_include_directories(test_rpc_block_bounds PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_rpc_block_bounds COMMAND test_rpc_block_bounds)

# Standalone regression checks for skill replication codec.
add_executable(test_skill_replication_codec src/tests/test_skill_replication_codec.cpp)
target_link_libraries(test_skill_replication_codec PRIVATE aoc_emit_codecs)
target_include_directories(test_skill_replication_codec PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_skill_replication_codec COMMAND test_skill_replication_codec)


# Standalone regression checks for appearance rules.
add_executable(test_appearance_rules src/tests/test_appearance_rules.cpp)
target_link_libraries(test_appearance_rules PRIVATE aoc_items)
target_include_directories(test_appearance_rules PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_appearance_rules COMMAND test_appearance_rules)

# Standalone regression checks for population channels.
add_executable(test_population_channels src/tests/test_population_channels.cpp)
target_link_libraries(test_population_channels PRIVATE aoc_population_channels aoc_connection aoc_emit_codecs)
target_include_directories(test_population_channels PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_population_channels COMMAND test_population_channels)


# Standalone regression checks for npc appearance codec.
add_executable(test_npc_appearance_codec src/tests/test_npc_appearance_codec.cpp)
target_link_libraries(test_npc_appearance_codec PRIVATE aoc_emit_codecs)
target_include_directories(test_npc_appearance_codec PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_npc_appearance_codec COMMAND test_npc_appearance_codec)

# Standalone regression checks for character equipment sync.
add_executable(test_character_equipment_sync src/tests/test_character_equipment_sync.cpp src/net/world_state/world_state.cpp)
target_link_libraries(test_character_equipment_sync PRIVATE aoc_character_persistence aoc_items aoc_emit_codecs aoc_world_data aoc_abilities)
target_include_directories(test_character_equipment_sync PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_character_equipment_sync COMMAND test_character_equipment_sync)



# Standalone regression checks for character effect world.
add_executable(test_character_effect_world src/tests/test_character_effect_world.cpp)
target_link_libraries(test_character_effect_world PRIVATE aoc_player_life aoc_world_data)
target_include_directories(test_character_effect_world PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_character_effect_world COMMAND test_character_effect_world)

# Standalone regression checks for sc packet prefix.
add_executable(test_sc_packet_prefix src/tests/test_sc_packet_prefix.cpp)
target_link_libraries(test_sc_packet_prefix PRIVATE aoc_connection aoc_emit_codecs aoc_population_channels)
target_include_directories(test_sc_packet_prefix PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_sc_packet_prefix COMMAND test_sc_packet_prefix)

# Standalone regression checks for replay property patcher.
add_executable(test_replay_property_patcher src/tests/test_replay_property_patcher.cpp src/protocol/tools/replay_property_patcher.cpp)
target_link_libraries(test_replay_property_patcher PRIVATE aoc_emit_codecs)
target_include_directories(test_replay_property_patcher PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_replay_property_patcher COMMAND test_replay_property_patcher)

# Standalone regression checks for intrepid netguid.
add_executable(test_intrepid_netguid src/tests/test_intrepid_netguid.cpp)
target_link_libraries(test_intrepid_netguid PRIVATE aoc_emit_codecs)
target_include_directories(test_intrepid_netguid PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_intrepid_netguid COMMAND test_intrepid_netguid)

# Standalone regression checks for ability component codec.
add_executable(test_ability_component_codec src/tests/test_ability_component_codec.cpp)
target_link_libraries(test_ability_component_codec PRIVATE aoc_emit_codecs)
target_include_directories(test_ability_component_codec PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_ability_component_codec COMMAND test_ability_component_codec)

# Standalone regression checks for owner info codec.
add_executable(test_owner_info_codec src/tests/test_owner_info_codec.cpp)
target_link_libraries(test_owner_info_codec PRIVATE aoc_emit_codecs)
target_include_directories(test_owner_info_codec PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_owner_info_codec COMMAND test_owner_info_codec)

# Standalone regression checks for character info codec.
add_executable(test_character_info_codec src/tests/test_character_info_codec.cpp)
target_link_libraries(test_character_info_codec PRIVATE aoc_emit_codecs)
target_include_directories(test_character_info_codec PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_character_info_codec COMMAND test_character_info_codec)

# test_character_select_equipment: the gear and Show/Hide Helmet and Cape choice Character Select is told (SDK-built fixture,
# docs/character-select-equipment.md). Header-only use of the lobby service; no database. Registered through AOC_TEST_TARGETS above.
add_executable(test_character_select_equipment src/tests/test_character_select_equipment.cpp)
target_include_directories(test_character_select_equipment PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_character_select_equipment PRIVATE ics_protos spdlog::spdlog nlohmann_json::nlohmann_json
                                                       gRPC::grpc++ protobuf::libprotobuf PostgreSQL::PostgreSQL
        aoc_accounts aoc_abilities aoc_config aoc_world_data aoc_postgres_connection aoc_util aoc_xclient_shop aoc_connection aoc_character_persistence aoc_emit_codecs aoc_items)

# Standalone regression checks for packet reader.
add_executable(test_packet_reader src/tests/test_packet_reader.cpp)
target_link_libraries(test_packet_reader PRIVATE aoc_emit_codecs)
target_include_directories(test_packet_reader PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_packet_reader COMMAND test_packet_reader)

add_executable(test_packet_reader_serialize_int_overflow src/tests/test_packet_reader_serialize_int_overflow.cpp)
target_link_libraries(test_packet_reader_serialize_int_overflow PRIVATE aoc_emit_codecs)
target_include_directories(test_packet_reader_serialize_int_overflow PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)

# Standalone regression checks for bunch writer.
add_executable(test_bunch_writer src/tests/test_bunch_writer.cpp)
target_link_libraries(test_bunch_writer PRIVATE aoc_emit_codecs)
target_include_directories(test_bunch_writer PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_bunch_writer COMMAND test_bunch_writer)

# Standalone regression checks for reliable actor fragments.
add_executable(test_reliable_actor_fragments src/tests/test_reliable_actor_fragments.cpp)
target_link_libraries(test_reliable_actor_fragments PRIVATE aoc_emit_codecs)
target_include_directories(test_reliable_actor_fragments PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_reliable_actor_fragments COMMAND test_reliable_actor_fragments)

# Standalone regression checks for character customization source.
add_executable(test_character_customization_source src/tests/test_character_customization_source.cpp)
target_link_libraries(test_character_customization_source PRIVATE aoc_character_persistence)
target_include_directories(test_character_customization_source PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_character_customization_source COMMAND test_character_customization_source)

# Standalone regression checks for chat message codec edges.
add_executable(test_chat_message_codec_edges src/tests/test_chat_message_codec_edges.cpp)
target_link_libraries(test_chat_message_codec_edges PRIVATE aoc_emit_codecs)
target_include_directories(test_chat_message_codec_edges PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_chat_message_codec_edges COMMAND test_chat_message_codec_edges)

# Standalone regression checks for home attunement codec edges.
add_executable(test_home_attunement_codec_edges src/tests/test_home_attunement_codec_edges.cpp)
target_link_libraries(test_home_attunement_codec_edges PRIVATE aoc_emit_codecs)
target_include_directories(test_home_attunement_codec_edges PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_home_attunement_codec_edges COMMAND test_home_attunement_codec_edges)

# Standalone regression checks for floating text codec edges.
add_executable(test_floating_text_codec_edges src/tests/test_floating_text_codec_edges.cpp)
target_link_libraries(test_floating_text_codec_edges PRIVATE aoc_emit_codecs)
target_include_directories(test_floating_text_codec_edges PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_floating_text_codec_edges COMMAND test_floating_text_codec_edges)

# Standalone regression checks for rpc parameters edges.
add_executable(test_rpc_parameters_edges src/tests/test_rpc_parameters_edges.cpp)
target_link_libraries(test_rpc_parameters_edges PRIVATE aoc_emit_codecs)
target_include_directories(test_rpc_parameters_edges PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_rpc_parameters_edges COMMAND test_rpc_parameters_edges)


# Standalone regression checks for animation gate edges.
add_executable(test_animation_gate_edges src/tests/test_animation_gate_edges.cpp)
target_include_directories(test_animation_gate_edges PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_animation_gate_edges COMMAND test_animation_gate_edges)

# Standalone regression checks for lingering effect codec edges.
add_executable(test_lingering_effect_codec_edges src/tests/test_lingering_effect_codec_edges.cpp)
target_link_libraries(test_lingering_effect_codec_edges PRIVATE aoc_emit_codecs aoc_mount_link)
target_include_directories(test_lingering_effect_codec_edges PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_lingering_effect_codec_edges COMMAND test_lingering_effect_codec_edges)

# Standalone regression checks for ability trigger codec edges.
add_executable(test_ability_trigger_codec_edges src/tests/test_ability_trigger_codec_edges.cpp)
target_link_libraries(test_ability_trigger_codec_edges PRIVATE aoc_emit_codecs)
target_include_directories(test_ability_trigger_codec_edges PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_ability_trigger_codec_edges COMMAND test_ability_trigger_codec_edges)

# Standalone regression checks for packed character move edges.
add_executable(test_packed_character_move_edges src/tests/test_packed_character_move_edges.cpp)
target_include_directories(test_packed_character_move_edges PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_packed_character_move_edges COMMAND test_packed_character_move_edges)

# Standalone regression checks for actor movement codec edges.
add_executable(test_actor_movement_codec_edges src/tests/test_actor_movement_codec_edges.cpp)
target_link_libraries(test_actor_movement_codec_edges PRIVATE aoc_emit_codecs)
target_include_directories(test_actor_movement_codec_edges PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_actor_movement_codec_edges COMMAND test_actor_movement_codec_edges)

# Standalone regression checks for actionbar codec edges.
add_executable(test_actionbar_codec_edges src/tests/test_actionbar_codec_edges.cpp)
target_link_libraries(test_actionbar_codec_edges PRIVATE aoc_emit_codecs)
target_include_directories(test_actionbar_codec_edges PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_actionbar_codec_edges COMMAND test_actionbar_codec_edges)

# Standalone regression checks for content block walk edges.
add_executable(test_content_block_walk_edges src/tests/test_content_block_walk_edges.cpp)
target_link_libraries(test_content_block_walk_edges PRIVATE aoc_connection aoc_emit_codecs)
target_include_directories(test_content_block_walk_edges PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_content_block_walk_edges COMMAND test_content_block_walk_edges)

# Standalone regression checks for active ability codec edges.
add_executable(test_active_ability_codec_edges src/tests/test_active_ability_codec_edges.cpp)
target_link_libraries(test_active_ability_codec_edges PRIVATE aoc_emit_codecs)
target_include_directories(test_active_ability_codec_edges PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_active_ability_codec_edges COMMAND test_active_ability_codec_edges)

# Standalone regression checks for held drain edges.
add_executable(test_held_drain_edges src/tests/test_held_drain_edges.cpp)
target_link_libraries(test_held_drain_edges PRIVATE aoc_abilities)
target_include_directories(test_held_drain_edges PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_held_drain_edges COMMAND test_held_drain_edges)

# Standalone regression checks for cooldown codec edges.
add_executable(test_cooldown_codec_edges src/tests/test_cooldown_codec_edges.cpp)
target_link_libraries(test_cooldown_codec_edges PRIVATE aoc_emit_codecs)
target_include_directories(test_cooldown_codec_edges PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_cooldown_codec_edges COMMAND test_cooldown_codec_edges)

# Standalone regression checks for packet parser edges.
add_executable(test_packet_parser_edges src/tests/test_packet_parser_edges.cpp src/protocol/wire/packet_parser.cpp)
target_link_libraries(test_packet_parser_edges PRIVATE aoc_emit_codecs aoc_connection)
target_include_directories(test_packet_parser_edges PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_packet_parser_edges COMMAND test_packet_parser_edges)

# Standalone regression checks for impact landing edges.
add_executable(test_impact_landing_edges src/tests/test_impact_landing_edges.cpp src/abilities/impact_landing.cpp)
target_include_directories(test_impact_landing_edges PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_impact_landing_edges COMMAND test_impact_landing_edges)

# Standalone regression checks for level visibility edges.
add_executable(test_level_visibility_edges src/tests/test_level_visibility_edges.cpp)
target_link_libraries(test_level_visibility_edges PRIVATE aoc_emit_codecs)
target_include_directories(test_level_visibility_edges PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_level_visibility_edges COMMAND test_level_visibility_edges)

# Standalone regression checks for recursion caps edges.
add_executable(test_recursion_caps_edges src/tests/test_recursion_caps_edges.cpp src/abilities/recursion_caps.cpp)
target_include_directories(test_recursion_caps_edges PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_recursion_caps_edges COMMAND test_recursion_caps_edges)

# Standalone regression checks for skill purchase codec edges.
add_executable(test_skill_purchase_codec_edges src/tests/test_skill_purchase_codec_edges.cpp)
target_link_libraries(test_skill_purchase_codec_edges PRIVATE aoc_emit_codecs)
target_include_directories(test_skill_purchase_codec_edges PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_skill_purchase_codec_edges COMMAND test_skill_purchase_codec_edges)

# Standalone regression checks for character replication codec edges.
add_executable(test_character_replication_codec_edges src/tests/test_character_replication_codec_edges.cpp)
target_link_libraries(test_character_replication_codec_edges PRIVATE aoc_emit_codecs aoc_world_data)
target_include_directories(test_character_replication_codec_edges PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_character_replication_codec_edges COMMAND test_character_replication_codec_edges)

# Standalone regression checks for experience replication codec edges.
add_executable(test_experience_replication_codec_edges src/tests/test_experience_replication_codec_edges.cpp)
target_link_libraries(test_experience_replication_codec_edges PRIVATE aoc_emit_codecs)
target_include_directories(test_experience_replication_codec_edges PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_experience_replication_codec_edges COMMAND test_experience_replication_codec_edges)


# Standalone regression checks for gm give item codec edges.
add_executable(test_gm_give_item_codec_edges src/tests/test_gm_give_item_codec_edges.cpp)
target_link_libraries(test_gm_give_item_codec_edges PRIVATE aoc_emit_codecs)
target_include_directories(test_gm_give_item_codec_edges PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_gm_give_item_codec_edges COMMAND test_gm_give_item_codec_edges)

# Standalone regression checks for experience edges.
add_executable(test_experience_edges src/tests/test_experience_edges.cpp)
target_link_libraries(test_experience_edges PRIVATE aoc_world_data)
target_include_directories(test_experience_edges PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_experience_edges COMMAND test_experience_edges)

# Standalone regression checks for item instance codec edges.
add_executable(test_item_instance_codec_edges src/tests/test_item_instance_codec_edges.cpp)
target_link_libraries(test_item_instance_codec_edges PRIVATE aoc_emit_codecs)
target_include_directories(test_item_instance_codec_edges PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_item_instance_codec_edges COMMAND test_item_instance_codec_edges)

# Standalone regression checks for class identity codec edges.
add_executable(test_class_identity_codec_edges src/tests/test_class_identity_codec_edges.cpp)
target_link_libraries(test_class_identity_codec_edges PRIVATE aoc_emit_codecs)
target_include_directories(test_class_identity_codec_edges PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_class_identity_codec_edges COMMAND test_class_identity_codec_edges)

# Standalone regression checks for reliable resend edges.
add_executable(test_reliable_resend_edges src/tests/test_reliable_resend_edges.cpp)
target_link_libraries(test_reliable_resend_edges PRIVATE aoc_connection)
target_include_directories(test_reliable_resend_edges PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_reliable_resend_edges COMMAND test_reliable_resend_edges)
add_executable(test_incoming_receipts src/tests/test_incoming_receipts.cpp)
target_link_libraries(test_incoming_receipts PRIVATE aoc_connection)
target_include_directories(test_incoming_receipts PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_incoming_receipts COMMAND test_incoming_receipts)

# Standalone regression checks for reliable partial-bunch chains under loss and reorder.
add_executable(test_inbound_partial_bunch src/tests/test_inbound_partial_bunch.cpp)
target_link_libraries(test_inbound_partial_bunch PRIVATE aoc_connection)
target_include_directories(test_inbound_partial_bunch PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_inbound_partial_bunch COMMAND test_inbound_partial_bunch)


# Standalone regression checks for stat expression edges.
add_executable(test_stat_expression_edges src/tests/test_stat_expression_edges.cpp)
target_include_directories(test_stat_expression_edges PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_stat_expression_edges COMMAND test_stat_expression_edges)


# Standalone regression checks for simulation actor.
add_executable(test_simulation_actor src/tests/test_simulation_actor.cpp)
target_link_libraries(test_simulation_actor PRIVATE aoc_emit_codecs)
target_include_directories(test_simulation_actor PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_simulation_actor COMMAND test_simulation_actor)

# Standalone regression checks for protocol character profile.
add_executable(test_protocol_character_profile src/tests/test_protocol_character_profile.cpp)
target_link_libraries(test_protocol_character_profile PRIVATE aoc_emit_codecs)
target_include_directories(test_protocol_character_profile PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_protocol_character_profile COMMAND test_protocol_character_profile)

# Standalone regression checks for simulation world clock.
add_executable(test_simulation_world_clock src/tests/test_simulation_world_clock.cpp)
target_include_directories(test_simulation_world_clock PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_simulation_world_clock COMMAND test_simulation_world_clock)


# Standalone regression checks for charged cooldown edges.
add_executable(test_charged_cooldown_edges src/tests/test_charged_cooldown_edges.cpp src/abilities/charged_cooldown.cpp)
target_include_directories(test_charged_cooldown_edges PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_charged_cooldown_edges COMMAND test_charged_cooldown_edges)


# Standalone regression checks for crowd control shadow edges.
add_executable(test_crowd_control_shadow_edges src/tests/test_crowd_control_shadow_edges.cpp)
target_link_libraries(test_crowd_control_shadow_edges PRIVATE aoc_connection aoc_emit_codecs)
target_include_directories(test_crowd_control_shadow_edges PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_crowd_control_shadow_edges COMMAND test_crowd_control_shadow_edges)

# Standalone regression checks for pending hit release edges.
add_executable(test_pending_hit_release_edges src/tests/test_pending_hit_release_edges.cpp)
target_link_libraries(test_pending_hit_release_edges PRIVATE spdlog::spdlog)
target_include_directories(test_pending_hit_release_edges PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_pending_hit_release_edges COMMAND test_pending_hit_release_edges)

# Standalone regression checks for npc walk edges.
add_executable(test_npc_walk_edges src/tests/test_npc_walk_edges.cpp)
target_include_directories(test_npc_walk_edges PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_npc_walk_edges COMMAND test_npc_walk_edges)


# Standalone regression checks for net function table edges.
add_executable(test_net_function_table_edges src/tests/test_net_function_table_edges.cpp)
target_include_directories(test_net_function_table_edges PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_net_function_table_edges COMMAND test_net_function_table_edges)


# Standalone regression checks for mount link codec edges.
add_executable(test_mount_link_codec_edges src/tests/test_mount_link_codec_edges.cpp)
target_link_libraries(test_mount_link_codec_edges PRIVATE aoc_mount_link aoc_emit_codecs)
target_include_directories(test_mount_link_codec_edges PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_mount_link_codec_edges COMMAND test_mount_link_codec_edges)

# Standalone regression checks for npc aggro edges.
add_executable(test_npc_aggro_edges src/tests/test_npc_aggro_edges.cpp src/world/hate_reverse_index.cpp)
target_include_directories(test_npc_aggro_edges PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_npc_aggro_edges COMMAND test_npc_aggro_edges)

# Standalone regression checks for dev settings edges.
add_executable(test_dev_settings_edges src/tests/test_dev_settings_edges.cpp)
target_link_libraries(test_dev_settings_edges PRIVATE aoc_config)
target_include_directories(test_dev_settings_edges PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_dev_settings_edges COMMAND test_dev_settings_edges)

# Standalone regression checks for event log edges.
add_executable(test_event_log_edges src/tests/test_event_log_edges.cpp src/net/event_log.cpp)
target_link_libraries(test_event_log_edges PRIVATE nlohmann_json::nlohmann_json)
target_include_directories(test_event_log_edges PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_event_log_edges COMMAND test_event_log_edges)

# Standalone regression checks for party frame edges.
add_executable(test_party_frame_edges src/tests/test_party_frame_edges.cpp src/net/party_frame.cpp src/net/party_frame_tick_gate.cpp)
target_link_libraries(test_party_frame_edges PRIVATE nlohmann_json::nlohmann_json)
target_include_directories(test_party_frame_edges PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_party_frame_edges COMMAND test_party_frame_edges)

# Standalone regression checks for test bots edges.
add_executable(test_test_bots_edges src/tests/test_test_bots_edges.cpp src/net/test_bots.cpp)
target_link_libraries(test_test_bots_edges PRIVATE nlohmann_json::nlohmann_json)
target_include_directories(test_test_bots_edges PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_test_bots_edges COMMAND test_test_bots_edges)

# Standalone regression checks for test stage edges.
add_executable(test_test_stage_edges src/tests/test_test_stage_edges.cpp src/net/test_stage.cpp)
target_link_libraries(test_test_stage_edges PRIVATE aoc_util)
target_include_directories(test_test_stage_edges PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_test_stage_edges COMMAND test_test_stage_edges)

# Standalone regression checks for world view edges.
add_executable(test_world_view_edges src/tests/test_world_view_edges.cpp src/net/world_view.cpp)
target_link_libraries(test_world_view_edges PRIVATE nlohmann_json::nlohmann_json)
target_include_directories(test_world_view_edges PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_world_view_edges COMMAND test_world_view_edges)

# Standalone regression checks for status effects.
add_executable(test_status_effects src/tests/test_status_effects.cpp)
target_link_libraries(test_status_effects PRIVATE aoc_abilities)
target_include_directories(test_status_effects PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_status_effects COMMAND test_status_effects)


# Standalone regression checks for mount interaction edges.
add_executable(test_mount_interaction_edges src/tests/test_mount_interaction_edges.cpp)
target_link_libraries(test_mount_interaction_edges PRIVATE aoc_player_life aoc_emit_codecs aoc_mount_link)
target_include_directories(test_mount_interaction_edges PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_mount_interaction_edges COMMAND test_mount_interaction_edges)


# Standalone regression checks for actor content block edges.
add_executable(test_actor_content_block_edges src/tests/test_actor_content_block_edges.cpp)
target_link_libraries(test_actor_content_block_edges PRIVATE aoc_emit_codecs)
target_include_directories(test_actor_content_block_edges PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_actor_content_block_edges COMMAND test_actor_content_block_edges)

# Standalone regression checks for inventory slots.
add_executable(test_inventory_slots src/tests/test_inventory_slots.cpp)
target_link_libraries(test_inventory_slots PRIVATE aoc_items)
target_include_directories(test_inventory_slots PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_inventory_slots COMMAND test_inventory_slots)


# Standalone regression checks for appearance data.
add_executable(test_appearance_data src/tests/test_appearance_data.cpp src/net/character/appearance_data.cpp)
target_link_libraries(test_appearance_data PRIVATE aoc_emit_codecs)
target_include_directories(test_appearance_data PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_appearance_data COMMAND test_appearance_data)

# Standalone regression checks for nmt opcodes.
add_executable(test_nmt_opcodes src/tests/test_nmt_opcodes.cpp)
target_link_libraries(test_nmt_opcodes PRIVATE aoc_connection)
target_include_directories(test_nmt_opcodes PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_nmt_opcodes COMMAND test_nmt_opcodes)

# Standalone regression checks for granted passives.
add_executable(test_granted_passives src/tests/test_granted_passives.cpp)
target_link_libraries(test_granted_passives PRIVATE aoc_player_life)
target_include_directories(test_granted_passives PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_granted_passives COMMAND test_granted_passives)

# Standalone regression checks for replayout property value.
add_executable(test_replayout_property_value src/tests/test_replayout_property_value.cpp)
target_link_libraries(test_replayout_property_value PRIVATE aoc_emit_codecs)
target_include_directories(test_replayout_property_value PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_replayout_property_value COMMAND test_replayout_property_value)

# A length-delimited protobuf field whose length is near 2^64 wrapped the bounds check of the three readers that take bytes a peer or a client controls;
# each has its own test, the first comment of each says how, and the old code fails each of them.
add_executable(test_tether_proto_decode src/tests/test_tether_proto_decode.cpp src/services/tether/tether_service.cpp)
target_include_directories(test_tether_proto_decode PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_tether_proto_decode PRIVATE spdlog::spdlog nlohmann_json::nlohmann_json aoc_config)
if(WIN32)
    target_link_libraries(test_tether_proto_decode PRIVATE ws2_32)
endif()
add_test(NAME test_tether_proto_decode COMMAND test_tether_proto_decode)
if(MSVC)
    target_compile_definitions(test_tether_proto_decode PRIVATE
        _CRT_SECURE_NO_WARNINGS
        WIN32_LEAN_AND_MEAN
        NOMINMAX
        _WIN32_WINNT=0x0A00
    )
endif()

add_executable(test_tether_sent_ring src/tests/test_tether_sent_ring.cpp src/services/tether/tether_service.cpp)
target_include_directories(test_tether_sent_ring PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_tether_sent_ring PRIVATE spdlog::spdlog nlohmann_json::nlohmann_json aoc_config)
if(WIN32)
    target_link_libraries(test_tether_sent_ring PRIVATE ws2_32)
endif()
if(MSVC)
    target_compile_definitions(test_tether_sent_ring PRIVATE
        _CRT_SECURE_NO_WARNINGS
        WIN32_LEAN_AND_MEAN
        NOMINMAX
        _WIN32_WINNT=0x0A00
    )
endif()

add_executable(test_tether_loopback src/tests/test_tether_loopback.cpp src/services/tether/tether_service.cpp)
target_include_directories(test_tether_loopback PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_tether_loopback PRIVATE spdlog::spdlog nlohmann_json::nlohmann_json aoc_config)
if(WIN32)
    target_link_libraries(test_tether_loopback PRIVATE ws2_32)
endif()
if(MSVC)
    target_compile_definitions(test_tether_loopback PRIVATE
        _CRT_SECURE_NO_WARNINGS
        WIN32_LEAN_AND_MEAN
        NOMINMAX
        _WIN32_WINNT=0x0A00
    )
endif()

add_executable(test_tether_session_handoff src/tests/test_tether_session_handoff.cpp src/services/tether/tether_service.cpp src/config/dev_settings.cpp)
target_include_directories(test_tether_session_handoff PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_tether_session_handoff PRIVATE spdlog::spdlog nlohmann_json::nlohmann_json)
if(WIN32)
    target_link_libraries(test_tether_session_handoff PRIVATE ws2_32)
endif()
if(MSVC)
    target_compile_definitions(test_tether_session_handoff PRIVATE
        _CRT_SECURE_NO_WARNINGS
        WIN32_LEAN_AND_MEAN
        NOMINMAX
        _WIN32_WINNT=0x0A00
    )
endif()

add_executable(test_proxy_logger_raw_fields src/tests/test_proxy_logger_raw_fields.cpp)
target_include_directories(test_proxy_logger_raw_fields PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_proxy_logger_raw_fields PRIVATE spdlog::spdlog nlohmann_json::nlohmann_json Threads::Threads aoc_config)
add_test(NAME test_proxy_logger_raw_fields COMMAND test_proxy_logger_raw_fields)
if(MSVC)
    target_compile_definitions(test_proxy_logger_raw_fields PRIVATE
        _CRT_SECURE_NO_WARNINGS
        WIN32_LEAN_AND_MEAN
        NOMINMAX
    )
endif()

add_executable(test_xclient_raw_proto src/tests/test_xclient_raw_proto.cpp)
target_include_directories(test_xclient_raw_proto PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_xclient_raw_proto PRIVATE ics_protos spdlog::spdlog nlohmann_json::nlohmann_json
                                                     gRPC::grpc++ protobuf::libprotobuf PostgreSQL::PostgreSQL
        aoc_abilities aoc_config aoc_world_data aoc_postgres_connection aoc_util aoc_xclient_shop aoc_connection aoc_character_persistence aoc_emit_codecs aoc_items)
add_test(NAME test_xclient_raw_proto COMMAND test_xclient_raw_proto)
if(MSVC)
    target_compile_definitions(test_xclient_raw_proto PRIVATE
        _CRT_SECURE_NO_WARNINGS
        WIN32_LEAN_AND_MEAN
        NOMINMAX
    )
endif()

# What a recipe's error paths hand back is empty: BunchBits::bit_count had no initializer (docs/open-defects.md, "The audit rounds of 2026-09-28..30").
add_executable(test_bunch_bits_default src/tests/test_bunch_bits_default.cpp)
target_link_libraries(test_bunch_bits_default PRIVATE spdlog::spdlog nlohmann_json::nlohmann_json aoc_abilities aoc_mount_link aoc_embersprings aoc_population_channels aoc_player_life aoc_emit_codecs aoc_world_data aoc_items aoc_connection aoc_net_guids aoc_config aoc_gathering)
target_include_directories(test_bunch_bits_default PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
if(WIN32)
    target_compile_definitions(test_bunch_bits_default PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
endif()
add_test(NAME test_bunch_bits_default COMMAND test_bunch_bits_default)

# Standalone regression checks for periodic keepalive edges.
add_executable(test_periodic_keepalive_edges src/tests/test_periodic_keepalive_edges.cpp)
target_include_directories(test_periodic_keepalive_edges PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
# spdlog because client_state.h logs through it.
target_link_libraries(test_periodic_keepalive_edges PRIVATE spdlog::spdlog aoc_abilities aoc_embersprings aoc_population_channels aoc_player_life aoc_emit_codecs aoc_world_data aoc_items aoc_connection aoc_net_guids aoc_gathering)
add_test(NAME test_periodic_keepalive_edges COMMAND test_periodic_keepalive_edges)
if(MSVC)
    target_compile_definitions(test_periodic_keepalive_edges PRIVATE
        _CRT_SECURE_NO_WARNINGS
        WIN32_LEAN_AND_MEAN
        NOMINMAX
    )
endif()

# Standalone regression checks for end ability codec edges.
add_executable(test_end_ability_codec_edges src/tests/test_end_ability_codec_edges.cpp)
target_link_libraries(test_end_ability_codec_edges PRIVATE aoc_emit_codecs)
target_include_directories(test_end_ability_codec_edges PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_end_ability_codec_edges COMMAND test_end_ability_codec_edges)

# Standalone regression checks for sc bunch parser edges.
add_executable(test_sc_bunch_parser_edges
    src/tests/test_sc_bunch_parser_edges.cpp
    src/protocol/wire/packet_parser.cpp
)
target_compile_features(test_sc_bunch_parser_edges PRIVATE cxx_std_20)
target_include_directories(test_sc_bunch_parser_edges PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_sc_bunch_parser_edges PRIVATE spdlog::spdlog aoc_connection aoc_replay_data aoc_emit_codecs)
target_compile_definitions(test_sc_bunch_parser_edges PRIVATE
    AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
if(MSVC)
    target_compile_definitions(test_sc_bunch_parser_edges PRIVATE
        _CRT_SECURE_NO_WARNINGS WIN32_LEAN_AND_MEAN NOMINMAX)
endif()
set_target_properties(test_sc_bunch_parser_edges PROPERTIES FOLDER "Tools")

# Standalone regression checks for world clock codec edges.
add_executable(test_world_clock_codec_edges src/tests/test_world_clock_codec_edges.cpp)
target_link_libraries(test_world_clock_codec_edges PRIVATE aoc_emit_codecs)
target_include_directories(test_world_clock_codec_edges PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_world_clock_codec_edges COMMAND test_world_clock_codec_edges)

# Standalone regression checks for world traffic window edges.
add_executable(test_world_traffic_window_edges src/tests/test_world_traffic_window_edges.cpp)
target_include_directories(test_world_traffic_window_edges PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_world_traffic_window_edges PRIVATE aoc_connection)
add_test(NAME test_world_traffic_window_edges COMMAND test_world_traffic_window_edges)

# Standalone regression checks for sc packet prefix edges.
add_executable(test_sc_packet_prefix_edges src/tests/test_sc_packet_prefix_edges.cpp)
target_link_libraries(test_sc_packet_prefix_edges PRIVATE aoc_connection aoc_emit_codecs)
target_include_directories(test_sc_packet_prefix_edges PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_sc_packet_prefix_edges COMMAND test_sc_packet_prefix_edges)

# Standalone regression checks for bunch types.
add_executable(test_bunch_types src/tests/test_bunch_types.cpp)
target_include_directories(test_bunch_types PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_bunch_types COMMAND test_bunch_types)

# Standalone regression checks for npc fight course edges.
add_executable(test_npc_fight_course_edges src/tests/test_npc_fight_course_edges.cpp
    src/world/npc_fight_course.cpp src/world/npc_leash.cpp src/world/hate_reverse_index.cpp)
target_include_directories(test_npc_fight_course_edges PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_npc_fight_course_edges COMMAND test_npc_fight_course_edges)

# Standalone regression checks for character customization source edges.
add_executable(test_character_customization_source_edges src/tests/test_character_customization_source_edges.cpp)
target_link_libraries(test_character_customization_source_edges PRIVATE aoc_character_persistence)
target_include_directories(test_character_customization_source_edges PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_character_customization_source_edges COMMAND test_character_customization_source_edges)

# Standalone regression checks for appearance rules edges.
add_executable(test_appearance_rules_edges src/tests/test_appearance_rules_edges.cpp)
target_link_libraries(test_appearance_rules_edges PRIVATE aoc_items)
target_include_directories(test_appearance_rules_edges PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_appearance_rules_edges COMMAND test_appearance_rules_edges)

# Standalone regression checks for gm spawn book edges.
add_executable(test_gm_spawn_book_edges src/tests/test_gm_spawn_book_edges.cpp)
target_include_directories(test_gm_spawn_book_edges PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_gm_spawn_book_edges PRIVATE nlohmann_json::nlohmann_json aoc_gm_spawn_book aoc_population_channels aoc_net_guids aoc_emit_codecs)
if(WIN32)
    target_compile_definitions(test_gm_spawn_book_edges PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
endif()
add_test(NAME test_gm_spawn_book_edges COMMAND test_gm_spawn_book_edges)

# Standalone regression checks for terrain heights edges.
add_executable(test_terrain_heights_edges src/tests/test_terrain_heights_edges.cpp)
target_link_libraries(test_terrain_heights_edges PRIVATE aoc_world_data)
target_include_directories(test_terrain_heights_edges PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_terrain_heights_edges COMMAND test_terrain_heights_edges)

# Standalone regression checks for projectile path catalog edges.
add_executable(test_projectile_path_catalog_edges src/tests/test_projectile_path_catalog_edges.cpp)
target_include_directories(test_projectile_path_catalog_edges PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_projectile_path_catalog_edges PRIVATE nlohmann_json::nlohmann_json)
add_test(NAME test_projectile_path_catalog_edges COMMAND test_projectile_path_catalog_edges)

# Standalone regression checks for attribute modifiers edges.
add_executable(test_attribute_modifiers_edges src/tests/test_attribute_modifiers_edges.cpp)
target_link_libraries(test_attribute_modifiers_edges PRIVATE aoc_world_data)
target_include_directories(test_attribute_modifiers_edges PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_attribute_modifiers_edges COMMAND test_attribute_modifiers_edges)

# Standalone regression checks for ue5 handshake.
add_executable(test_handshake_short_datagram src/tests/test_handshake_short_datagram.cpp)
target_link_libraries(test_handshake_short_datagram PRIVATE aoc_connection)

add_executable(test_ue5_handshake src/tests/test_ue5_handshake.cpp)
target_include_directories(test_ue5_handshake PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
# spdlog because client_state.h logs through it.
target_link_libraries(test_ue5_handshake PRIVATE spdlog::spdlog aoc_abilities aoc_embersprings aoc_population_channels aoc_player_life aoc_emit_codecs aoc_world_data aoc_items aoc_connection aoc_net_guids aoc_gathering)
add_test(NAME test_ue5_handshake COMMAND test_ue5_handshake)
if(MSVC)
    target_compile_definitions(test_ue5_handshake PRIVATE
        _CRT_SECURE_NO_WARNINGS
        WIN32_LEAN_AND_MEAN
        NOMINMAX
    )
endif()

# Standalone regression checks for add termination bounds.
add_executable(test_add_termination_bounds src/tests/test_add_termination_bounds.cpp)
target_link_libraries(test_add_termination_bounds PRIVATE aoc_emit_codecs)
target_include_directories(test_add_termination_bounds PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_add_termination_bounds COMMAND test_add_termination_bounds)

# Standalone regression checks for generated bunch frame.
add_executable(test_generated_bunch_frame src/tests/test_generated_bunch_frame.cpp)
target_include_directories(test_generated_bunch_frame PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(test_generated_bunch_frame PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(test_generated_bunch_frame PRIVATE aoc_connection aoc_abilities aoc_embersprings aoc_population_channels aoc_player_life aoc_emit_codecs aoc_world_data aoc_items aoc_replay_data aoc_net_guids aoc_gathering)
add_test(NAME test_generated_bunch_frame COMMAND test_generated_bunch_frame)

# Standalone regression checks for xclient locks.
add_executable(test_xclient_locks src/tests/test_xclient_locks.cpp)
target_include_directories(test_xclient_locks PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(test_xclient_locks PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")

add_executable(test_random_hex src/tests/test_random_hex.cpp)
target_compile_definitions(test_random_hex PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(test_random_hex PRIVATE aoc_util)

add_executable(test_tick_workers src/tests/test_tick_workers.cpp)
target_link_libraries(test_tick_workers PRIVATE aoc_util)

add_executable(test_point_grid src/tests/test_point_grid.cpp)
target_link_libraries(test_point_grid PRIVATE aoc_util)
add_executable(test_tick_schedule src/tests/test_tick_schedule.cpp)
target_compile_definitions(test_tick_schedule PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(test_tick_schedule PRIVATE aoc_util)

add_executable(test_wait_ledger src/tests/test_wait_ledger.cpp)
target_link_libraries(test_wait_ledger PRIVATE aoc_postgres_connection Threads::Threads)

# pg::with_network_bounds (storage/postgres/connection.h): the libpq network bounds every connection keeps (#1128). No database.
add_executable(test_postgres_network_bounds src/tests/test_postgres_network_bounds.cpp)
target_link_libraries(test_postgres_network_bounds PRIVATE aoc_postgres_connection)

# SlowHandlerTimer (net/connection/slow_handler_timer.h), the measuring line for issue #666: below the threshold nothing, at it one parseable line naming the
# handler, an early return and a throw still say it; GameServer's 78 branch is pinned by reading game_server.cpp (AOC_REPO_ROOT, as test_class_pass_pins does).
# Needs no database. Registered through AOC_TEST_TARGETS above.
add_executable(test_slow_handler_timer src/tests/test_slow_handler_timer.cpp src/net/connection/slow_handler_timer.cpp)
target_include_directories(test_slow_handler_timer PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(test_slow_handler_timer PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
add_executable(test_precise_sleep src/tests/test_precise_sleep.cpp)
target_link_libraries(test_precise_sleep PRIVATE aoc_util)
# Alone: it times the machine's own wake-ups, which a loaded ctest -j would move.
set_tests_properties(test_precise_sleep PROPERTIES RUN_SERIAL TRUE)

# util::money_text (util/money_text.h), the copper words of a fee or a price: a characterization of the body that came out of
# trading.inl. Registered through AOC_TEST_TARGETS above.
add_executable(test_money_text src/tests/test_money_text.cpp)
target_link_libraries(test_money_text PRIVATE aoc_util)

add_executable(test_entry_tickets src/tests/test_entry_tickets.cpp)
target_compile_definitions(test_entry_tickets PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(test_entry_tickets PRIVATE aoc_connection Threads::Threads)

add_executable(test_udp_outbox src/tests/test_udp_outbox.cpp)
target_link_libraries(test_udp_outbox PRIVATE aoc_connection Threads::Threads)
if(WIN32)
    target_link_libraries(test_udp_outbox PRIVATE ws2_32)
endif()
add_executable(test_udp_tunnel_crypto src/tests/test_udp_tunnel_crypto.cpp)
target_link_libraries(test_udp_tunnel_crypto PRIVATE aoc_connection Threads::Threads)

add_executable(test_replay_window src/tests/test_replay_window.cpp)
target_link_libraries(test_replay_window PRIVATE aoc_connection)


# The flood and the gate in front of the game's parsing: same dependencies as test_handshake_tickets.
add_executable(test_handshake_flood src/tests/test_handshake_flood.cpp src/net/world_state/world_state.cpp src/protocol/wire/packet_parser.cpp)
target_include_directories(test_handshake_flood PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(test_handshake_flood PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(test_handshake_flood PRIVATE nlohmann_json::nlohmann_json spdlog::spdlog Threads::Threads aoc_abilities aoc_embersprings aoc_population_channels aoc_player_life aoc_emit_codecs aoc_world_data aoc_items aoc_connection aoc_net_guids aoc_gathering aoc_replay_data aoc_config ics_protos)

# The game socket and the UDP tunnel over real loopback sockets (GameServer is not linked): same dependencies as the handshake tests.
add_executable(test_udp_tunnel_loopback src/tests/test_udp_tunnel_loopback.cpp src/net/world_state/world_state.cpp src/protocol/wire/packet_parser.cpp)
target_include_directories(test_udp_tunnel_loopback PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_udp_tunnel_loopback PRIVATE nlohmann_json::nlohmann_json spdlog::spdlog Threads::Threads aoc_abilities aoc_embersprings aoc_population_channels aoc_player_life aoc_emit_codecs aoc_world_data aoc_items aoc_connection aoc_net_guids aoc_gathering aoc_replay_data aoc_config ics_protos)

# The /metrics endpoint's text format, parser, log sink and source pins (no database), and the endpoint over a loopback socket.
# The combat loop's profile and the dev tools' "load" block (features/metrics/data/tick_profile.h,
# features/metrics/net/server_load.h), with a hand-made clock. Registered through AOC_TEST_TARGETS above.
# Header-only (features/relevancy/data/relevancy_tiers.h): retail's relevancy tiers and when they step.
add_executable(test_relevancy_tiers src/tests/test_relevancy_tiers.cpp)
target_include_directories(test_relevancy_tiers PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)

add_executable(test_tick_profile src/tests/test_tick_profile.cpp)
target_include_directories(test_tick_profile PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_tick_profile PRIVATE aoc_metrics)

add_executable(test_server_metrics src/tests/test_server_metrics.cpp)
target_include_directories(test_server_metrics PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(test_server_metrics PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(test_server_metrics PRIVATE aoc_metrics spdlog::spdlog)
# #1225: a combat-loop part that throws is caught, counted by part and logged at a limited rate
# (features/metrics/net/tick_stage_guard.h). Registered through AOC_TEST_TARGETS above.
add_executable(test_tick_stage_guard src/tests/test_tick_stage_guard.cpp)
target_include_directories(test_tick_stage_guard PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_tick_stage_guard PRIVATE aoc_metrics spdlog::spdlog)
# The anti-cheat base (src/features/anticheat/): the [Suspect] report and its escaping, the tuning file, the arithmetic rules and the
# movement judge. Pure, no database; registered through AOC_TEST_TARGETS above.
add_executable(test_suspect_log src/tests/test_suspect_log.cpp)
target_include_directories(test_suspect_log PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_suspect_log PRIVATE spdlog::spdlog)

add_executable(test_move_gate src/tests/test_move_gate.cpp)
target_include_directories(test_move_gate PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_executable(test_move_judge src/tests/test_move_judge.cpp)
target_include_directories(test_move_judge PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_move_judge PRIVATE aoc_anticheat)
target_compile_definitions(test_move_judge PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")   # the wiring pin of test_server_stall_wiring reads the sources
add_executable(test_parked_cooldowns src/tests/test_parked_cooldowns.cpp)
target_include_directories(test_parked_cooldowns PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
# What a restart keeps of the parked effects (docs/persistence.md "Effects across a relog"): the JSON rows and their clocks, no database.
add_executable(test_parked_effects_persist src/tests/test_parked_effects_persist.cpp)
target_include_directories(test_parked_effects_persist PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(test_parked_effects_persist PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(test_parked_effects_persist PRIVATE nlohmann_json::nlohmann_json spdlog::spdlog aoc_items)
# The store against a real database (needs AOC_DATABASE_URL, skips without): migration 90's tables, a save and a load, the update that keeps a row's
# identity, the checks, the cascade.
add_executable(test_destiny_store src/tests/test_destiny_store.cpp)
target_include_directories(test_destiny_store PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_destiny_store PRIVATE aoc_destiny_store PostgreSQL::PostgreSQL Threads::Threads)

# The item givers' store against a real database (needs AOC_DATABASE_URL, skips without): migration 93's tables, a placement's round trip, the
# once-per-character claim and its rollback with the transaction.
add_executable(test_item_giver_store src/tests/test_item_giver_store.cpp)
target_include_directories(test_item_giver_store PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_item_giver_store PRIVATE aoc_item_giver_store PostgreSQL::PostgreSQL Threads::Threads)
add_executable(test_metrics_endpoint src/tests/test_metrics_endpoint.cpp)
target_include_directories(test_metrics_endpoint PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_metrics_endpoint PRIVATE aoc_metrics cpp_httplib Threads::Threads)

add_executable(test_secure_random src/tests/test_secure_random.cpp)
target_compile_definitions(test_secure_random PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(test_secure_random PRIVATE aoc_util aoc_connection)

# Standalone regression checks for tether signal handler.
add_executable(test_tether_signal_handler src/tests/test_tether_signal_handler.cpp)
target_include_directories(test_tether_signal_handler PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(test_tether_signal_handler PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")

# The restart schedule of !restart (features/operations/net/restart_schedule.h): header only, registered through AOC_TEST_TARGETS above.
add_executable(test_restart_schedule src/tests/test_restart_schedule.cpp)
target_include_directories(test_restart_schedule PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)

# Standalone regression checks for the relay target's host:port.
add_executable(test_host_port src/tests/test_host_port.cpp)
target_link_libraries(test_host_port PRIVATE aoc_util)
add_test(NAME test_host_port COMMAND test_host_port)

# Standalone regression checks for game server stop.
add_executable(test_game_server_stop src/tests/test_game_server_stop.cpp)
target_include_directories(test_game_server_stop PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(test_game_server_stop PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")

# Standalone regression checks for level visibility ack chseq.
add_executable(test_level_visibility_ack_chseq src/tests/test_level_visibility_ack_chseq.cpp)
target_include_directories(test_level_visibility_ack_chseq PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(test_level_visibility_ack_chseq PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")

add_executable(test_sulv_ack_queue_gate src/tests/test_sulv_ack_queue_gate.cpp)
target_compile_definitions(test_sulv_ack_queue_gate PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")

add_executable(test_sulv_scanner src/tests/test_sulv_scanner.cpp)
target_link_libraries(test_sulv_scanner PRIVATE aoc_connection)
target_include_directories(test_sulv_scanner PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)

add_executable(test_inbound_packet_scratch src/tests/test_inbound_packet_scratch.cpp)
target_link_libraries(test_inbound_packet_scratch PRIVATE aoc_connection)
target_include_directories(test_inbound_packet_scratch PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)

add_executable(test_npc_walk_speed src/tests/test_npc_walk_speed.cpp)
target_link_libraries(test_npc_walk_speed PRIVATE aoc_world_data aoc_abilities)
target_include_directories(test_npc_walk_speed PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(test_npc_walk_speed PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")

add_executable(test_contender_floor_cache src/tests/test_contender_floor_cache.cpp)
target_link_libraries(test_contender_floor_cache PRIVATE aoc_world_data)
target_include_directories(test_contender_floor_cache PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
# Standalone regression checks for trade payout edges.
add_executable(test_trade_payout_edges src/tests/test_trade_payout_edges.cpp)
target_include_directories(test_trade_payout_edges PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_trade_payout_edges COMMAND test_trade_payout_edges)

# Standalone regression checks for artisan xp edges.
add_executable(test_artisan_xp_edges src/tests/test_artisan_xp_edges.cpp)
target_include_directories(test_artisan_xp_edges PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_artisan_xp_edges PRIVATE nlohmann_json::nlohmann_json aoc_emit_codecs aoc_items)
add_test(NAME test_artisan_xp_edges COMMAND test_artisan_xp_edges)

# Standalone regression checks for mule interaction edges.
add_executable(test_mule_interaction_edges src/tests/test_mule_interaction_edges.cpp)
target_include_directories(test_mule_interaction_edges PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_mule_interaction_edges PRIVATE spdlog::spdlog nlohmann_json::nlohmann_json aoc_emit_codecs aoc_mount_link aoc_net_guids)
add_test(NAME test_mule_interaction_edges COMMAND test_mule_interaction_edges)

# Standalone regression checks for harvest interrupt edges.
add_executable(test_harvest_interrupt_edges src/tests/test_harvest_interrupt_edges.cpp)
target_include_directories(test_harvest_interrupt_edges PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_harvest_interrupt_edges PRIVATE nlohmann_json::nlohmann_json aoc_items aoc_gathering)
add_test(NAME test_harvest_interrupt_edges COMMAND test_harvest_interrupt_edges)

# Standalone regression checks for wallet codec edges.
add_executable(test_wallet_codec_edges src/tests/test_wallet_codec_edges.cpp)
target_include_directories(test_wallet_codec_edges PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_wallet_codec_edges PRIVATE aoc_emit_codecs)
add_test(NAME test_wallet_codec_edges COMMAND test_wallet_codec_edges)

# Standalone regression checks for saddle bag codec edges.
add_executable(test_saddle_bag_codec_edges src/tests/test_saddle_bag_codec_edges.cpp)
target_include_directories(test_saddle_bag_codec_edges PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_saddle_bag_codec_edges PRIVATE aoc_emit_codecs aoc_mount_link)
add_test(NAME test_saddle_bag_codec_edges COMMAND test_saddle_bag_codec_edges)

# Standalone regression checks for node tax codec edges.
add_executable(test_node_tax_codec_edges src/tests/test_node_tax_codec_edges.cpp)
target_include_directories(test_node_tax_codec_edges PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_node_tax_codec_edges PRIVATE aoc_node_layouts nlohmann_json::nlohmann_json)

# Standalone regression checks for citizenship window codec edges.
add_executable(test_citizenship_window_codec_edges src/tests/test_citizenship_window_codec_edges.cpp)
target_include_directories(test_citizenship_window_codec_edges PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_citizenship_window_codec_edges PRIVATE aoc_node_layouts nlohmann_json::nlohmann_json)




# Server-owned item stat overrides (config/items-tuning.json "item_stat_overrides", items/items_tuning.h).
# Registered through AOC_TEST_TARGETS.
add_executable(test_item_stat_overrides src/tests/test_item_stat_overrides.cpp src/net/world_state/world_state.cpp)
target_include_directories(test_item_stat_overrides PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_item_stat_overrides PRIVATE aoc_util nlohmann_json::nlohmann_json Threads::Threads aoc_abilities aoc_emit_codecs aoc_world_data aoc_items aoc_character_persistence)
target_compile_definitions(test_item_stat_overrides PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")


# Standalone regression checks for dialogue requirements edges.
add_executable(test_dialogue_requirements_edges src/tests/test_dialogue_requirements_edges.cpp)
target_include_directories(test_dialogue_requirements_edges PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_dialogue_requirements_edges PRIVATE nlohmann_json::nlohmann_json aoc_emit_codecs aoc_items)
add_test(NAME test_dialogue_requirements_edges COMMAND test_dialogue_requirements_edges)

# Standalone regression checks for craft state codec edges.
add_executable(test_craft_state_codec_edges src/tests/test_craft_state_codec_edges.cpp)
target_include_directories(test_craft_state_codec_edges PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_craft_state_codec_edges PRIVATE nlohmann_json::nlohmann_json aoc_emit_codecs aoc_items)
add_test(NAME test_craft_state_codec_edges COMMAND test_craft_state_codec_edges)

# Standalone regression checks for mayor commission codec edges.
add_executable(test_mayor_commission_codec_edges src/tests/test_mayor_commission_codec_edges.cpp)
target_include_directories(test_mayor_commission_codec_edges PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_mayor_commission_codec_edges PRIVATE aoc_node_layouts nlohmann_json::nlohmann_json)

# Standalone regression checks for processing jobs edges.
add_executable(test_processing_jobs_edges src/tests/test_processing_jobs_edges.cpp src/features/crafting/net/station_craft.cpp
    src/features/crafting/net/craft_experience.cpp src/features/crafting/net/processing_jobs.cpp)
target_include_directories(test_processing_jobs_edges PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_processing_jobs_edges PRIVATE aoc_node_layouts spdlog::spdlog nlohmann_json::nlohmann_json Threads::Threads aoc_mount_link aoc_population_channels aoc_net_guids aoc_gathering)



# Standalone regression checks for construction codec edges.
add_executable(test_construction_codec_edges src/tests/test_construction_codec_edges.cpp)
target_include_directories(test_construction_codec_edges PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_construction_codec_edges PRIVATE aoc_node_layouts nlohmann_json::nlohmann_json)







# Every test here checks with assert(), and a Release build defines NDEBUG,
# which compiles those to nothing -- the suite then only proves the code does
# not crash. Undefine it for test targets only, so a failing expectation
# actually fails. Must stay last: it walks the tests registered above.
# The same tests compile at -O1 under GCC/Clang instead of Release's -O3; the libraries they link and aoc_server
# keep -O3. Measured directly (GCC 13, WSL, 2026-10-29), -O3 -> -O1: test_effect_engine 189 s -> 25 s (2.0 -> 1.2 GB),
# test_story_quests 67 -> 29 s, test_mob_loot 19 -> 12 s; a median test (~4 s) is unchanged. -O2 saved only 5-15 %.
# MSVC links the tests without identical-COMDAT folding (/OPT:NOICF; a Release link without /DEBUG folds by
# default): ~840 test executables relink whenever a library they share changes, and the fold only saves bytes.
get_property(_aoc_registered_tests DIRECTORY PROPERTY TESTS)
foreach(_aoc_test IN LISTS _aoc_registered_tests)
    if(TARGET ${_aoc_test})
        target_compile_options(${_aoc_test} PRIVATE -UNDEBUG $<$<CXX_COMPILER_ID:GNU,Clang>:-O1>)
        target_link_options(${_aoc_test} PRIVATE $<$<CXX_COMPILER_ID:MSVC>:/OPT:NOICF>)
    endif()
endforeach()

# A resent copy of the running use is dropped before it can pay or land twice (#664).
add_executable(test_resent_activation src/tests/test_resent_activation.cpp)
target_include_directories(test_resent_activation PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(test_resent_activation PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(test_resent_activation PRIVATE spdlog::spdlog aoc_embersprings aoc_population_channels aoc_player_life aoc_emit_codecs aoc_world_data aoc_items aoc_connection aoc_net_guids aoc_gathering aoc_abilities)
add_test(NAME test_resent_activation COMMAND test_resent_activation)





# Firebrand's encounter runtime (Living Bomb, Flame Barrage, Air Breath sweep/minions, Flame Absorption, reset).
add_executable(test_firebrand_encounter src/tests/test_firebrand_encounter.cpp)
target_include_directories(test_firebrand_encounter PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_firebrand_encounter PRIVATE spdlog::spdlog aoc_world_bosses aoc_abilities aoc_world_data)
add_test(NAME test_firebrand_encounter COMMAND test_firebrand_encounter)

# Tumok's TreePhase mushroom-eating service (`CyclopsShaman_MushroomGrab`) and Round 2 wiring pins.
add_executable(test_tumok_mushroom_service src/tests/test_tumok_mushroom_service.cpp)
target_include_directories(test_tumok_mushroom_service PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(test_tumok_mushroom_service PRIVATE AOC_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(test_tumok_mushroom_service PRIVATE spdlog::spdlog aoc_world_bosses)
add_test(NAME test_tumok_mushroom_service COMMAND test_tumok_mushroom_service)


# ── The sanitizer lane's tests (AOC_SANITIZE, linux:sanitize) ─────────────────
# The wire reader, codec and bunch tests that link no game-server code: every registered test whose name matches
# _aoc_sanitize_pattern, whose executable is a target of the same name, and which reaches neither aoc_server_core
# nor aoc_server_heavy through its link libraries (those are hours of 2.4-4.6 GB compiles under ASan). They get the
# ctest label `sanitize`, and `aoc_sanitize_tests` builds exactly them, so the job builds
# `--target aoc_sanitize_tests` and runs `ctest -L sanitize`; a new *_codec or *_edges test joins by its name
# (220 tests on 2026-11-22). Not a cache variable: a kept CI tree would keep an old value.
# Must stay last: it walks the tests registered above.
set(_aoc_sanitize_pattern "edges|robust|parser|reader|bit_|codec|bunch")
function(_aoc_reaches_game_server target out_var)
    set(_seen "")
    set(_queue ${target})
    while(_queue)
        list(POP_FRONT _queue _t)
        if(_t IN_LIST _seen)
            continue()
        endif()
        list(APPEND _seen ${_t})
        if(_t STREQUAL "aoc_server_core" OR _t STREQUAL "aoc_server_heavy")
            set(${out_var} TRUE PARENT_SCOPE)
            return()
        endif()
        get_target_property(_type ${_t} TYPE)
        set(_deps "")
        if(NOT _type STREQUAL "INTERFACE_LIBRARY")
            get_target_property(_direct ${_t} LINK_LIBRARIES)
            if(_direct)
                list(APPEND _deps ${_direct})
            endif()
        endif()
        get_target_property(_interface ${_t} INTERFACE_LINK_LIBRARIES)
        if(_interface)
            list(APPEND _deps ${_interface})
        endif()
        foreach(_dep IN LISTS _deps)
            string(REGEX REPLACE "^\\$<LINK_ONLY:(.*)>$" "\\1" _dep "${_dep}")
            if(TARGET "${_dep}")
                get_target_property(_imported ${_dep} IMPORTED)
                if(NOT _imported)
                    list(APPEND _queue ${_dep})
                endif()
            endif()
        endforeach()
    endwhile()
    set(${out_var} FALSE PARENT_SCOPE)
endfunction()
set(_aoc_sanitize_tests "")
get_property(_aoc_all_tests DIRECTORY PROPERTY TESTS)
foreach(_aoc_test IN LISTS _aoc_all_tests)
    if(TARGET ${_aoc_test} AND _aoc_test MATCHES "${_aoc_sanitize_pattern}")
        _aoc_reaches_game_server(${_aoc_test} _aoc_heavy)
        if(NOT _aoc_heavy)
            list(APPEND _aoc_sanitize_tests ${_aoc_test})
            set_property(TEST ${_aoc_test} APPEND PROPERTY LABELS sanitize)
        endif()
    endif()
endforeach()
list(LENGTH _aoc_sanitize_tests _aoc_sanitize_count)
add_custom_target(aoc_sanitize_tests DEPENDS ${_aoc_sanitize_tests})
message(STATUS "aoc_sanitize_tests: ${_aoc_sanitize_count} wire reader/codec tests (ctest -L sanitize)")

# ── Standalone public-core test suite (ctest -L standalone) ──────────────────
# Self-contained unit and link-check tests that require no retail design/, no captured packet fixtures,
# no PostgreSQL instance, and no private modules.
set(_aoc_standalone_candidates
    test_schema_migrations
    test_config_overlay
    test_items_tuning_layered
    test_session_token
    test_username_rules
    test_shop_handoff
    test_tether_loopback
    test_tether_proto_decode
    test_tether_sent_ring
    test_tether_session_handoff
    test_host_port
    test_money_tag
    test_relevancy_tiers
    test_tick_profile
    test_sport_fishing_extra_areas
    link_check_aoc_module_migrations
    link_check_aoc_postgres_connection
    link_check_aoc_client_mod
    link_check_aoc_drop_log
    link_check_aoc_telemetry
)
set(_aoc_standalone_tests "")
foreach(_aoc_test IN LISTS _aoc_standalone_candidates)
    if(TARGET ${_aoc_test})
        list(APPEND _aoc_standalone_tests ${_aoc_test})
        set_property(TEST ${_aoc_test} APPEND PROPERTY LABELS standalone)
    endif()
endforeach()
list(LENGTH _aoc_standalone_tests _aoc_standalone_count)
add_custom_target(aoc_standalone_tests DEPENDS ${_aoc_standalone_tests})
message(STATUS "aoc_standalone_tests: ${_aoc_standalone_count} standalone core tests (ctest -L standalone)")
