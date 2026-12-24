// Included in GameServer::gm_commands: same GM authorization as other
// commands. A node's level, read or changed (protocol notes);
// NodeLevelService (features/nodes/net/node_level_service.h) runs it.

// A node by name, resolved the way !nodelevel resolves it (CityNodeCatalog::
// matching, protocol notes), replying (and returning nullopt) on no
// match or on a fragment several nodes hold. Returned by value: the match's
// record does not outlive the call that made it.
const auto one_node = [this](const ChatCommandInvocation& in,
                             const std::string& name) -> std::optional<aoc::world::CityNodeRecord> {
    const auto match = city_node_catalog().matching("Verra_World_Master", name);
    if (match.found) return *match.found;
    if (match.candidates.empty()) in.reply("No node named \"" + name + "\"");
    else in.reply(std::to_string(match.candidates.size()) + " nodes match \"" + name + "\"; be more specific");
    return std::nullopt;
};
// A node's own display name (CityNodeRecord::label), as NodeLevelService::command's own label.
const auto node_label_of = [](const aoc::world::CityNodeRecord& record) { return record.label(); };
// The node a GM means by naming none (`!nodeinfo`, `!nodeplot 3`, `!nodebuild`): the one whose centre is nearest
// where the sender stands, within the distance its town is shown from (NodeLayoutReplicators::kNetCullDistanceCm);
// null when none is that near. By value into the handlers; `cs` is the connection's own long-lived ClientState.
const auto node_here = [this, &cs]() -> const aoc::world::CityNodeRecord* {
    const auto& where = cs.position_current ? cs.position_current : cs.position_last_saved;
    if (!where) return nullptr;
    return city_node_catalog().record(city_node_catalog().nearest(
        aoc::net::world_state::NodeLevelService::kMap, (*where)[0], (*where)[1],
        aoc::net::NodeLayoutReplicators::kNetCullDistanceCm));
};
table.add({"!nodelevel", "<node…|all> [0-6|name] [force]", "shows or sets a settlement's level, or every node's",
    [this](const ChatCommandInvocation& in, const ChatCommandTable&) { in.reply(node_levels_.command(in)); }});
table.add({"!nodeinfo", "[node…]", "shows a settlement's level, experience, citizens, mayor and each plot (# for !nodeplot)",
    [this, node_here](const ChatCommandInvocation& in, const ChatCommandTable&) {
        const auto* here = node_here();
        for (const auto& line : node_levels_.info_command(in, here ? here->label() : std::string{}).lines)
            in.reply(line);
    }});
table.add_dev_command({"!nodexp", "<node…> [amount]", "shows a settlement's experience, or adds to it as an action's grant would",
    [this](const ChatCommandInvocation& in, const ChatCommandTable&) { in.reply(node_levels_.experience_command(in)); }},
    dev_tools_enabled);
// Retail's vassalship (protocol notes "Vassalship"): who stands under whom, and the siege that frees them.
table.add({"!nodevassals", "[node…]", "shows a settlement's parent, vassals and region and why it waits at 100%, or every region",
    [this](const ChatCommandInvocation& in, const ChatCommandTable&) {
        for (const auto& line : node_levels_.vassals_command(in).lines) in.reply(line);
    }});
// No node war exists yet: this stands in for a siege won against the node (NodeLevelService::siege_won).
table.add({"!nodesiege", "<node…>", "a siege won against a settlement: frees its vassals and frees it from its parent",
    [this, name](const ChatCommandInvocation& in, const ChatCommandTable&) {
        const auto reply = node_levels_.siege_command(in);
        if (!in.empty()) spdlog::info("[GM] {} wins a siege with !nodesiege {}: {}", name, in.join(), reply);
        in.reply(reply);
    }});
// Node wars (features/wars, docs/node-wars.md): the GM's view and hand on NodeWarService. A declaration spends the
// declaring node's charge as a mayor's does; "advance" moves a war to its next phase (out of the hour's prelude at once).
table.add({"!nodewar", "[list | declare <node…> vs <node…> | advance|end|surrender <node…|war guid> | score <node…> <points>]",
    "shows the running node wars, or declares Territory Control, moves a war on, ends it, surrenders it or gives a side points",
    [this, name, one_node](const ChatCommandInvocation& in, const ChatCommandTable&) {
        if (!node_wars_ || !war_catalog_) return in.reply("Node wars are not running on this server");
        const auto& book = node_wars_->book();
        const std::string verb = in.empty() ? "list" : in.arguments[0];
        const std::string by = "GM " + name;
        if (verb == "list") {
            size_t shown = 0;
            for (const auto& war : book.wars())
                if (war.active()) {
                    in.reply(node_wars_->describe(war));
                    ++shown;
                }
            if (!shown) in.reply("No node war is running");
            return;
        }
        // A war by its guid, or the one running war of a named node.
        const auto war_of = [&](const std::string& text) -> const aoc::wars::NodeWar* {
            if (const auto guid = aoc::wars::parse_war_guid(text)) {
                const auto* war = book.find(*guid);
                if (!war || !war->active()) in.reply("No running war has the guid " + text);
                return war && war->active() ? war : nullptr;
            }
            const auto node = one_node(in, text);
            if (!node) return nullptr;
            const auto wars = book.active_of(node->guid);
            if (wars.empty()) in.reply(node->label() + " is at war with no node");
            else if (wars.size() > 1) in.reply(node->label() + " is in " + std::to_string(wars.size()) + " wars: name one by its guid (!nodewar)");
            return wars.size() == 1 ? wars.front() : nullptr;
        };
        const auto said = [&](const aoc::wars::NodeWarService::Result& result) {
            if (!result.refused.empty()) return in.reply("Refused: " + result.refused);
            if (result.war) in.reply(node_wars_->describe(*result.war));
        };
        if (verb == "declare") {
            size_t vs = 0;
            for (size_t i = 1; i < in.size(); ++i)
                if (in.arguments[i] == "vs") vs = i;
            if (vs < 2 || vs + 1 >= in.size()) return in.reply("Usage: !nodewar declare <node…> vs <node…>");
            const auto declaring = one_node(in, in.join(1, vs));
            const auto target = declaring ? one_node(in, in.join(vs + 1)) : std::nullopt;
            if (!declaring || !target) return;
            const auto* record = war_catalog_->war_named("GLB_WAR_EVT_TerritoryControl");
            if (!record) return in.reply("design/wars.json has no Territory Control");
            return said(node_wars_->declare(record->id, declaring->guid, target->guid, by));
        }
        if (verb == "advance" || verb == "end" || verb == "surrender") {
            if (in.size() < 2) return in.reply("Usage: !nodewar " + verb + " <node…|war guid>");
            const auto* war = war_of(in.join(1));
            if (!war) return;
            const auto guid = war->guid;
            if (verb == "advance") return said(node_wars_->gm_advance(guid, by));
            if (verb == "end") return said(node_wars_->gm_end(guid, by));
            // Surrender: the named node gives up; named by guid, the target side does.
            const auto node = aoc::wars::parse_war_guid(in.join(1)) ? std::nullopt : one_node(in, in.join(1));
            return said(node_wars_->surrender(guid, node && war->side_of(node->guid) ? node->guid : war->target, by));
        }
        if (verb == "score") {
            int points = 0;
            try {
                points = in.size() >= 3 ? std::stoi(in.arguments.back()) : 0;
            } catch (const std::exception&) {
                points = 0;
            }
            if (points <= 0) return in.reply("Usage: !nodewar score <node…> <points>");
            const auto node = one_node(in, in.join(1, in.size() - 1));
            if (!node) return;
            const auto* war = war_of(in.join(1, in.size() - 1));
            if (!war) return;
            return said(node_wars_->gm_score(war->guid, *war->side_of(node->guid), points, by));
        }
        in.reply("Usage: !nodewar [list | declare <node…> vs <node…> | advance|end|surrender <node…> | score <node…> <points>]");
    }});
