// Out-of-line GameServer members split from world_time.inl (#35 phase B).
#include "net/game_server/game_server.h"   // first: winsock order on Windows
#include "protocol/emit/game_time_codec.h"
#include "protocol/emit/world_clock_codec.h"


/// config/world-time.json, read again whenever it changes (looked at once in two seconds). A change of the rates,
/// the freeze or the start hour applies to the world clock at once; its followers pick it up on their next tick.
const aoc::world::WorldTimeSettings& GameServer::world_time_settings() {
    const auto now = std::chrono::steady_clock::now();
    if (world_time_settings_ && now < world_time_settings_checked_ + std::chrono::seconds(2)) return *world_time_settings_;
    world_time_settings_checked_ = now;
    const auto path = aoc::util::resolve_runtime_directory("config") / "world-time.json";
    std::error_code error;
    const auto written = std::filesystem::last_write_time(path, error);
    const auto stamp = error ? std::nullopt : std::optional<std::filesystem::file_time_type>(written);
    if (world_time_settings_ && stamp == world_time_settings_written_) return *world_time_settings_;
    world_time_settings_written_ = stamp;
    const auto before = world_time_settings_;
    std::vector<std::string> warnings;
    bool missing = false;
    try {
        world_time_settings_ = aoc::world::WorldTimeSettings::load(path, &warnings, &missing);
    } catch (const std::exception& ex) {
        spdlog::warn("[Time] {} could not be read ({}); {}", path.string(), ex.what(),
                     world_time_settings_ ? "the switches read before stay" : "the defaults apply");
        if (!world_time_settings_) world_time_settings_.emplace();
        return *world_time_settings_;
    }
    for (const auto& warning : warnings) spdlog::warn("[Time] {}: {}", path.string(), warning);
    const auto& s = *world_time_settings_;
    spdlog::info("[Time] Switches{}: world clock {}, start hour {}, frozen {}, {:g}x by day and {:g}x by night "
                 "(day {:g} min, night {:g} min), stated every {:g} s", missing ? " (no file: defaults)" : "",
                 s.enabled ? "on" : "off",
                 s.start_hour ? aoc::world::time_of_day::clock_text(*s.start_hour * 3600.0) : std::string("none"),
                 s.frozen, s.scalar, s.scalar * s.night_scalar, s.day_minutes(), s.night_minutes(), s.resend_seconds);
    if (before && world_time_) {
        const double sync = synchronized_seconds();
        auto& world = *world_time_;
        if (before->rates() != s.rates()) world.set_rates(sync, s.rates());
        if (before->frozen != s.frozen) world.set_frozen(sync, s.frozen);
        if (s.start_hour && s.start_hour != before->start_hour) {
            world.set_game(sync, aoc::world::time_of_day::next_at_hour(world.game_at(sync), *s.start_hour));
            ++world_time_epoch_;
        }
        const double game = world.game_at(sync);
        spdlog::info("[Time] World clock now {} ({}), {}", aoc::world::time_of_day::clock_text(game),
                     aoc::world::time_of_day::names_text(game), world_rates_text(world));
    }
    return s;
}


/// "6x by day, 9x by night" or "frozen".
std::string GameServer::world_rates_text(const aoc::world::WorldTime& clock) {
    if (clock.frozen()) return "frozen";
    const auto& rates = clock.rates();
    return fmt::format("{:g}x by day, {:g}x by night", rates.scalar, rates.scalar * rates.night_scalar);
}


/// The server's world clock: 00:00 of day 1157 advanced by the synchronized clock at the configured rates, which a
/// restarted server with the same rates carries on from; then the next start hour, when one is set.
aoc::world::WorldTime& GameServer::world_clock() {
    const auto& s = world_time_settings();
    if (!world_time_) {
        namespace tod = aoc::world::time_of_day;
        const double sync = synchronized_seconds();
        double game = tod::base_at(sync, s.rates());
        if (s.start_hour) game = tod::next_at_hour(game, *s.start_hour);
        world_time_.emplace(game, sync, s.rates(), s.frozen);
        spdlog::info("[Time] World clock built: {} ({}), game time {:.3f} at {:.3f}, {}", tod::clock_text(game),
                     tod::names_text(game), game, sync, world_rates_text(*world_time_));
    }
    return *world_time_;
}


