# caravans

The trade wagon (`Caravan_Base_C`) and what a player does with it: a stabled vehicle bought at the Caravan Master, launched,
driven, loaded with crates and turned in at a settlement.
Caravans share boats' `config/boats.json` `logout_despawn_ms` timer. After its owner logs out, a caravan stays attackable
until that timer expires, then returns to its original storage with its cargo and parts. Reconnecting cancels the timer.
Storage must confirm the move before the actor goes; an unknown transaction outcome blocks conflicting caravan writes.
Plan: docs/caravans.md. Wire format and rules: docs/caravans-actor.md, docs/caravans-rpcs.md, docs/caravans-rules.md,
docs/caravans-driving.md. Fixtures: tools/re/caravans/fixtures (the three wagon opens, the ride's blocks, the 774 moves of a
retail drive, the two conversions' blocks and the raft's ride, the five crate windows' blocks, the wagon's and the raft's Unstuck, and the Caravan Master's window,
purchase and launch, cut from the protocol observations).

## Lifted from another branch: do not edit here

Five files are NOT this feature's: they are the boats lane's (redac, `origin/fishing-and-harbours`), written there for the Harbor Master and found to say the
Caravan Master's wire too. **LIFTED from origin/fishing-and-harbours a552d6ec, byte for byte: do not edit here; a change goes to redac's branch (or both).**
`git hash-object <path>` equals `git rev-parse origin/fishing-and-harbours:<path>` for each (the commit that lifted them says the hashes). They stay under their own paths,
not under `features/caravans/`, so that the merge of that branch finds the same file where it put it:

**Merged with the boats lane (fishing and harbours, 2026-10-07):** the five files are one copy, shared by both lanes; the two `.cpp` files are
members of `aoc_stabled_vehicles` only, and `aoc_boats` links that library. A change to them is a change to both lanes' wire (test_stabled_vehicle_codecs and
test_boat_codecs hold them against each lane's captures).

- `src/protocol/emit/stabled_vehicle_window_codec.h` — StabledVehicleWindowCodec: 283 ClientShowStabledVehicleWindow, 510 ServerFetchStabledVehiclesAtNode and the
  window's 438 (header-only): `[1][i64 node][1][u2 type]`, 68 bits, type Caravan 1 or Boat 2
- `src/protocol/emit/boats/stabled_vehicle_codec.{h,cpp}` — StabledVehicleCodec: the list of vehicles (235), the launch (700), the purchase (752), 695, the pawn's
  157, 282 and the controller's CaravanLaunchNode (handle 24). Library **aoc_stabled_vehicles** (CMakeLists.txt), linked by aoc_caravans. On their branch the `.cpp` is a member
  of `aoc_boats`: when that branch merges they move the line (or take this library away) -- a file in two libraries is a duplicate-symbol link error, loudly.
  Their header still says the 752 is INFERRED: it is captured (both sessions of the purchase, 68 bits), and test_stabled_vehicle_codecs says so
- `src/protocol/emit/boats/deployable_codec.{h,cpp}` — DeployableCodec (**lifted by M7.4 slice 4**, blobs `8cb0e50f6669db852a331f5c14da006a195b1dac` and `1e02ab063b7c7a444f558ec5bf8d250606d11a73` of
  the same commit): the 286's item form, the 136 with a status, the pawn's 151 `ServerCancelDeployFromItem` and the deployable actor's property stream (`ADeployableActor` h1-26). A second member of
  **aoc_stabled_vehicles**, the same line to move at their merge. The caravans use its `spawn_deployable`, `cleanup_preview`, `actor_state` and the 151; its `read_place` (lenient: it stops at the
  DeployedTransform) is not used -- the 735 is read to its last bit by `CaravanConversionCodec::read_place_deployable`. Held against OUR captures by `test_caravan_deploy_codec`

