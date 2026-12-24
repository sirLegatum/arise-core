#pragma once
// The time of day: the client's game clock, modelled so the server can say what hour a client shows and pick the game
// time that shows another (docs/time-of-day.md). Pure arithmetic, no I/O.
//
// What the client does with the game time (game client CL439850, docs/time-of-day.md "Evidence"):
//
//   * Its game instance keeps the game clock G and advances it every frame by dt x GameTimeScalar, times
//     GameTimeNightAccelerationScalar while it is night (protocol-ref). The defaults are compiled in: 6.0 and 1.5.
//   * Night is 18:00 to 06:00, CacheDB TimesOfDay (table 329). So the clock runs 6x real time by day and 9x by
//     night, and a game day lasts 43200/6 + 43200/9 = 12000 real seconds. Retail measured the same: 6.0009 by day
//     over 25 pairs of ClientSetTime, 9.0 by night over 33.
//   * The hour is (G mod 86400) / 3600 (UVerraDateUtils::GetHourWithDecimal, protocol-ref): no offset, no epoch.
//   * ClientSetTime(NewGameTime, NewSynchronizedTime) writes both clocks the same way: previous = current,
//     current = new, and the getters return max(previous, current). The guard is one send deep.
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace aoc::world {

/// How fast a client's game clock runs, and when its night is.
struct TimeRates {
    double scalar = 6.0;          // GameTimeScalar: game seconds per real second by day
    double night_scalar = 1.5;    // GameTimeNightAccelerationScalar: a further factor by night
    double night_start_h = 18.0;  // CacheDB TimesOfDay, ETimeOfDayType::Night 18.0 -> 6.0
    double night_end_h = 6.0;
    bool operator==(const TimeRates&) const = default;
};

namespace time_of_day {

inline constexpr double kDay = 86400.0;
/// What a fresh client's game instance starts both clocks at (constructor protocol-ref): 105.5 days, 12:00.
inline constexpr double kClientDefault = 9115200.0;
/// The server's world clock counts from 00:00 of day 1157 (99964800 s): far above the client's default plus any
/// client uptime at 9x, and far below 2^31, where the client's GetDaysSinceEpoch / GetSecondsSinceEpoch truncate.
inline constexpr double kBase = 1157.0 * kDay;
inline constexpr double kInt32Limit = 2147483647.0;

/// Seconds since 00:00, [0, 86400).
inline double seconds_of_day(double game) {
    const double seconds = std::fmod(game, kDay);
    return seconds < 0 ? seconds + kDay : seconds;
}

/// The hour of day, [0, 24).
inline double hour_of(double game) { return seconds_of_day(game) / 3600.0; }

/// Whether hour `h` lies in [start, end), wrapping past midnight when start > end (IsDailyTimeInRange, protocol-ref).
inline bool hour_in(double h, double start, double end) {
    if (start == end) return false;
    return start < end ? (h >= start && h < end) : (h >= start || h < end);
}

inline bool is_night(double game, const TimeRates& rates) {
    return hour_in(hour_of(game), rates.night_start_h, rates.night_end_h);
}

/// Game seconds per real second at `game`.
inline double rate_at(double game, const TimeRates& rates) {
    return rates.scalar * (is_night(game, rates) ? rates.night_scalar : 1.0);
}

/// The smallest game time after `game` (strictly) whose hour is `hour`: at most a day on.
inline double next_at_hour(double game, double hour) {
    hour = std::fmod(hour, 24.0);
    if (hour < 0) hour += 24.0;
    const double day_start = game - seconds_of_day(game);
    double target = day_start + hour * 3600.0;
    while (target <= game) target += kDay;
    return target;
}

/// Length of the night in game seconds.
inline double night_length(const TimeRates& rates) {
    if (rates.night_start_h == rates.night_end_h) return 0.0;
    const double hours = rates.night_end_h > rates.night_start_h ? rates.night_end_h - rates.night_start_h
                                                                 : 24.0 - rates.night_start_h + rates.night_end_h;
    return hours * 3600.0;
}

/// Game seconds of the day (06:00-18:00) and of the night (18:00-06:00) at the client's ranges (CacheDB TimesOfDay).
inline double night_game_seconds() { return night_length(TimeRates{}); }
inline double day_game_seconds() { return kDay - night_game_seconds(); }

/// Real seconds one whole game day takes; infinity when the clock stands still for part of it.
inline double real_day(const TimeRates& rates) {
    const double night = night_length(rates), day = kDay - night;
    const double day_rate = rates.scalar, night_rate = rates.scalar * rates.night_scalar;
    if ((day > 0 && !(day_rate > 0)) || (night > 0 && !(night_rate > 0))) return std::numeric_limits<double>::infinity();
    return (day > 0 ? day / day_rate : 0.0) + (night > 0 ? night / night_rate : 0.0);
}

/// The next 06:00 or 18:00 (the night's ends) after `game`.
inline double next_boundary(double game, const TimeRates& rates) {
    if (night_length(rates) <= 0) return std::numeric_limits<double>::infinity();
    return std::min(next_at_hour(game, rates.night_start_h), next_at_hour(game, rates.night_end_h));
}

/// Where the client's game clock is `real` seconds after it read `game`: the per-frame tick, integrated piecewise
/// across 06:00 and 18:00. A rate of 0 stops it where it is.
inline double advance(double game, double real, const TimeRates& rates) {
    if (!(real > 0)) return game;
    const double period = real_day(rates);
    if (std::isfinite(period) && period > 0 && real >= period) {
        const double days = std::floor(real / period);
        game += days * kDay;
        real -= days * period;
    }
    for (int segment = 0; segment < 8 && real > 0; ++segment) {
        const double rate = rate_at(game, rates);
        if (!(rate > 0)) return game;
        const double boundary = next_boundary(game, rates);
        const double need = (boundary - game) / rate;
        if (real <= need) return game + real * rate;
        game = boundary;
        real -= need;
    }
    return game + real * rate_at(game, rates);
}

/// Real seconds the clock takes from `from` to `to` (to >= from); infinity when it never gets there.
inline double real_between(double from, double to, const TimeRates& rates) {
    if (!(to > from)) return 0.0;
    double real = 0.0;
    const double whole = std::floor((to - from) / kDay);
    if (whole > 0) {
        const double period = real_day(rates);
        if (!std::isfinite(period)) return period;
        real += whole * period;
        from += whole * kDay;
    }
    for (int segment = 0; segment < 8 && to > from; ++segment) {
        const double rate = rate_at(from, rates);
        if (!(rate > 0)) return std::numeric_limits<double>::infinity();
        const double boundary = std::min(next_boundary(from, rates), to);
        real += (boundary - from) / rate;
        from = boundary;
    }
    return real;
}

/// The Unix time the world clock counts from: 2026-08-31, which the synchronized clock read 0 at until migration 233
/// made it Unix time (world/game_clock.h). Kept so the game date and hour carry on from the ones servers before it stated.
inline constexpr double kCountsFrom = 1'788'200'000.0;

/// The world clock's game time at synchronized time `sync` (Unix seconds) when nothing has moved it: 00:00 of day
/// 1157 advanced by the real seconds since kCountsFrom at `rates`. Deterministic, so a restarted server with the same rates carries on where
/// the last one was; and it only ever grows. A rate of 0 is not a clock to count from: the defaults stand in.
inline double base_at(double sync, TimeRates rates) {
    if (!std::isfinite(real_day(rates))) rates = TimeRates{};
    return advance(kBase, std::max(0.0, sync - kCountsFrom), rates);
}

/// "14:05".
inline std::string clock_text(double game) {
    const int minutes = static_cast<int>(std::floor(hour_of(game) * 60.0 + 1e-6)) % (24 * 60);
    char text[8];
    std::snprintf(text, sizeof text, "%02d:%02d", minutes / 60, minutes % 60);
    return text;
}

/// "45 s", "8 min", "1 h 05 min", "3 h".
inline std::string duration_text(double seconds) {
    if (!std::isfinite(seconds)) return "never";
    if (seconds < 0) seconds = 0;
    if (seconds < 60) return std::to_string(static_cast<int>(std::lround(seconds))) + " s";
    const long minutes = std::lround(seconds / 60.0);
    if (minutes < 60) return std::to_string(minutes) + " min";
    char text[32];
    if (minutes % 60 == 0) std::snprintf(text, sizeof text, "%ld h", minutes / 60);
    else std::snprintf(text, sizeof text, "%ld h %02ld min", minutes / 60, minutes % 60);
    return text;
}

/// The client's ETimeOfDayType ranges, CacheDB table 329: what the hour counts as, Day or Night first.
struct TimeOfDayRange {
    const char* name;
    double start_h, end_h;
};
inline constexpr TimeOfDayRange kRanges[] = {
    {"Night", 18.0, 6.0}, {"Day", 6.0, 18.0},       {"Dawn", 5.5, 6.5},     {"Morning", 4.0, 10.0},
    {"Afternoon", 14.0, 17.0}, {"Evening", 17.0, 22.0}, {"Dusk", 17.5, 18.5},
};
inline std::vector<std::string> names_at(double game) {
    std::vector<std::string> names;
    const double h = hour_of(game);
    for (const auto& range : kRanges)
        if (hour_in(h, range.start_h, range.end_h)) names.emplace_back(range.name);
    return names;
}
/// "Day, Afternoon".
inline std::string names_text(double game) {
    std::string text;
    for (const auto& name : names_at(game)) text += (text.empty() ? "" : ", ") + name;
    return text;
}

/// An hour a GM names: dawn 6, morning 8, day or noon 12, afternoon 15, dusk 18, evening 19, night 22, midnight 0,
/// or "h" / "h:mm" (0-24). Case does not matter. nullopt for anything else.
inline std::optional<double> parse_hour(std::string_view word) {
    std::string lower(word);
    for (auto& c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    struct Named { const char* word; double hour; };
    static constexpr Named kNamed[] = {{"dawn", 6}, {"sunrise", 6}, {"morning", 8}, {"day", 12}, {"noon", 12},
                                       {"midday", 12}, {"afternoon", 15}, {"dusk", 18}, {"sunset", 18},
                                       {"evening", 19}, {"night", 22}, {"midnight", 0}};
    for (const auto& named : kNamed)
        if (lower == named.word) return named.hour;
    const auto colon = lower.find(':');
    const auto whole = [](std::string_view digits, int max) -> std::optional<int> {
        if (digits.empty() || digits.size() > 2) return std::nullopt;
        int value = 0;
        for (const char c : digits) {
            if (c < '0' || c > '9') return std::nullopt;
            value = value * 10 + (c - '0');
        }
        return value <= max ? std::optional<int>(value) : std::nullopt;
    };
    const auto hours = whole(std::string_view(lower).substr(0, colon), 24);
    if (!hours) return std::nullopt;
    int minutes = 0;
    if (colon != std::string::npos) {
        const auto parsed = whole(std::string_view(lower).substr(colon + 1), 59);
        if (!parsed || lower.size() - colon - 1 != 2) return std::nullopt;
        minutes = *parsed;
    }
    if (*hours == 24 && minutes) return std::nullopt;
    return std::fmod(*hours + minutes / 60.0, 24.0);
}

}  // namespace time_of_day

/// One game clock: a game time stated at a synchronized time, advanced from there at its rates, or held still when
/// frozen. The server keeps one for the world and one per connection (what that client was last told).
class WorldTime {
public:
    WorldTime() = default;
    WorldTime(double game, double sync, TimeRates rates, bool frozen = false)
        : game_(game), sync_(sync), rates_(rates), frozen_(frozen) {}

    double game_at(double sync) const {
        return frozen_ ? game_ : time_of_day::advance(game_, sync - sync_, rates_);
    }
    /// The clock reads `game` at `sync` from now on.
    void set_game(double sync, double game) {
        game_ = game;
        sync_ = sync;
    }
    /// New rates from `sync` on; the clock carries on from where it is, without a jump.
    void set_rates(double sync, const TimeRates& rates) {
        set_game(sync, game_at(sync));
        rates_ = rates;
    }
    void set_frozen(double sync, bool frozen) {
        set_game(sync, game_at(sync));
        frozen_ = frozen;
    }
    const TimeRates& rates() const { return rates_; }
    bool frozen() const { return frozen_; }
    /// The GameTimeScalar a client needs to run this clock: 0 while frozen.
    double scalar_to_send() const { return frozen_ ? 0.0 : rates_.scalar; }
    /// The rates the clock runs at now: the scalar 0 while frozen.
    TimeRates running_rates() const {
        auto rates = rates_;
        if (frozen_) rates.scalar = 0.0;
        return rates;
    }
    double anchor_game() const { return game_; }
    double anchor_sync() const { return sync_; }

private:
    double game_ = time_of_day::kClientDefault;
    double sync_ = 0.0;
    TimeRates rates_{};
    bool frozen_ = false;
};

/// What one client holds of the two scalars: the GameState's replicated properties and the game instance's copies,
/// which OnRep_GameTimeScalar (protocol-ref) and OnRep_GameTimeNightAccelerationScalar (protocol-ref) write. Their
/// RepNotify is OnChanged (protocol-ref), so a value equal to what the GameState already holds changes nothing.
///
/// The game instance outlives the GameState. A relog in the same client process, or a client left running across a
/// server restart, opens a fresh GameState (0.0 and 1.5) over a game instance that keeps whatever an earlier session
/// set: its constructor (protocol-ref, protocol-ref) and the two OnReps (protocol-ref, protocol-ref) are the only
/// writes of +0x1F78 and +0x1F80, and the fresh GameState's values fire no OnRep. So at every open the game
/// instance's copies are unknown (NaN, unequal to everything) until a send that fires an OnRep sets them.
struct HeldScalars {
    static constexpr double kUnknown = std::numeric_limits<double>::quiet_NaN();
    float replicated_scalar = 0.0f;   // GameState +0x4B8: never written by its constructor (Transient), so 0.0
    float replicated_night = 1.5f;    // GameState +0x4BC: the constructor's 1.5
    double instance_scalar = kUnknown;   // game instance +0x1F78: 6.0 when the process started, then the last OnRep
    double instance_night = kUnknown;    // game instance +0x1F80: 1.5 when the process started, then the last OnRep
};

/// The handles one GameState property bunch writes: GameTimeScalar (28), GameTimeNightAccelerationScalar (29).
struct ScalarSend {
    std::optional<float> scalar;
    std::optional<float> night;
    bool empty() const { return !scalar && !night; }
};

/// The next bunch that moves a client holding `held` toward running at `scalar` and `night`; empty when it already
/// does. A value the GameState already holds fires nothing, so where the game instance's copy differs from it or is
/// unknown, another value goes first and the wanted one follows in the next bunch: `step` (non-zero) before a 0.0
/// scalar on a fresh GameState, and the night factor plus one before a night factor of 1.5 on one. From a fresh
/// GameState that is at most two bunches, and the first always carries a non-zero GameTimeScalar.
inline ScalarSend next_scalar_send(const HeldScalars& held, double scalar, double night, double step) {
    ScalarSend send;
    const auto want_scalar = static_cast<float>(scalar);
    if (want_scalar != held.replicated_scalar) send.scalar = want_scalar;
    else if (held.instance_scalar != static_cast<double>(want_scalar))
        send.scalar = static_cast<float>(step != scalar && step > 0 ? step : (scalar > 0 ? scalar + 1.0 : 6.0));
    const auto want_night = static_cast<float>(night);
    if (want_night != held.replicated_night) send.night = want_night;
    else if (held.instance_night != static_cast<double>(want_night))
        send.night = static_cast<float>(night + 1.0);
    return send;
}

/// What the client holds once `send` has arrived.
inline void apply(HeldScalars& held, const ScalarSend& send) {
    if (send.scalar) {
        if (*send.scalar != held.replicated_scalar) held.instance_scalar = *send.scalar;
        held.replicated_scalar = *send.scalar;
    }
    if (send.night) {
        if (*send.night != held.replicated_night) held.instance_night = *send.night;
        held.replicated_night = *send.night;
    }
}

/// Where a connection's game time comes from.
enum class TimeSource {
    Client,   // ClientSetTime(now, now) at login, then the client's own defaults, restated after the GameState open
    World,    // the server's world clock: stated at login, resent, scalars replicated
    Own,      // this connection's own clock (`!time ... me`)
};

/// One connection's time of day (ClientState::world_time): what its client was last told and how it advances it.
struct ConnectionTime {
    TimeSource source = TimeSource::Client;
    std::optional<WorldTime> model;   // set by the first ClientSetTime
    HeldScalars held;
    double next_resend = 0.0;         // synchronized seconds
    uint64_t world_epoch = 0;         // the world clock's last jump this client was told of
};

inline const char* source_name(TimeSource source) {
    switch (source) {
        case TimeSource::World: return "world clock";
        case TimeSource::Own: return "clock of this client alone (!time ... me)";
        default: return "client's own clock";
    }
}

}  // namespace aoc::world