/// The world season and whether it is day now (docs/seasons.md): GetSeason on the world clock, whether or not the
/// config puts logins on that clock. The world clock derives from the synchronized clock, so the season survives a
/// restart and is one value for the whole world.
aoc::world::SeasonTime GameServer::world_season_now() {
    return aoc::world::season_time_at(world_clock().game_at(synchronized_seconds()));
}


/// Whether a login goes on the world clock: the config's switch, or a GM's global `!time` since the server started.
bool GameServer::world_time_engaged() { return world_time_by_gm_ || world_time_settings().enabled; }


/// The clock this connection's client runs: a follower's is the world's; nullptr before the first ClientSetTime of
/// a connection that is not on the world clock.
const aoc::world::WorldTime* GameServer::connection_clock(ClientState& cs) {
    auto& time = cs.world_time;
    if (time.source == aoc::world::TimeSource::World) time.model = world_clock();
    return time.model ? &*time.model : nullptr;
}


/// ClientSetTime(game, sync). `forced` sends it twice: the client keeps max(previous, current) of each clock and
/// moves only the current one forward, so after two equal sends it holds exactly this, whatever it held before.
bool GameServer::send_game_time(ClientState& cs, const sockaddr_in& addr, const std::string& client_key, double game, double sync,
                    bool forced) {
    namespace emit = aoc::protocol::emit;
    try {
        const auto parameters = emit::ClientTimeCodec::set_time(game, aoc::world::GameClock::to_client(sync));
        for (int send = 0; send < (forced ? 2 : 1); ++send) {
            if (!send_controller_rpc(cs, addr, client_key, emit::ClientTimeCodec::kClientSetTimeField, parameters)) {
                spdlog::warn("[Time] ClientSetTime for {} could not be sent", client_key);
                return false;
            }
        }
        return true;
    } catch (const std::exception& ex) {
        spdlog::warn("[Time] ClientSetTime for {} not built: {}", client_key, ex.what());
        return false;
    }
}


/// At the GameState's open: a login goes on the world clock when it is engaged, and its scalars follow the open,
/// whatever the source. The GameState is fresh but the game instance is not: a relog in the same client process
/// (or a client left running across a server restart) keeps the speeds an earlier session's `!time` set, and only
/// an OnRep changes them (HeldScalars). So the client's own clock gets its defaults back too -- 28 = 6.0, as every
/// retail open carries it, then the night factor's 1.5 by way of 2.5 -- and `!time` is right to call it 6x and 9x.
void GameServer::begin_world_time(ClientState& cs, const sockaddr_in& addr, const std::string& client_key) {
    auto& time = cs.world_time;
    time.held = {};   // a GameState of its own, as its constructor leaves it; the game instance's copies unknown
    time.source = world_time_engaged() ? aoc::world::TimeSource::World : aoc::world::TimeSource::Client;
    if (time.source == aoc::world::TimeSource::Client) {
        spdlog::info("[Time] {} keeps the client's own clock (config/world-time.json is off): its own 6x by day "
                     "and 9x by night, restated", client_key);
    } else {
        const auto* clock = connection_clock(cs);
        const double game = clock->game_at(synchronized_seconds());
        spdlog::info("[Time] {} follows the world clock: {} ({}), {}", client_key,
                     aoc::world::time_of_day::clock_text(game), aoc::world::time_of_day::names_text(game),
                     world_rates_text(*clock));
    }
    reconcile_time_scalars(cs, addr, client_key);
}