// This character's own MayorNode/CitizenNodeGuid pair
// (protocol notes, "The mayor gate"): the client's IsMayor()
// is true only when the two agree and are nonzero, so a write here always
// carries both together, never one alone.
table.add({"!mayor", "[<node…>|off]", "shows, sets or clears this character's mayor/citizen node",
    // one_node/node_label_of by value, not by reference: both are gm_commands'
    // own stack locals (defined above), and gm_commands returns this table
    // by value before any command in it runs (game_server_console.inl,
    // handle_chat_message) -- a `&` capture here is a stack-use-after-return
    // the moment this handler is invoked. `id` and `name` are unaffected
    // (already copies).
    [this, id, name, one_node, node_label_of](
            const ChatCommandInvocation& in, const ChatCommandTable&) {
        const auto node_label = [this, &node_label_of](int64_t guid) {
            const auto* record = city_node_catalog().record(guid);
            return record ? node_label_of(*record) : fmt::format("{:#x}", guid);
        };
        if (in.empty()) {
            const auto& roles = stored_.node_roles(id);
            if (!roles.citizen) return in.reply("Not a citizen or mayor of any node");
            return in.reply("Citizen and mayor of " + node_label(roles.citizen));
        }
        // The write itself -- the stored row, the connection, the node table -- is NodeMayorService's, the same one
        // `!setmayor` runs for any character (features/nodes/net/node_mayor_service.h).
        const bool off = in.size() == 1 && in.arguments[0] == "off";
        std::optional<aoc::world::CityNodeRecord> found;
        if (!off) {
            found = one_node(in, in.join(0));
            if (!found) return;
        }
        for (const auto& line : node_mayors_.appoint({id, name}, found ? &*found : nullptr, true).lines) in.reply(line);
    }});
// A word in lower case, for the two commands below that look for a keyword.
const auto lowered = [](std::string word) {
    for (auto& c : word) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return word;
};
// `!plot`'s whole run for one node, shared with `!nodeplot` below, which only
// names the node instead of reading the sender's mayor node. By value into
// both handlers, for the reason `!mayor` gives above.
const auto run_plot = [this, &cs, client_key](const ChatCommandInvocation& in, int64_t node,
                                              const std::vector<std::string>& arguments) {
    // level_if_loaded(), not a load: a chat command
    // runs on the receive thread same as the building RPCs
    // (review finding #2, round 2, feature/mayor-buildings).
    const auto outcome = node_plot_commands_->command(node, node_levels_.level_if_loaded(node), arguments,
                                                      static_cast<int64_t>(synchronized_seconds()));
    // The client asks for the progress (527 -> 216) only after the 123 feed, as after a delivery.
    if (outcome.fed && construction_delivery_)
        construction_delivery_->send_feed(cs, client_key, outcome.fed->node, outcome.fed->plot,
                                          outcome.fed->building, outcome.fed->item);
    in.reply(outcome.text);
};
// One plot of this character's own mayor node, shown or changed directly
// (features/plots/net/node_plots.h, protocol notes "Plot
// model") -- the same transitions 751/749/441 make, plus states a GM needs
// that no retail RPC reaches. All parsing (which word names the plot,
// empty/building/exp) is NodePlotCommands::command's own; this is the mayor-node
// lookup; NodePlots' listeners do the reopen.
table.add({"!plot", "<plot…> [empty|[<building…>] [0-7|operational|construction]|exp <expansion…> [0-10]|contribute <item> [n]]",
          "shows or sets one of this character's mayor node's plots",
          [this, id, run_plot](const ChatCommandInvocation& in, const ChatCommandTable&) {
              if (in.empty()) return in.reply("Which plot? e.g. !plot Plot_18_Service Smithy");
              if (!node_plots_) return in.reply("Node plots are not available (replay/relay mode)");
              // No "not a mayor" check here: NodePlotCommands::command already
              // refuses a 0 or unresolvable node with its own reply text.
              run_plot(in, stored_.node_roles(id).mayor, in.arguments);
          }});