Held against OUR captures by `src/tests/test_stabled_vehicle_codecs.cpp` (fixtures `master_window_lance_pkt48`, `purchase_{lance_pkt249,a_pkt242}` and
`launch_{lance_pkt116,a_pkt190}`): the two lanes read the same wire independently, which is the best check either has. What that test finds the lifted code does NOT do
as the capture does is written in its header (an empty 235 is the capture's two bits, not the lifted writer's eighteen).

- wire/caravan_open_codec.{h,cpp} — CaravanOpenCodec: the wagon's open from plain values (the export entries, SerializeNewActor and the twelve blocks) and the writers its sibling codecs share (`reference_of`, `write_one_guid`, `kBusyInteraction`, `kWorldBoundCm`); test_caravan_open_codec rebuilds the three retail opens bit for bit
- wire/caravan_ride_codec.{h,cpp} — CaravanRideCodec: getting on, driving and getting off (M7.2): the vehicle bar, the interactable's animation, the controller's attach, the rider's seat on a wagon's TrailerMesh or a raft's CharacterMesh0
- wire/caravan_conversion_codec.{h,cpp} — CaravanConversionCodec: a wagon becomes a raft and back (M7.7): the placement preview (286) and its clean-up (136), the readers of the player's placement (683 and the Unstuck's 735), the wagon's blocks of a conversion, `rotation_of_yaw`
- wire/caravan_unstuck_codec.{h,cpp} — CaravanUnstuckCodec: the wagon's Unstuck button (M7.7b): the montage, the use's confirmation, the cooldown and the jump, the preview, the relocation and the landing
- wire/caravan_deploy_codec.{h,cpp} — CaravanDeployCodec (M7.4 slice 4): what using the deploy item sends that the lifted DeployableCodec does not: the pile's open, DeployableFX, SpawnedVehicle, the item form of the 286
- wire/caravan_boost_codec.{h,cpp} — CaravanBoostCodec: the speed boost's changes of the wagon's two stat arrays and the ability's cooldown numbers (M7.7d)
- wire/caravan_cargo_codec.{h,cpp} — CaravanCargoCodec: the wagon's crate window (M7.3): the 195, the container's creation and class export, OwnerInfo's active storage, the pawn's 108, the 236 of a crate's move, the reader of the client's 177
- wire/caravan_collect_codec.{h,cpp} — CaravanCollectCodec: the wagon's Collect Cargo button (M7.3): the ability, the 234 list, the reader of the 990, the constants with their sources
- wire/caravan_turn_in_codec.{h,cpp} — CaravanTurnInCodec: the wagon's Turn In button (M7.6): bIsTurningIn, the interactable's Busy inputs, FadeStart, OwnerInfo's containers, the measured schedule (the 282 toast is StabledVehicleCodec's)
- data/basic_caravan.h — BasicCaravan: what a Basic caravan is (the record, the six parts, the stats, what the driver predicts with, the speed boost's numbers, the crate store's 3 x 1 grid), each value with where it comes from
- data/crate_store.h — CrateStore: a grid of crate instances by slot, kept whole so the crate that comes out is the one that went in; the vehicle's own (`StabledVehicle::crates`)
- data/commit_outcome.h — CommitOutcome: how a transaction on a vehicle's rows ended (done, healed, unresolved, why): the one answer of the persistence and of the sinks
- data/stabled_vehicle.{h,cpp} — StabledVehicle, StabledPart, ParkedAt and VehicleMint: a vehicle as a record on a character, the parts a purchase mints, `launch_node_of`, and `caravan_crate_dimensions` (data-driven `Caravan_CapacityWidth` x `Caravan_CapacityHeight` by effective Chassis/Carriage item type and quality via `CaravanPartStatLookup`, with static fallback)
- data/node_turn_in.{h,cpp} — NodeTurnIn and `find_node_turn_in` (M7.6): which nodes take a caravan back into the stable, how far from the node and from which level; loaded at runtime from `design/city-nodes.json` (fields synced from CacheDB.dbc by tools/re/caravans/gen_turn_in_nodes.py)
- data/node_deploy_radii.h — `caravan_node_deploy_radii()`: the caravans' share of the node table's VehicleDeployRadius (M7.4 slice 0), 40000 cm at every node of level 3 or above, in the boats lane's `VehicleDeployRadii` shape
- storage/stabled_vehicle_store.{h,cpp} — StabledVehicleStore (migration 49, docs/persistence.md "Stabled vehicles"): a character's vehicles and their parts and crates, and every row write -- purchase, launch, placement, park, delete, reset, crates, turn-in -- as the companion of an inventory save or one compare-and-set
- net/caravan_service.{h,cpp} — CaravanService and ICaravanSink: the wagons in the world and who is shown which: opens, rides, conversions, the boost, `!caravan tp`, the crate window, the Unstuck, turn-in, and the wagon made from a stored vehicle's record; GameServer's side is `CaravanRelay` and src/net/game_server/caravans.inl
- net/caravan_cargo.{h,cpp} — CaravanCargo: the crate window in retail's order, the answer to the 177, a crate's move between the back and the store, and `create_container`, the one routine that creates a crate container for the wagon and for the Caravan Master
- net/caravan_collect.{h,cpp} — CaravanCollect and ICaravanCollectSink (M7.3): the Collect Cargo button's rules, the list of the crates within reach and the 990 that stores one
- net/caravan_turn_in.{h,cpp} — CaravanTurnIn and ICaravanTurnInSink (M7.6): the Turn In button's rules, the countdown, the transaction asked first, and the owner's messages
- net/caravan_unstuck.{h,cpp} — CaravanUnstuck and UnstuckState: the Unstuck's rules and what its driver is sent (M7.7b)
- net/caravan_master.{h,cpp} — CaravanMaster and ICaravanMasterSink: the Caravan Master's window, the purchase, the launch and the reset (M7.4); GameServer's side is `CaravanMasterRelay` and src/net/game_server/caravan_master.inl
- net/caravan_deploy.{h,cpp} — CaravanDeploy and ICaravanDeploySink (M7.4 slice 4): using the deploy item: the preview, the placement, the construction pile and the wagon that is born from it
- net/caravan_restore.{h,cpp} — CaravanRestore: standing the world's vehicles again at a restart, retrying until the read answers
- net/caravan_drive.{h,cpp} — CaravanDrive: where a driven wagon is and which way it faces (the heading integrated from the moves' input bits at Caravan_TurnRate), and the speeds it was seen to go
- net/caravan_views.h — CaravanViews: one connection's wagon views, sent classes, exported raft hulls, stat keys, construction piles and crate containers; held by ClientState
- net/crate_packing.{h,cpp} — CratePacking and ICratePackingSink (M7.4 slice 5 part 2, "Pack Crates"): a crate dragged between a stabled caravan's container and the warehouse's crate tab or the character's back
- net/crate_back_move.{h,cpp} — CrateBackMove and ICrateBackPort: a crate between the back and a vehicle's store -- the rules, ONE transaction and the announcements -- as the wagon's window and the box both move it
- net/crate_rules.{h,cpp} — what a crate store allows, as functions of values: the grid, a free slot, a slot that holds the crate named, the crate on the back
- net/crate_move.h — CrateStored, CrateMoved, CrateBackChange and CrateWay: what a crate's move answers (CommitOutcome and the store and the back's change)
- net/caravan_placement.{h,cpp} — check_placement: what the server asks of the TargetTransform of the Convert's 683 and the Unstuck's 735
- net/caravan_util.{h,cpp} — seconds_of, seconds_between, wrapped_degrees and place_of, which the net layer's files shared copies of
- net/wagon_driver.h — WagonDriver: the character a call on a wagon is for, as Collect Cargo and Turn In see it

Each file's header says what it does, what holds it (its test) and what it leaves out; docs/caravans.md is the plan and the "as built" record.