/// Moves this client's two scalars one bunch toward what its clock runs at (world/world_time.h next_scalar_send):
/// the client's own defaults on the Client source, its clock's rates on the others; nothing before the GameState
/// is open. Once they are there on the world clock or its own, the game time is stated again, so nothing the
/// client drifted while they travelled is kept. The Client source's model already is the client's defaults from
/// the login on, so it is not restated.
void GameServer::reconcile_time_scalars(ClientState& cs, const sockaddr_in& addr, const std::string& client_key) {
    auto& time = cs.world_time;
    if (!cs.last_outgoing_reliable_chseq.count(kGameStateChannel)) return;
    const bool own_defaults = time.source == aoc::world::TimeSource::Client;
    // Nobody changed a clock this run: the client's own defaults are what it holds; send nothing new.
    if (own_defaults && !world_time_touched_ && !world_time_engaged()) return;
    const auto* clock = own_defaults ? nullptr : connection_clock(cs);
    if (!own_defaults && !clock) return;
    const auto rates = clock ? clock->rates() : aoc::world::TimeRates{};
    const double scalar = clock ? clock->scalar_to_send() : rates.scalar, night = rates.night_scalar;
    const auto send = aoc::world::next_scalar_send(time.held, scalar, night, rates.scalar);
    if (send.empty()) return;
    try {
        const auto block = aoc::protocol::emit::GameTimeCodec::scalars(send.scalar, send.night);
        if (!send_reliable_blocks(cs, addr, client_key, kGameStateChannel, block)) {
            spdlog::warn("[Time] Time scalars for {} could not be sent", client_key);
            return;
        }
    } catch (const std::exception& ex) {
        spdlog::warn("[Time] Time scalars for {} not built: {}", client_key, ex.what());
        return;
    }
    aoc::world::apply(time.held, send);
    const bool settled = aoc::world::next_scalar_send(time.held, scalar, night, rates.scalar).empty();
    const auto value = [](const std::optional<float>& sent) { return sent ? fmt::format("{:g}", *sent) : std::string("-"); };
    spdlog::info("[Time] Scalars to {}: GameTimeScalar {} (handle 28), night factor {} (handle 29){}", client_key,
                 value(send.scalar), value(send.night),
                 settled ? "" : "; a value the GameState holds already fires nothing, so the wanted one follows in "
                                "the next bunch");
    if (settled && cs.client_time_sent && !own_defaults) {
        const double sync = synchronized_seconds();
        send_game_time(cs, addr, client_key, clock->game_at(sync), sync, false);
        time.next_resend = sync + world_time_settings().resend_seconds;
    }
}


/// Every fifth combat tick: any client's scalars still on their way (the second bunch of a pair), and for a client
/// the server speaks for (World, Own) a jump of the world clock it has not been told of (twice), and the game time
/// again every `resend_seconds` -- retail's ~10 s, which keeps the client's per-frame clock from drifting off the
/// server's.
void GameServer::tick_world_time(ClientState& cs, const sockaddr_in& addr, const std::string& client_key) {
    auto& time = cs.world_time;
    if (cs.phase < ClientState::CONNECTED) return;
    reconcile_time_scalars(cs, addr, client_key);
    if (time.source == aoc::world::TimeSource::Client || !cs.client_time_sent) return;
    const auto* clock = connection_clock(cs);
    if (!clock) return;
    const double sync = synchronized_seconds();
    const double every = world_time_settings().resend_seconds;
    if (time.source == aoc::world::TimeSource::World && time.world_epoch != world_time_epoch_) {
        time.world_epoch = world_time_epoch_;
        const double game = clock->game_at(sync);
        if (send_game_time(cs, addr, client_key, game, sync, true))
            spdlog::info("[Time] {} told of the world clock's jump: {} ({}), game time {:.3f}", client_key,
                         aoc::world::time_of_day::clock_text(game), aoc::world::time_of_day::names_text(game), game);
        time.next_resend = sync + every;
        return;
    }
    if (!(every > 0) || sync < time.next_resend) return;
    time.next_resend = sync + every;
    const double game = clock->game_at(sync);
    if (send_game_time(cs, addr, client_key, game, sync, false))
        spdlog::debug("[Time] {} game time {:.3f} ({}) at {:.3f}", client_key, game,
                      aoc::world::time_of_day::clock_text(game), sync);
}


// ---- What `!time` does (time_commands.inl) --------------------------------------------------------------------

/// Puts every connection on the world clock, which stays on until the server stops, and has each told of it
/// (twice) on its tick. The clock is first set to the furthest any client holds, so no sky turns backward and a
/// freeze holds the hour the GM sees: when nobody followed it yet, that is the furthest of the clients' own clocks,
/// even below the clock's own base; otherwise the clock moves only forward, past any client on its own one.
void GameServer::engage_world_time(double sync) {
    auto& world = world_clock();
    const bool engaged = world_time_engaged();
    std::optional<double> furthest;
    if (engaged) furthest = world.game_at(sync);
    for (auto& [key, other] : clients_)
        if (other.world_time.source != aoc::world::TimeSource::World && other.world_time.model)
            furthest = std::max(furthest.value_or(0.0), other.world_time.model->game_at(sync));
    if (furthest && (!engaged || *furthest > world.game_at(sync))) world.set_game(sync, *furthest);
    world_time_by_gm_ = true;
    world_time_touched_ = true;
    ++world_time_epoch_;
    for (auto& [key, other] : clients_) other.world_time.source = aoc::world::TimeSource::World;
}