// `!plot` for any node, named first: the node is every word before the plot
// word -- the first one containing "plot" (every plot name does, no node name
// does) or the plot's number from `!nodeinfo` (`3`, `#3`; no node name is
// one) -- the rest is `!plot`'s own grammar. No node words: the node the
// sender stands at (node_here). No mayor needed.
table.add({"!nodeplot", "[node…] <plot…|#n> [empty|[<building…>] [0-7|operational|construction]|exp <expansion…> [0-10]|contribute <item> [n]]",
          "shows or sets one plot of any node (the one you stand at when none is named)",
          [this, one_node, node_here, run_plot, lowered](const ChatCommandInvocation& in, const ChatCommandTable&) {
              if (!node_plots_) return in.reply("Node plots are not available (replay/relay mode)");
              const auto& words = in.arguments;
              const auto plot_word = std::find_if(words.begin(), words.end(), [&lowered](const std::string& word) {
                  if (lowered(word).find("plot") != std::string::npos) return true;
                  const auto digits = word.substr(word.rfind('#', 0) == 0 ? 1 : 0);
                  return !digits.empty() && std::all_of(digits.begin(), digits.end(),
                                                        [](unsigned char c) { return std::isdigit(c) != 0; });
              });
              if (plot_word == words.end())
                  return in.reply("Which plot? e.g. !nodeplot 3 Smithy, or !nodeplot Winstead Plot_18_Service Smithy "
                                  "(!nodeinfo lists the plots)");
              const auto node_words = static_cast<size_t>(plot_word - words.begin());
              int64_t node = 0;
              if (node_words) {
                  const auto found = one_node(in, in.join(0, node_words));
                  if (!found) return;
                  node = found->guid;
              } else if (const auto* here = node_here()) {
                  node = here->guid;
              } else {
                  return in.reply("Which node? You stand at none; e.g. !nodeplot Winstead 3 Smithy");
              }
              run_plot(in, node, std::vector<std::string>(plot_word, words.end()));
          }});
// Every plot of a node's current level at once (NodePlotCommands::build_command):
// the finished town, the town under construction, back to its design default, or
// its eight Artisan buildings (the Journeyman benches) once each.
// No node words: the node the sender stands at (node_here).
table.add({"!nodebuild", "[node…] [operational|construction|empty|stations]",
          "sets every plot of a node's current level to its building, finished or under construction, or back to "
          "default; stations: the eight crafting buildings once each",
          [this, one_node, node_here, lowered](const ChatCommandInvocation& in, const ChatCommandTable&) {
              if (!node_plots_) return in.reply("Node plots are not available (replay/relay mode)");
              size_t node_words = in.size();
              std::string form;
              if (node_words) {
                  const auto last = lowered(in.arguments.back());
                  if (last == "operational" || last == "construction" || last == "empty" || last == "stations") {
                      form = last;
                      --node_words;
                  }
              }
              std::optional<aoc::world::CityNodeRecord> found;
              if (node_words) {
                  found = one_node(in, in.join(0, node_words));
                  if (!found) return;
              } else if (const auto* here = node_here()) {
                  found = *here;
              } else {
                  return in.reply("Which node? You stand at none; e.g. !nodebuild Winstead operational");
              }
              in.reply(node_plot_commands_->build_command(found->guid, node_levels_.level_if_loaded(found->guid), form,
                                                          static_cast<int64_t>(synchronized_seconds())).text);
          }});
// A node's own commodity stockpile and copper (features/plots/net/node_plots.h,
// protocol notes "Buildings tab") -- the same store a 751
// purchase debits, shown or set directly for this character's own mayor
// node. No plot involved, so unlike `!plot` a change here never reopens the
// node's NodeLayoutReplicator view.
table.add({"!nodeinv", "[show|copper <n>|[commodity] <name|0xid> <n>|fund]",
          "shows or sets this character's mayor node's commodity stockpile and copper",
          [this, id](const ChatCommandInvocation& in, const ChatCommandTable&) {
              if (!node_plots_) return in.reply("Node plots are not available (replay/relay mode)");
              const auto mayor = stored_.node_roles(id).mayor;
              const auto outcome =
                  node_plot_commands_->inventory_command(mayor, node_levels_.level_if_loaded(mayor), in.arguments, id);
              in.reply(outcome.text);
          }});
// A node's treasury by gold, as one delta against the stored balance (NodePlotCommands::gold_command): the last word is
// the number, no node name is one. Registered with table.add: it must exist on prod, like `!givegold`.
table.add({"!nodegold", "<node…> <gold>", "adds gold to a settlement's treasury (a minus takes it); the node is named, not stood at",
          [this, id, name, one_node](const ChatCommandInvocation& in, const ChatCommandTable&) {
              if (!node_plots_) return in.reply("Node plots are not available (replay/relay mode)");
              if (in.size() < 2) return in.reply("Usage: !nodegold <node…> <gold>, e.g. !nodegold Joeva 50 or !nodegold Joeva -5");
              const auto found = one_node(in, in.join(0, in.size() - 1));
              if (!found) return;
              const auto outcome = node_plot_commands_->gold_command(found->guid, in.arguments.back(), id);
              in.reply(outcome.text);
              // The audit trail of a treasury change names the GM, as `!givegold` does.
              if (outcome.changed) spdlog::info("[GM] {} sets the treasury of {} with !nodegold: {}", name, found->label(), outcome.text);
          }});
// Node Resource Generation (world::SettlementGeneration, docs/settlement-building-boons.md "Node Resource Generation"): the
// schedule, what a node's standing buildings give each generation and what its stockpile holds of it; `pay` gives one generation
// now, outside the schedule. No node words: the node the sender stands at, else its own mayor node. Registered with table.add,
// like `!nodegold`: a tester on the live server needs it.
table.add({"!nodegen", "[node…|all] [pay]",
           "shows a settlement's Node Resource Generation (what its buildings give each generation, the next one), or pays one now",
          [this, id, name, one_node, node_here, lowered](const ChatCommandInvocation& in, const ChatCommandTable&) {
              if (!node_plots_) return in.reply("Node plots are not available (replay/relay mode)");
              if (!settlement_generation_)
                  return in.reply("Node Resource Generation is off (config/nodes.json building_resource_seconds 0, or "
                                  "design/building-node-mods.json did not load)");
              auto& generation = *settlement_generation_;
              size_t node_words = in.size();
              const bool pay = node_words && lowered(in.arguments.back()) == "pay";
              if (pay) --node_words;
              const bool all = node_words == 1 && lowered(in.arguments.front()) == "all";
              std::vector<aoc::world::CityNodeRecord> nodes;
              if (all) {
                  for (const auto guid : city_node_catalog().keys_on_map(aoc::net::world_state::NodeLevelService::kMap))
                      if (const auto* record = city_node_catalog().record(guid)) nodes.push_back(*record);
              } else if (node_words) {
                  const auto found = one_node(in, in.join(0, node_words));
                  if (!found) return;
                  nodes.push_back(*found);
              } else if (const auto* here = node_here()) {
                  nodes.push_back(*here);
              } else if (const auto* mine = city_node_catalog().record(stored_.node_roles(id).mayor)) {
                  nodes.push_back(*mine);
              } else {
                  return in.reply("Which node? You stand at none and are no mayor; e.g. !nodegen Kal Torhum");
              }
              in.reply(generation.schedule_text(synchronized_seconds()));
              size_t shown = 0;
              for (const auto& node : nodes) {
                  if (all && generation.sources(settlement_plots(node.guid)).empty()) continue;
                  ++shown;
                  if (pay)
                      in.reply(node.label() + ": " + generation.payout_text(generation.pay(node.guid, "!nodegen pay by " + name)));
                  else
                      in.reply(generation.node_text(node.guid, node.label(), node_plots_->current_inventory(node.guid).items));
              }
              if (all && !shown) in.reply("No node holds an Operational building that generates");
          }});
// Any character, online or not, citizen and mayor of a node (or neither), by name -- `!mayor` is the sender's own.
// Registered with table.add: the live operator needs it on prod.
table.add({"!setmayor", "<player> <node…|off>", "makes a character, online or not, citizen and mayor of a settlement, or clears it; quote a name with spaces",
          [this, name, one_node](const ChatCommandInvocation& in, const ChatCommandTable&) {
              if (in.size() < 2) return in.reply("Usage: !setmayor <player> <node…|off>, e.g. !setmayor Ann Joeva or !setmayor \"Ann Lee\" off");
              const bool off = in.size() == 2 && in.arguments[1] == "off";
              std::optional<aoc::world::CityNodeRecord> found;
              if (!off) {
                  found = one_node(in, in.join(1));
                  if (!found) return;
              }
              const auto answer = node_mayors_.appoint_named(in.arguments[0], found ? &*found : nullptr);
              for (const auto& line : answer.lines) in.reply(line);
              if (answer.ok) spdlog::info("[GM] {} appoints with !setmayor: {}", name, answer.lines.front());
          }});
// This character's reputation with a node (protocol notes "NodeToPlayerReputation"), shown or set: the citizenship
// ranks' perks -- the settlement cloaks, the commodity certificates' upper rarities (docs/trading.md) -- are gated on it, and
// nothing but play changes it. A set is ONE grant of the difference, in a transaction of its own, the way a crate delivery's
// grant is stored (NodeReputationStore::add, clamped to 0..100000); memory takes it after the commit, and the Settlement window
// gets the new standing (OwnerInfo NodeToPlayerReputation). The node is named, or the one you stand at. Registered with
// table.add, like `!nodegold`: a tester on the live server needs it to reach Liege and Aristocrat.
table.add({"!noderep", "[<node…>] [amount]",
           "shows or sets this character's reputation with a settlement (Commoner 10000, Liege 30000, Noble 60000, Aristocrat 100000)",
          [this, &cs, id, name, client_key, one_node, node_here](const ChatCommandInvocation& in, const ChatCommandTable&) {
              // The last word, when it is a whole number, is the amount (no node name is one), up to the store's 100000.
              std::optional<float> amount;
              size_t node_words = in.size();
              if (const auto number = in.empty() ? std::nullopt : in.number(in.size() - 1)) {
                  amount = std::min(static_cast<float>(*number), aoc::storage::pg::NodeReputationStore::kMaxReputation);
                  --node_words;
              }
              std::optional<aoc::world::CityNodeRecord> found;
              if (node_words) {
                  found = one_node(in, in.join(0, node_words));
                  if (!found) return;
              } else if (const auto* here = node_here()) {
                  found = *here;
              } else {
                  return in.reply("Which node? You stand at none; e.g. !noderep Kal Torhum 30000");
              }
              const int64_t node = found->guid;
              const auto standing = [&] {
                  static constexpr std::array<const char*, 5> kRanks{"Peasant", "Commoner", "Liege", "Noble", "Aristocrat"};
                  return fmt::format("{}: {:.0f} reputation, {}, {}", found->label(), node_reputations_.amount(id, node),
                                     kRanks[std::min<size_t>(node_reputations_.rank(id, node), kRanks.size() - 1)],
                                     node_citizen_of(id, node) ? "a citizen" : "not a citizen (!mayor <node> makes you one)");
              };
              if (!amount) return in.reply(standing());
              const float delta = *amount - node_reputations_.amount(id, node);
              if (delta != 0.0f) {
                  try {
                      auto session = config_.require_database().session();
                      aoc::storage::pg::Transaction transaction(session);
                      node_reputations_.grant(id, node, delta)(session);
                      transaction.commit();
                  } catch (const std::exception& ex) {
                      spdlog::warn("[GM] {}'s reputation with {} was not stored: {}", name, found->label(), ex.what());
                      return in.reply("Not stored: " + std::string(ex.what()));
                  }
                  node_reputations_.committed(id, node);
                  if (const auto now = character_states_.snapshot(client_key)) replicate_reputation(cs, cs.addr, client_key, *now);
              }
              in.reply(standing());
              spdlog::info("[GM] {} sets their reputation with {} with !noderep: {}", name, found->label(), standing());
          }});