/// Runs every connection's tick now rather than on the next one, so a GM's change reaches them at once.
size_t GameServer::push_world_time() {
    size_t told = 0;
    for (auto& [key, other] : clients_) {
        if (other.phase < ClientState::CONNECTED) continue;
        tick_world_time(other, other.addr, key);
        if (other.client_time_sent) ++told;
    }
    return told;
}


/// "06:48 -> 12:00 (Day), 5 h 12 min of game time on: the sky turns there at about 20 s a game hour".
std::string GameServer::jump_text(double from, double to) {
    namespace tod = aoc::world::time_of_day;
    double hours = tod::hour_of(to) - tod::hour_of(from);
    if (hours < 0) hours += 24.0;
    return fmt::format("{} -> {} ({}), {} of game time on: the sky turns there at about 20 s a game hour{}",
                       tod::clock_text(from), tod::clock_text(to), tod::names_text(to),
                       tod::duration_text(hours * 3600.0),
                       hours > 12.0 ? " (more than 12 h: it turns the short way, backward)" : "");
}


/// Everyone on the world clock, at the next time `hour` comes round (never backward, at most a day on): `!time
/// <hour>`'s and the dev API's time.set. `from` is the game time the reply counts from -- the asking client's own
/// clock for `!time`, the world clock (once engaged) when nobody asks from a client. `who` names the asker in the log.
std::string GameServer::jump_world_clock(double hour, std::optional<double> from, const std::string& who) {
    namespace tod = aoc::world::time_of_day;
    const double sync = synchronized_seconds();
    engage_world_time(sync);
    auto& world = world_clock();
    const double start = from.value_or(world.game_at(sync));
    const double to = tod::next_at_hour(world.game_at(sync), hour);
    world.set_game(sync, to);
    const auto told = push_world_time();
    spdlog::info("[Time] {}: !time {} -> world clock {:.3f} ({}), {} clients told", who,
                 tod::clock_text(hour * 3600.0), to, tod::clock_text(to), told);
    return fmt::format("Everyone ({} in the world): {}", told, jump_text(start, to));
}


/// "14:05 (Day, Afternoon), 6x by day, 9x by night" -- a clock as `!time`'s rate replies say it.
std::string GameServer::clock_said(const aoc::world::WorldTime& clock, double sync) {
    namespace tod = aoc::world::time_of_day;
    const double game = clock.game_at(sync);
    return fmt::format("{} ({}), {}{}", tod::clock_text(game), tod::names_text(game), world_rates_text(clock),
                       clock.frozen() ? ": the sky stands still; cooldowns and every other timer run on" : "");
}


/// Everyone on the world clock, its rates or its freeze changed from where it is now: `!time freeze|unfreeze|speed`'s
/// and the dev API's time.freeze / time.speed. `who` names the asker in the log.
std::string GameServer::rate_world_clock(std::optional<bool> frozen, std::optional<aoc::world::TimeRates> rates,
                             const std::string& who) {
    const double sync = synchronized_seconds();
    engage_world_time(sync);
    auto& world = world_clock();
    if (rates) world.set_rates(sync, *rates);
    if (frozen) world.set_frozen(sync, *frozen);
    const auto told = push_world_time();
    spdlog::info("[Time] {}: world clock {}, {} clients told", who, clock_said(world, sync), told);
    return fmt::format("Everyone ({} in the world): {}", told, clock_said(world, sync));
}