// A settlement's mayoral election (docs/mayor-elections.md, elections.inl): shown -- retail's GM RPC 595
// ServerGMGetMayorVoteData -- or a phase forced, ending in [seconds] or its own length -- 651
// ServerGMSetElectionStateAndDuration. The node is every word before the phase. Registered with table.add: the live
// operator may need to open an election by hand.
table.add({"!election", "<node…> [awaiting|registration|voting|results|post] [seconds]",
           "shows a settlement's mayoral election, or forces its phase for [seconds] (else the phase's own length)",
          [this, name, one_node, lowered](const ChatCommandInvocation& in, const ChatCommandTable&) {
              if (!mayor_elections_) return in.reply("Mayoral elections are off (config/elections.json, or replay/relay mode)");
              if (in.empty()) return in.reply("Usage: !election <node…> [awaiting|registration|voting|results|post] [seconds], e.g. !election Joeva voting 300");
              using aoc::elections::MayorElectionState;
              size_t words = in.size();
              std::optional<int64_t> seconds;
              const auto& last = in.arguments.back();
              if (words >= 2 && !last.empty() && last.size() <= 9 &&
                  std::all_of(last.begin(), last.end(), [](unsigned char c) { return std::isdigit(c) != 0; })) {
                  seconds = std::stoll(last);
                  --words;
              }
              static const std::map<std::string, MayorElectionState> kPhases{
                  {"awaiting", MayorElectionState::AwaitingFirstElection},
                  {"registration", MayorElectionState::RegistrationPeriod},
                  {"voting", MayorElectionState::ActiveElection},
                  {"results", MayorElectionState::AwaitingElectionResults},
                  {"post", MayorElectionState::PostElection}};
              std::optional<MayorElectionState> phase;
              if (words >= 2)
                  if (const auto it = kPhases.find(lowered(in.arguments[words - 1])); it != kPhases.end()) {
                      phase = it->second;
                      --words;
                  }
              if (seconds && !phase) return in.reply("Name the phase before the seconds, e.g. !election Joeva voting 300");
              const auto found = one_node(in, in.join(0, words));
              if (!found) return;
              const auto answer = phase ? mayor_elections_->force(found->guid, *phase, seconds) : mayor_elections_->describe(found->guid);
              for (const auto& line : answer.lines) in.reply(line);
              if (phase && answer.ok) spdlog::info("[GM] {} forces the election of {} with !election: {}", name, found->label(), answer.lines.front());
          }});
// A character, online or not, registered as a candidate in a settlement's running election, or withdrawn (off) -- retail's
// GM RPC 654 ServerGMSetMayorCandidate. It must be a citizen of the node; one candidate per account.
table.add_dev_command({"!candidate", "<player> <node…> [off]",
                       "registers a character, online or not, as a candidate in a settlement's mayoral election (off: withdraws it)",
    [this, name, one_node](const ChatCommandInvocation& in, const ChatCommandTable&) {
        if (!mayor_elections_) return in.reply("Mayoral elections are off (config/elections.json, or replay/relay mode)");
        const bool off = in.size() >= 3 && in.arguments.back() == "off";
        if (in.size() < 2 || (off && in.size() < 3)) return in.reply("Usage: !candidate <player> <node…> [off], e.g. !candidate Ann Joeva");
        const auto found = one_node(in, in.join(1, off ? in.size() - 1 : in.size()));
        if (!found) return;
        aoc::net::CommandAnswer answer;
        const auto who = election_character_named(in.arguments[0], answer);
        if (who) answer = mayor_elections_->gm_candidate(*who, found->guid, off);
        for (const auto& line : answer.lines) in.reply(line);
        if (answer.ok) spdlog::info("[GM] {} with !candidate: {}", name, answer.lines.front());
    }}, dev_tools_enabled);
// A character's mayoral ballot, by the candidates' names best first, as if it had voted (763) -- retail's GM RPC 621
// ServerGMRankedChoiceVoteForMayor. The account's rule is a vote's: its own earlier ballot is replaced, another character's refuses it.
table.add_dev_command({"!ballot", "<player> <candidate>[;<candidate>[;<candidate>]]",
                       "casts a character's mayoral ballot in its settlement's running vote, as if it had voted; quote names with spaces",
    [this, name](const ChatCommandInvocation& in, const ChatCommandTable&) {
        if (!mayor_elections_) return in.reply("Mayoral elections are off (config/elections.json, or replay/relay mode)");
        if (in.size() < 2) return in.reply("Usage: !ballot <player> <candidate>[;<candidate>…], e.g. !ballot Ann Bob;Cid");
        std::vector<std::string> ranked;
        const auto list = in.join(1);
        for (size_t from = 0; from <= list.size();) {
            const auto end = std::min(list.find(';', from), list.size());
            auto word = list.substr(from, end - from);
            while (!word.empty() && word.front() == ' ') word.erase(word.begin());
            while (!word.empty() && word.back() == ' ') word.pop_back();
            if (!word.empty()) ranked.push_back(word);
            from = end + 1;
        }
        aoc::net::CommandAnswer answer;
        const auto who = election_character_named(in.arguments[0], answer);
        if (who) answer = mayor_elections_->gm_ballot(*who, ranked);
        for (const auto& line : answer.lines) in.reply(line);
        if (answer.ok) spdlog::info("[GM] {} with !ballot: {}", name, answer.lines.back());
    }}, dev_tools_enabled);