/// `!time <hour> [me]`: the next time that hour comes round, never backward, at most a day on.
std::string GameServer::jump_world_time(ClientState& cs, const std::string& client_key, double hour, bool only_me) {
    namespace tod = aoc::world::time_of_day;
    const double sync = synchronized_seconds();
    const auto* mine = connection_clock(cs);
    if (!mine) return "Your client has not been told the time yet";
    const double from = mine->game_at(sync);
    if (only_me) {
        auto own = *mine;
        own.set_game(sync, tod::next_at_hour(from, hour));
        world_time_touched_ = true;
        cs.world_time.source = aoc::world::TimeSource::Own;
        cs.world_time.model = own;
        const double to = own.game_at(sync);
        send_game_time(cs, cs.addr, client_key, to, sync, true);
        cs.world_time.next_resend = sync + world_time_settings().resend_seconds;
        reconcile_time_scalars(cs, cs.addr, client_key);
        spdlog::info("[Time] {}: !time {} me -> game time {:.3f} ({}) for this client only", client_key,
                     tod::clock_text(hour * 3600.0), to, tod::clock_text(to));
        return "You: " + jump_text(from, to);
    }
    return jump_world_clock(hour, from, client_key);
}


/// `!time freeze|unfreeze|speed ... [me]`: new rates or a freeze, from where the clock is now.
std::string GameServer::rate_world_time(ClientState& cs, const std::string& client_key, std::optional<bool> frozen,
                            std::optional<aoc::world::TimeRates> rates, bool only_me) {
    if (!only_me) return rate_world_clock(frozen, rates, client_key);
    const double sync = synchronized_seconds();
    const auto* mine = connection_clock(cs);
    if (!mine) return "Your client has not been told the time yet";
    auto own = *mine;
    if (rates) own.set_rates(sync, *rates);
    if (frozen) own.set_frozen(sync, *frozen);
    world_time_touched_ = true;
    cs.world_time.source = aoc::world::TimeSource::Own;
    cs.world_time.model = own;
    send_game_time(cs, cs.addr, client_key, own.game_at(sync), sync, true);
    cs.world_time.next_resend = sync + world_time_settings().resend_seconds;
    reconcile_time_scalars(cs, cs.addr, client_key);
    spdlog::info("[Time] {}: this client's clock {}", client_key, clock_said(own, sync));
    return "You: " + clock_said(own, sync);
}


/// The world clock as it stands, for a tool with no client of its own (the dev API's time.get): the hour, the
/// rates, whether it is frozen and whether anyone follows it yet.
nlohmann::json GameServer::world_clock_json() {
    namespace tod = aoc::world::time_of_day;
    const double sync = synchronized_seconds();
    const auto& world = world_clock();
    const double game = world.game_at(sync);
    const auto& rates = world.rates();
    return {{"clock", tod::clock_text(game)},
            {"hour", tod::hour_of(game)},
            {"names", tod::names_text(game)},
            {"game_seconds", game},
            {"season", std::string(aoc::world::season_name(aoc::world::season_of(game)))},
            {"frozen", world.frozen()},
            {"scalar", rates.scalar},
            {"night_scalar", rates.night_scalar},
            {"engaged", world_time_engaged()},
            {"said", clock_said(world, sync)}};
}


/// `!time`: the hour this client shows, why, and what comes next.
std::vector<std::string> GameServer::world_time_status(ClientState& cs) {
    namespace tod = aoc::world::time_of_day;
    std::vector<std::string> lines;
    const auto* clock = connection_clock(cs);
    if (!clock) return {"Your client has not been told the time yet"};
    const double sync = synchronized_seconds();
    const double game = clock->game_at(sync);
    lines.push_back(fmt::format("{} ({}), on the {}: {}", tod::clock_text(game), tod::names_text(game),
                                aoc::world::source_name(cs.world_time.source), world_rates_text(*clock)));
    // The season is the world's, whatever clock this client runs (docs/seasons.md).
    const auto season = world_season_now();
    lines.push_back(fmt::format("Season: {} (the world clock's; foliage regrowth, population and IsSeason follow it)",
                                aoc::world::season_name(season.season)));
    if (!clock->frozen()) {
        const auto& rates = clock->rates();
        const bool night = tod::is_night(game, rates);
        const double next = tod::next_at_hour(game, night ? rates.night_end_h : rates.night_start_h);
        lines.push_back(fmt::format("{} in {} real time; a game day lasts {}", night ? "Day breaks" : "Night falls",
                                    tod::duration_text(tod::real_between(game, next, rates)),
                                    tod::duration_text(tod::real_day(rates))));
    }
    if (cs.world_time.source == aoc::world::TimeSource::Client)
        lines.push_back("The world clock is off (config/world-time.json): !time <hour> puts everyone on it, "
                        "!time <hour> me only you");
    return lines;
}