// A settlement's mayoral commissions, the ones its Mayoral Commission Board lists (C3, docs/mayor-commissions.md): listed,
// started without the treasury as retail's own GM call ServerGMAddAndStartMayoralCommission (546) starts them, or brought to
// their count (`done`) as ServerGMAddParticipationCompletionToMayoralCommission (555) for all instances would, or given one war
// token alone (`wartoken`) as ServerGMGrantNodeWarToken (604) gives one. The last word is `all`, `go`, `done`, `wartoken` or a
// commission, unless the words are one whole node name; with no node, the one nearest where the sender stands.
table.add({"!mayorcom", "[<node…>] [all|go|done|wartoken|<commission>]",
           "lists a settlement's mayoral commissions, starts one of its pool (all: every free slot) with no treasury debit, "
           "(done) brings every one running there to its count, as its last completion would, (wartoken) gives the node one "
           "Territory Control war token and nothing else, or (go) moves you in front of its Mayoral board",
          [this, name, one_node, node_here, client_key](const ChatCommandInvocation& in, const ChatCommandTable&) {
              std::optional<aoc::world::CityNodeRecord> found;
              std::string verb;
              const auto here = [&]() -> bool {
                  if (const auto* nearest = node_here()) found = *nearest;  // not `near`: windef.h defines it away
                  else in.reply("No settlement is near enough; name one, e.g. !mayorcom Vhalgadim all");
                  return found.has_value();
              };
              const auto* whole = in.empty() ? nullptr : city_node_catalog().matching("Verra_World_Master", in.join()).found;
              if (in.empty()) {
                  if (!here()) return;
              } else if (whole && aoc::world::crafting_word(in.arguments.back()) != "all" &&
                         aoc::world::crafting_word(in.arguments.back()) != "go" &&
                         aoc::world::crafting_word(in.arguments.back()) != "done" &&
                         aoc::world::crafting_word(in.arguments.back()) != "wartoken") {
                  found = *whole;
              } else {
                  verb = in.arguments.back();
                  if (in.size() == 1) {
                      if (!here()) return;
                  } else {
                      found = one_node(in, in.join(0, in.size() - 1));
                      if (!found) return;
                  }
              }
              // go: 2.5 m in front of the node's Mayoral board and 1 m up, facing it, as !goboard places one in front of a C5
              // board -- inside the board's 380 cm, so F opens it once it has opened for you.
              if (aoc::world::crafting_word(verb) == "go") {
                  if (!plot_actors_) return in.reply("Node plots are not available (replay/relay mode)");
                  for (const auto& board : plot_actors_->boards_at(found->guid)) {
                      if (!board.class_path.ends_with(".CommissionBoard_NodeMayoral_C")) continue;
                      constexpr double kPi = 3.14159265358979323846;
                      const double yaw = board.yaw_deg * kPi / 180.0;
                      const double x = board.at[0] + 250.0 * std::cos(yaw), y = board.at[1] + 250.0 * std::sin(yaw),
                                   z = board.at[2] + 100.0;
                      if (const auto refused = teleport_player(client_key, x, y, z, std::fmod(board.yaw_deg + 180.0 + 360.0, 360.0)))
                          return in.reply(*refused);
                      spdlog::info("[GM] {} !mayorcom {} go: to its Mayoral board at ({:.1f}, {:.1f}, {:.1f})", name,
                                   found->label(), board.at[0], board.at[1], board.at[2]);
                      return in.reply(fmt::format("To {}'s Mayoral board at ({:.0f}, {:.0f}, {:.0f}): 2.5 m in front of it and 1 m "
                                                  "up; F opens it", found->label(), board.at[0], board.at[1], board.at[2]));
                  }
                  return in.reply(found->label() + " has no Mayoral board standing: it stands at Village (3) and Town (4) "
                                  "(retail's), e.g. !nodelevel " + found->label() + " 4");
              }
              const auto lines = mayoral_command(found->guid, found->label(), verb);
              for (const auto& line : lines) in.reply(line);
              if (!verb.empty()) spdlog::info("[GM] {} !mayorcom {} {}: {}", name, found->label(), verb, lines.front());
          }});
table.add({"!relic", "[list|where|rush|deposit|give|spawn|activate|deactivate|slots|clear] [node...] [relic|slot]",
           "inspects or manages a node's Reliquary (deposit from back, give, spawn on back, rush world rallies, activate/deactivate, slots, clear)",
          [this, &cs, id, name, client_key, one_node, node_here, lowered](const ChatCommandInvocation& in, const ChatCommandTable&) {
              if (!node_relics_) return in.reply("Node relics are not available");
              const auto& cat = node_relics_->catalog();
              if (!in.empty() && lowered(in.arguments[0]) == "rush") {
                  const size_t rushed = relic_world_spawns_.rush_all(std::chrono::steady_clock::now());
                  if (rushed == 0) return in.reply("No world relic rallies are pending.");
                  tick_relic_world_spawns();
                  spdlog::info("[GM] {} rushes {} pending world relic rally/rallies with !relic rush", name, rushed);
                  return in.reply(fmt::format("Spawned {} pending world relic(s) onto the ground.", rushed));
              }
              // Where a caravan can deliver a relic right now: every node that takes caravans at the level it is,
              // under the higher of its own caravan minimum and the relic's (find_relic_caravan_destination's rule).
              if (!in.empty() && lowered(in.arguments[0]) == "where") {
                  const auto minimum = cat.defaults().min_node_level;
                  std::vector<std::string> open, closed;
                  for (const auto& node : caravan_turn_in_nodes()) {
                      if (!node.takes_caravans) continue;
                      const int needed = std::max<int>(node.minimum_level, minimum);
                      const auto level = node.level ? aoc::world::node_level_name(*node.level) : std::string("unknown");
                      (node.level && *node.level >= needed ? open : closed)
                          .push_back(node.name + " (" + level + ")");
                  }
                  const auto joined = [](const std::vector<std::string>& names) {
                      std::string out;
                      for (const auto& one : names) out += (out.empty() ? "" : ", ") + one;
                      return out;
                  };
                  in.reply(open.empty() ? std::string("No node can take a relic now: a caravan delivers to a Village or up")
                                        : "A caravan can deliver a relic to: " + joined(open));
                  if (!closed.empty())
                      in.reply(std::to_string(closed.size()) + " more take caravans once they reach Village: " +
                               joined(closed));
                  const auto now = std::chrono::steady_clock::now();
                  for (const auto& rally : relic_world_spawns_.pending()) {
                      const auto rem_s = std::max<int64_t>(
                          0, std::chrono::duration_cast<std::chrono::seconds>(rally.spawns_at - now).count());
                      const auto title = aoc::net::RelicWorldSpawns::event_title(
                          rally.display_name.empty() ? rally.relic_name : rally.display_name);
                      in.reply(fmt::format("Pending rally: {} in {} ({}:{:02d} left, {:.0f}, {:.0f}, {:.0f})",
                                           title,
                                           rally.zone_label.empty() ? std::string("the wilds") : rally.zone_label,
                                           rem_s / 60, rem_s % 60, rally.x_cm, rally.y_cm, rally.z_cm));
                  }
                  for (const auto& [serial, ground] : relic_world_spawns_.ground()) {
                      const auto title = aoc::net::RelicWorldSpawns::event_title(
                          ground.display_name.empty() ? ground.relic_name : ground.display_name);
                      in.reply(fmt::format("Ground relic: {} (crate #{}) in {} ({:.0f}, {:.0f}, {:.0f})",
                                           title, serial,
                                           ground.zone_label.empty() ? std::string("the wilds") : ground.zone_label,
                                           ground.x_cm, ground.y_cm, ground.z_cm));
                  }
                  return;
              }
              const auto find_relic_def = [&](const std::string& query) -> const aoc::world::NodeRelicDefinition* {
                  const std::string q = lowered(query);
                  if (q.rfind("0x", 0) == 0) {
                      try {
                          const uint64_t val = std::stoull(q, nullptr, 16);
                          if (const auto* d = cat.by_relic_id(val)) return d;
                          if (const auto* d = cat.by_item_id(val)) return d;
                      } catch (const std::exception&) {}
                  }
                  const aoc::world::NodeRelicDefinition* partial = nullptr;
                  for (const auto& [rid, def] : cat.all()) {
                      (void)rid;
                      const std::string rn = lowered(def.name);
                      const std::string iname = lowered(def.item_name);
                      const std::string dname = lowered(def.item_id ? item_display_name(def.item_id) : std::string{});
                      if (rn == q || iname == q || (!dname.empty() && dname == q)) return &def;
                      if (!partial && (rn.find(q) != std::string::npos || iname.find(q) != std::string::npos ||
                                       (!dname.empty() && dname.find(q) != std::string::npos))) {
                          partial = &def;
                      }
                  }
                  return partial;
              };
              const auto resolve_node_or_here = [&](const std::string& node_text) -> std::optional<aoc::world::CityNodeRecord> {
                  if (!node_text.empty()) return one_node(in, node_text);
                  if (const auto* nearest = node_here()) return *nearest;
                  const auto mayor = stored_.node_roles(id).mayor;
                  if (mayor) {
                      if (const auto* rec = city_node_catalog().record(mayor)) return *rec;
                  }
                  in.reply("No settlement is near enough; name one, e.g. !relic Joeva");
                  return std::nullopt;
              };
              std::string sub = in.empty() ? "list" : lowered(in.arguments[0]);
              size_t arg_start = 1;
              if (sub != "list" && sub != "deposit" && sub != "give" && sub != "spawn" &&
                  sub != "activate" && sub != "deactivate" && sub != "slots" && sub != "clear") {
                  sub = "list";
                  arg_start = 0;
              }
              if (sub == "spawn") {
                  if (in.size() <= arg_start) return in.reply("Usage: !relic spawn <relic_name_or_id>");
                  const auto* def = find_relic_def(in.join(arg_start));
                  if (!def || !def->item_id) return in.reply("No relic item matches \"" + in.join(arg_start) + "\"");
                  const auto state = character_states_.snapshot(client_key);
                  if (!state) return in.reply("Character is not in the world");
                  const auto err = give_story_crate(cs, client_key, *state, def->item_id, 1, 1, {aoc::storage::pg::ItemReason::GmGive, state->identity.id});
                  if (!err.empty()) return in.reply(err);
                  return in.reply(fmt::format("Spawned {} ({:#x}) onto your back", item_display_name(def->item_id), def->item_id));
              }
              if (sub == "list" || sub == "clear" || sub == "deposit") {
                  const auto node = resolve_node_or_here(in.join(arg_start));
                  if (!node) return;
                  if (sub == "clear") {
                       std::string err;
                       const size_t removed = node_relics_->remove_all_relics(node->guid, &err);
                       if (!err.empty()) return in.reply("Could not clear Reliquary: " + err);
                      notify_node_relics_changed(node->guid);
                      return in.reply(fmt::format("Removed {} relic(s) from {}", removed, node->label()));
                  }
                  if (sub == "deposit") {
                      const auto state = character_states_.snapshot(client_key);
                      if (!state) return in.reply("Character is not in the world");
                       if (transient_inventories_ && transient_inventories_->holds(id))
                           return in.reply("A test character has no durable inventory to deposit from");
                       std::optional<aoc::items::InventorySnapshot> inv;
                       try {
                           inv = inventory_repository().load(id);
                       } catch (const std::exception& ex) {
                           return in.reply(std::string("Inventory could not be read: ") + ex.what());
                       }
                      if (!inv) return in.reply("Inventory could not be read");
                      const auto back = inv->equipment.find(aoc::items::EquipSlot::CargoHold);
                      if (back == inv->equipment.end())
                          return in.reply("You carry no relic on your back (EquipSlot::CargoHold)");
                      const auto* def = cat.by_item_id(back->second.variant.item_id);
                      if (!def)
                          return in.reply(item_display_name(back->second.variant.item_id) + " is not a node relic");
                       aoc::items::InventorySnapshot after;
                       std::string err;
                       const auto given = node_relics_->give_node_relic(
                           node->guid, def->relic_id, /*force=*/true, state->identity.name,
                           [&] {
                               after = aoc::net::take_relic_from_back(design_catalogs().equipment, inventory_repository(),
                                                                      id, state->identity.class_name,
                                                                      kBackpackStorage.capacity, back->second);
                           },
                           &err);
                       if (!given) {
                           // A connection lost around COMMIT can leave either outcome.
                           // The node service reloads its rows; read the inventory again too.
                           reconcile_relic_inventory(cs, client_key, *state);
                           return in.reply("Could not deposit relic into " + node->label() + ": " + err);
                       }
                      aoc::net::world_state::CharacterEquipmentSync{character_states_, &equipment_service()}.apply(id, after);
                      if (!send_trade_storage_events(cs, cs.addr, client_key, *state, *inv, after)) cs.equipment_restore_sent = false;
                      sync_trader_sell_crate(cs, client_key, trader_back_of(after));
                      notify_node_relics_changed(node->guid);
                      return in.reply(fmt::format("Deposited {} ({}) into {}'s Reliquary",
                                                  item_display_name(def->item_id), def->name, node->label()));
                  }
                  aoc::protocol::emit::NodeSummary summary;
                  summary.node = node->guid;
                  summary.node_level = node_levels_.level_if_loaded(node->guid);
                  node_relics_->fill_summary(summary, node_has_construction_house_relic_slot(node->guid));
                  in.reply(fmt::format("{} (L{}): Essence {}/{}, Active Relic Slots {}, Stored Relics {}",
                                       node->label(), summary.node_level, summary.current_node_essence,
                                       summary.max_node_essence, summary.active_relic_slots, summary.relic_instances.size()));
                  for (size_t i = 0; i < summary.relic_instances.size(); ++i) {
                      const auto& inst = summary.relic_instances[i];
                      const auto* def = cat.by_relic_id(static_cast<uint64_t>(inst.relic_record_id));
                      const std::string disp = (def && def->item_id) ? item_display_name(def->item_id) : (def ? def->name : fmt::format("{:#x}", inst.relic_record_id));
                      in.reply(fmt::format("  [{}] {} ({}, cost {} essence): {}", i, disp,
                                           def ? def->name : "?", def ? def->node_essence_cost : 0,
                                           inst.is_relic_active ? fmt::format("ACTIVE in slot {}", inst.slot_occupied) : std::string("stored")));
                  }
                  return;
              }
              if (sub == "give" || sub == "slots" || sub == "deactivate") {
                  if (in.size() <= arg_start) return in.reply("Usage: !relic " + sub + " [node...] <arg>");
                  const std::string last_arg = in.arguments.back();
                  const std::string node_part = (in.size() > arg_start + 1) ? in.join(arg_start, in.size() - 1) : std::string{};
                  const auto node = resolve_node_or_here(node_part);
                  if (!node) return;
                  if (sub == "slots") {
                      int32_t delta = 0;
                      try { delta = std::stoi(last_arg); } catch (const std::exception&) { return in.reply("Usage: !relic slots [node...] <amount>"); }
                       std::string err;
                       if (!node_relics_->add_active_relic_slots(node->guid, delta, &err))
                           return in.reply("Could not change relic slots: " + err);
                      notify_node_relics_changed(node->guid);
                      return in.reply(fmt::format("{}: bonus active relic slots now {}", node->label(), node_relics_->bonus_active_relic_slots(node->guid)));
                  }
                  if (sub == "give") {
                      const auto* def = find_relic_def(last_arg);
                      if (!def) return in.reply("No relic matches \"" + last_arg + "\"");
                       std::string err;
                       const auto given = node_relics_->give_node_relic(node->guid, def->relic_id, /*force=*/true, name, {}, &err);
                       if (!given) return in.reply("Could not give relic to " + node->label() + ": " + err);
                      notify_node_relics_changed(node->guid);
                      return in.reply(fmt::format("Gave {} ({}) to {}", def->item_id ? item_display_name(def->item_id) : def->name, def->name, node->label()));
                  }
                  size_t idx = 0;
                  try { idx = static_cast<size_t>(std::stoul(last_arg)); } catch (const std::exception&) { return in.reply("Usage: !relic deactivate [node...] <index>"); }
                  std::string err;
                  if (!node_relics_->set_relic_slot_by_index(node->guid, idx, 0xFF, node_levels_.level_if_loaded(node->guid),
                                                             node_has_construction_house_relic_slot(node->guid), &err))
                      return in.reply("Could not deactivate relic: " + err);
                  notify_node_relics_changed(node->guid);
                  return in.reply(fmt::format("Deactivated relic [{}] on {}", idx, node->label()));
              }
              if (sub == "activate") {
                  if (in.size() <= arg_start) return in.reply("Usage: !relic activate [node...] <index> [slot]");
                  uint8_t slot = 0;
                  size_t idx_pos = in.size() - 1;
                  if (in.size() >= arg_start + 2) {
                      try {
                          const unsigned long maybe_slot = std::stoul(in.arguments.back());
                          const unsigned long maybe_idx = std::stoul(in.arguments[in.size() - 2]);
                          (void)maybe_idx;
                           // Native Slot255 deactivates; this command only activates.
                           if (maybe_slot >= 0xFF)
                               return in.reply("Activation slot must be 0-254; use !relic deactivate to deactivate");
                          slot = static_cast<uint8_t>(maybe_slot);
                          idx_pos = in.size() - 2;
                      } catch (const std::exception&) {}
                  }
                  const std::string node_part = (idx_pos > arg_start) ? in.join(arg_start, idx_pos) : std::string{};
                  const auto node = resolve_node_or_here(node_part);
                  if (!node) return;
                  size_t idx = 0;
                  try { idx = static_cast<size_t>(std::stoul(in.arguments[idx_pos])); } catch (const std::exception&) {
                      return in.reply("Usage: !relic activate [node...] <index> [slot]");
                  }
                  std::string err;
                  if (!node_relics_->set_relic_slot_by_index(node->guid, idx, slot, node_levels_.level_if_loaded(node->guid),
                                                             node_has_construction_house_relic_slot(node->guid), &err))
                      return in.reply("Could not activate relic: " + err);
                  notify_node_relics_changed(node->guid);
                  return in.reply(fmt::format("Activated relic [{}] in slot {} on {}", idx, slot, node->label()));
              }
          }});
