// The time of day (world/world_time.h, docs/time-of-day.md): the client's game clock against retail's numbers.
#include "world/game_clock.h"
#include "world/world_time.h"
#include "world/world_time_settings.h"
#undef NDEBUG
#include <cassert>
#include <cmath>
#include <iostream>

using namespace aoc::world;
namespace tod = aoc::world::time_of_day;

static bool near(double a, double b, double within) { return std::fabs(a - b) <= within; }

int main() {
    const TimeRates retail{};   // 6.0, 1.5, night 18 -> 6

    // ---- The hour: (G mod 86400) / 3600, no offset ------------------------------------------------------------
    assert(tod::hour_of(tod::kClientDefault) == 12.0);   // a fresh client sits at noon
    assert(tod::hour_of(tod::kBase) == 0.0);              // the world clock counts from midnight
    assert(near(tod::hour_of(103375692.046), 11.47, 0.01));   // retail's day example (Lance Bulk, Feb 5)
    assert(tod::clock_text(tod::kClientDefault) == "12:00");
    assert(tod::clock_text(tod::kBase + 14 * 3600 + 23 * 60 + 59.9) == "14:23");

    // ---- Night: 18:00 to 06:00, the ends of the range --------------------------------------------------------
    assert(tod::is_night(tod::kBase, retail));
    assert(tod::is_night(tod::kBase + 5.99 * 3600, retail));
    assert(!tod::is_night(tod::kBase + 6 * 3600, retail));
    assert(!tod::is_night(tod::kBase + 17.99 * 3600, retail));
    assert(tod::is_night(tod::kBase + 18 * 3600, retail));
    assert(tod::names_text(tod::kBase + 15 * 3600) == "Day, Afternoon");
    assert(tod::names_text(tod::kBase + 17.75 * 3600) == "Day, Evening, Dusk");
    assert(tod::names_text(tod::kBase + 6.25 * 3600) == "Day, Dawn, Morning");
    assert(tod::names_text(tod::kBase + 23 * 3600) == "Night");

    // ---- Rates: 6.0x by day, 9.0x by night (retail: 6.0009 over 25 day pairs, 9.0 over 33 night pairs) --------
    const double noon = tod::kBase + 12 * 3600;
    assert(near(tod::advance(noon, 10.0, retail) - noon, 60.0, 1e-6));
    const double two_am = tod::kBase + 2 * 3600;
    assert(near(tod::advance(two_am, 10.0, retail) - two_am, 90.0, 1e-6));
    // A whole game day is 43200/6 + 43200/9 = 12000 real seconds.
    assert(near(tod::real_day(retail), 12000.0, 1e-9));
    assert(near(tod::advance(noon, 12000.0, retail), noon + tod::kDay, 1e-6));
    assert(near(tod::advance(noon, 5 * 12000.0 + 10.0, retail), noon + 5 * tod::kDay + 60.0, 1e-6));

    // ---- Retail's 06:00 crossing: captures.zip marketplace_buy (game 165716281.810 at sync 13779537.396, 00:18)
    // to unstuck_death_dying pkt 1540 (game 165741028.203 at sync 13782521.859, 07:10:28.2) ----------------------
    {
        const double game = tod::advance(165716281.810, 13782521.859 - 13779537.396, retail);
        assert(near(tod::hour_of(game), 7.1745, 0.001));
        assert(near(game, 165741028.203, 0.5));
        // And back: the real time between them is the capture's.
        assert(near(tod::real_between(165716281.810, game, retail), 13782521.859 - 13779537.396, 1e-6));
    }
    // The crafting fixture pair, both by day: exactly 6.0 (171104436.128 / 14352548.818 -> 171123158.130 / 14355669.142).
    assert(near(tod::advance(171104436.128, 14355669.142 - 14352548.818, retail), 171123158.130, 0.5));

    // ---- The next time an hour comes round: always forward, at most a day ------------------------------------
    {
        const double at = tod::kBase + 10 * 3600 + 30;   // 10:00:30
        assert(tod::next_at_hour(at, 12) == tod::kBase + 12 * 3600);
        assert(tod::next_at_hour(at, 10) == tod::kBase + tod::kDay + 10 * 3600);   // just gone: tomorrow
        assert(tod::next_at_hour(at, 0) == tod::kBase + tod::kDay);
        assert(tod::next_at_hour(at, 24) == tod::kBase + tod::kDay);
        const double exact = tod::kBase + 12 * 3600;
        assert(tod::next_at_hour(exact, 12) == exact + tod::kDay);                    // strictly after
        for (double h = 0; h < 24; h += 0.25) {
            const double next = tod::next_at_hour(at, h);
            assert(next > at && next <= at + tod::kDay);
            assert(near(tod::hour_of(next), h, 1e-9));
        }
    }

    // ---- How long until an hour, in real time ----------------------------------------------------------------
    assert(near(tod::real_between(noon, tod::kBase + 18 * 3600, retail), 3600.0, 1e-6));        // 6 game h at 6x
    assert(near(tod::real_between(tod::kBase + 18 * 3600, tod::kBase + tod::kDay + 6 * 3600, retail), 4800.0, 1e-6));
    assert(std::isinf(tod::real_between(noon, noon + 60, {0.0, 1.5, 18, 6})));

    // ---- The world clock's base: deterministic, growing, above the client's default, below 2^31 ---------------
    {
        const double sync = tod::kCountsFrom + 9.78e6;   // GameClock on 2026-09-30
        const double base = tod::base_at(sync, retail);
        assert(base > tod::kClientDefault + 9.0 * 30 * 86400);   // a month of client uptime at 9x
        assert(base < tod::kInt32Limit);
        assert(tod::base_at(sync, retail) == base);
        assert(tod::base_at(sync + 1, retail) > base);
        // At the defaults a game day is 12000 real seconds, so kCountsFrom is 00:00 and every 12000 s is a day.
        assert(tod::base_at(tod::kCountsFrom, retail) == tod::kBase);
        assert(tod::base_at(0, retail) == tod::kBase);
        assert(near(tod::base_at(tod::kCountsFrom + 12000.0 * 833, retail), tod::kBase + 833 * tod::kDay, 1e-3));
        // Eight years on, still below 2^31 (at 7.2 game days a real day it is reached in about 8.7).
        assert(tod::base_at(sync + 8 * 365.0 * 86400, retail) < tod::kInt32Limit);
        // A frozen rate is no clock to count from: the defaults stand in.
        assert(tod::base_at(sync, {0.0, 1.5, 18, 6}) == base);
    }

    // ---- WorldTime: frozen stays put, set_rates is continuous, set_game moves it -----------------------------
    {
        WorldTime clock(noon, 1000.0, retail);
        assert(clock.game_at(1000.0) == noon);
        assert(near(clock.game_at(1010.0), noon + 60.0, 1e-6));

        clock.set_frozen(1010.0, true);
        assert(clock.scalar_to_send() == 0.0);
        assert(near(clock.game_at(1010.0), noon + 60.0, 1e-6));
        assert(near(clock.game_at(99999.0), noon + 60.0, 1e-6));
        clock.set_frozen(2000.0, false);
        assert(near(clock.game_at(2000.0), noon + 60.0, 1e-6));
        assert(near(clock.game_at(2010.0), noon + 120.0, 1e-6));

        const double before = clock.game_at(2020.0);
        clock.set_rates(2020.0, {60.0, 1.5, 18, 6});
        assert(near(clock.game_at(2020.0), before, 1e-6));                 // no jump
        assert(near(clock.game_at(2021.0), before + 60.0, 1e-6));          // ten times faster from there
        assert(clock.scalar_to_send() == 60.0);

        clock.set_game(3000.0, tod::kBase + 22 * 3600);
        assert(clock.game_at(3000.0) == tod::kBase + 22 * 3600);
        assert(near(clock.game_at(3001.0) - clock.game_at(3000.0), 90.0, 1e-6));   // night: 60 x 1.5
    }

    // ---- What a GM types --------------------------------------------------------------------------------------
    assert(tod::parse_hour("noon") == 12.0);
    assert(tod::parse_hour("Day") == 12.0);
    assert(tod::parse_hour("dawn") == 6.0);
    assert(tod::parse_hour("dusk") == 18.0);
    assert(tod::parse_hour("midnight") == 0.0);
    assert(tod::parse_hour("night") == 22.0);
    assert(tod::parse_hour("7") == 7.0);
    assert(tod::parse_hour("07:30") == 7.5);
    assert(tod::parse_hour("24") == 0.0);
    assert(!tod::parse_hour("24:30"));
    assert(!tod::parse_hour("25"));
    assert(!tod::parse_hour("7:5"));
    assert(!tod::parse_hour("7:60"));
    assert(!tod::parse_hour("freeze"));
    assert(!tod::parse_hour(""));
    assert(tod::duration_text(45) == "45 s");
    assert(tod::duration_text(8 * 60 + 10) == "8 min");
    assert(tod::duration_text(3600 + 5 * 60) == "1 h 05 min");
    assert(tod::duration_text(3 * 3600) == "3 h");

    // ---- The scalars a client holds, and what moves them ------------------------------------------------------
    {
        // A fresh GameState holds 0.0 and 1.5; what the game instance runs is unknown at the open, whatever an
        // earlier session in the same client process left there.
        HeldScalars held;
        assert(held.replicated_scalar == 0.0f && held.replicated_night == 1.5f);
        assert(std::isnan(held.instance_scalar) && std::isnan(held.instance_night));
        // The client's own defaults (or the world clock at them): 28 = 6.0 as retail's open carries it, and the
        // night factor by way of 2.5, since a 1.5 the GameState already holds would fire nothing.
        auto send = next_scalar_send(held, 6.0, 1.5, 6.0);
        assert(send.scalar && *send.scalar == 6.0f && send.night && *send.night == 2.5f);
        apply(held, send);
        assert(held.instance_scalar == 6.0 && held.replicated_scalar == 6.0f && held.instance_night == 2.5);
        send = next_scalar_send(held, 6.0, 1.5, 6.0);
        assert(!send.scalar && send.night && *send.night == 1.5f);
        apply(held, send);
        assert(held.instance_night == 1.5);
        assert(next_scalar_send(held, 6.0, 1.5, 6.0).empty());
        // A freeze once 6.0 is held: one bunch.
        send = next_scalar_send(held, 0.0, 1.5, 6.0);
        assert(send.scalar && *send.scalar == 0.0f && !send.night);
        apply(held, send);
        assert(held.instance_scalar == 0.0);
        assert(next_scalar_send(held, 0.0, 1.5, 6.0).empty());
    }
    {
        // A freeze on a GameState that still holds its 0.0: a first 0.0 would change nothing, so the speed goes
        // first and the 0.0 follows.
        HeldScalars held;
        auto send = next_scalar_send(held, 0.0, 1.5, 6.0);
        assert(send.scalar && *send.scalar == 6.0f && send.night && *send.night == 2.5f);
        apply(held, send);
        assert(held.instance_scalar == 6.0);
        send = next_scalar_send(held, 0.0, 1.5, 6.0);
        assert(send.scalar && *send.scalar == 0.0f && send.night && *send.night == 1.5f);
        apply(held, send);
        assert(held.instance_scalar == 0.0 && held.instance_night == 1.5);
        assert(next_scalar_send(held, 0.0, 1.5, 6.0).empty());
        // A new night factor travels on its own handle, and back again.
        send = next_scalar_send(held, 0.0, 3.0, 6.0);
        assert(!send.scalar && send.night && *send.night == 3.0f);
        apply(held, send);
        assert(held.instance_night == 3.0);
        send = next_scalar_send(held, 0.0, 1.5, 6.0);
        assert(send.night && *send.night == 1.5f);
        apply(held, send);
        assert(held.instance_night == 1.5);
        // A night factor other than the GameState's 1.5 goes in one bunch from the open.
        HeldScalars fresh;
        send = next_scalar_send(fresh, 60.0, 3.0, 60.0);
        assert(send.scalar && *send.scalar == 60.0f && send.night && *send.night == 3.0f);
        apply(fresh, send);
        assert(next_scalar_send(fresh, 60.0, 3.0, 60.0).empty());
    }
    {
        // An empty send changes nothing: the game instance's copies stay unknown, and are still owed.
        HeldScalars held;
        apply(held, ScalarSend{});
        assert(std::isnan(held.instance_scalar) && held.replicated_scalar == 0.0f);
        assert(!next_scalar_send(held, 6.0, 1.5, 6.0).empty());
    }
    {
        // Relogs in one client process (review of 2026-10-03): the game instance lives as long as the process and
        // only its constructor and the two OnReps write its copies; each session opens a fresh GameState, whose
        // OnChanged notify fires only on a value it does not hold. Whatever a session left, the next one's sends
        // -- at most two bunches -- leave the game instance running what that session wants.
        struct ClientProcess {
            double instance_scalar = 6.0, instance_night = 1.5;   // constructor protocol-ref / protocol-ref
            float state_scalar = 0.0f, state_night = 1.5f;
            void open_game_state() { state_scalar = 0.0f; state_night = 1.5f; }
            void receive(const ScalarSend& send) {
                if (send.scalar && *send.scalar != state_scalar) instance_scalar = state_scalar = *send.scalar;
                if (send.night && *send.night != state_night) instance_night = state_night = *send.night;
            }
        };
        const auto session = [](ClientProcess& client, double scalar, double night, double step) {
            client.open_game_state();
            HeldScalars held;
            int bunches = 0;
            for (auto send = next_scalar_send(held, scalar, night, step); !send.empty();
                 send = next_scalar_send(held, scalar, night, step)) {
                assert(bunches > 0 || (send.scalar && *send.scalar > 0.0f));   // a non-zero 28 first
                client.receive(send);
                apply(held, send);
                assert(++bunches <= 2);
            }
            assert(client.instance_scalar == scalar && client.instance_night == night);
            assert(held.instance_scalar == scalar && held.instance_night == night);
        };
        ClientProcess client;
        session(client, 6.0, 1.5, 6.0);      // a login on the client's own clock
        session(client, 0.0, 1.5, 6.0);      // `!time freeze me`, as a session of its own
        session(client, 6.0, 1.5, 6.0);      // relog: the sky runs again at 6x
        session(client, 60.0, 1.5, 60.0);    // `!time speed 60 me`
        session(client, 6.0, 1.5, 6.0);      // relog: 6x again, not 60x
        session(client, 60.0, 3.0, 60.0);    // `!time speed 60 3 me`
        session(client, 6.0, 1.5, 6.0);      // relog: the night factor back to 1.5 too
        session(client, 6.0, 4.0, 6.0);      // a world clock with nights of 4
        session(client, 0.0, 4.0, 6.0);      // relog onto it frozen
        session(client, 6.0, 1.5, 6.0);
    }

    // ---- Why a jump is stated twice -------------------------------------------------------------------------
    {
        // The client's setter (protocol-ref / protocol-ref): previous = current, current = new; the getter
        // max(previous, current); the tick advances only the current one.
        struct GuardedClock {
            double previous = tod::kClientDefault, current = tod::kClientDefault;
            void set(double value) { previous = current; current = value; }
            void tick(double amount) { current += amount; }
            double get() const { return std::max(previous, current); }
        };
        // A client still holding a later time from an earlier session: one lower send is held off ...
        GuardedClock held;
        held.set(2.0e8);
        held.set(1.7e8);
        assert(held.get() == 2.0e8);
        held.tick(60);
        assert(held.get() == 2.0e8);       // ... and the clock stands still while it catches up
        // ... and a second one is taken: the lower clock, as far as it ran since the first.
        held.set(1.7e8 + 60);
        assert(held.get() == 1.7e8 + 60);
        // Two equal sends leave exactly that value, whatever was held before.
        GuardedClock any;
        any.set(3.0e8);
        any.set(1.0e7);
        any.set(1.0e7);
        assert(any.get() == 1.0e7);

        // A relog on the client's own clock (why every login is stated twice): an hour of play at the client's
        // own rates runs its game clock about six game hours on, five past the synchronized clock by the relog,
        // so one ClientSetTime(now, now) after the relog is held off and the sky stands still for most of an hour.
        const double login = 9.98e6, relog = login + 3600.0 + 60.0;
        GuardedClock relogged;
        relogged.set(login);
        relogged.tick(tod::advance(login, 3600.0, retail) - login);
        const double ran_to = relogged.get();
        assert(ran_to > relog);
        GuardedClock once = relogged;
        once.set(relog);
        assert(once.get() == ran_to);
        assert(tod::real_between(relog, ran_to, retail) > 2900.0);   // standing still for most of the session
        relogged.set(relog);
        relogged.set(relog);
        assert(relogged.get() == relog);                             // twice: what the model says
    }

    // ---- config/world-time.json ------------------------------------------------------------------------------
    {
        // As shipped: on (2026-10-12), so the population gates judge the hour every client sees -- retail's night packs
        // stand at night, its day packs by day -- and every client runs the server's clock.
        std::vector<std::string> warnings;
        bool missing = true;
        const auto shipped = WorldTimeSettings::load(std::string(AOC_REPO_ROOT) + "/config/world-time.json",
                                                     &warnings, &missing);
        assert(!missing && warnings.empty());
        assert(shipped.enabled && !shipped.start_hour && !shipped.frozen);
        assert(shipped.rates() == TimeRates{});
        assert(shipped.resend_seconds == 10.0);
        // No file: the same.
        const auto absent = WorldTimeSettings::load("no-such-dir/world-time.json", nullptr, &missing);
        assert(missing && !absent.enabled && absent.rates() == TimeRates{});

        // Always day.
        auto day = WorldTimeSettings::from_json(
            nlohmann::json::parse(R"({"enabled": true, "start_hour": 12, "frozen": true})"), &warnings);
        assert(warnings.empty() && day.enabled && day.start_hour == 12.0 && day.frozen);
        day = WorldTimeSettings::from_json(nlohmann::json::parse(R"({"start_hour": "noon"})"), &warnings);
        assert(day.start_hour == 12.0);
        day = WorldTimeSettings::from_json(nlohmann::json::parse(R"({"start_hour": "6:30"})"), &warnings);
        assert(day.start_hour == 6.5);
        day = WorldTimeSettings::from_json(nlohmann::json::parse(R"({"start_hour": 24})"), &warnings);
        assert(day.start_hour == 0.0);
        assert(warnings.empty());

        // Wrong kinds keep their defaults, each said once.
        const auto bad = WorldTimeSettings::from_json(nlohmann::json::parse(
            R"({"enabled": "yes", "start_hour": 30, "scalar": 0, "night_scalar": -1, "resend_seconds": "often"})"),
            &warnings);
        assert(warnings.size() == 5);
        assert(!bad.enabled && !bad.start_hour && bad.scalar == 6.0 && bad.night_scalar == 1.5 &&
               bad.resend_seconds == 10.0);
        warnings.clear();
        const auto fast = WorldTimeSettings::from_json(
            nlohmann::json::parse(R"({"scalar": 60, "night_scalar": 1, "resend_seconds": 0})"), &warnings);
        assert(warnings.empty() && fast.scalar == 60.0 && fast.night_scalar == 1.0 && fast.resend_seconds == 0.0);
        // night_scalar 1: the clock runs evenly, a game day in 86400/60 = 1440 real seconds.
        assert(near(tod::real_day(fast.rates()), 1440.0, 1e-9));
    }

    // ---- The cycle as config values: day_minutes / night_minutes, retail's 120 and 80 ---------------------------
    {
        std::vector<std::string> warnings;
        const auto shipped = WorldTimeSettings::load(std::string(AOC_REPO_ROOT) + "/config/world-time.json", &warnings);
        assert(warnings.empty());
        assert(shipped.day_minutes() == 120.0 && shipped.night_minutes() == 80.0);   // exact, not near
        assert(shipped.scalar == 6.0 && shipped.night_scalar == 1.5);
        assert(near(tod::real_day(shipped.rates()), 200.0 * 60.0, 1e-9));              // 3 h 20 min

        // No keys at all: the same defaults, as scalars.
        const auto bare = WorldTimeSettings::from_json(nlohmann::json::object(), &warnings);
        assert(bare.day_minutes() == 120.0 && bare.night_minutes() == 80.0 && warnings.empty());

        // A different cycle: 60 min of day, 30 of night is 12x by day and 24x by night (a factor of 2).
        const auto quick = WorldTimeSettings::from_json(
            nlohmann::json::parse(R"({"day_minutes": 60, "night_minutes": 30})"), &warnings);
        assert(warnings.empty() && quick.scalar == 12.0 && quick.night_scalar == 2.0);
        assert(near(tod::real_day(quick.rates()), 90.0 * 60.0, 1e-9));
        // Walking the clock from 06:00 across the day lands on 18:00 after exactly day_minutes, and on 06:00 again
        // after night_minutes more -- the cycle the player sees, not just the scalars behind it.
        for (const auto& s : {shipped, quick}) {
            const double six = tod::kBase + 6 * 3600.0, eighteen = tod::kBase + 18 * 3600.0;
            assert(near(tod::advance(six, s.day_minutes() * 60.0, s.rates()), eighteen, 1e-6));
            assert(near(tod::advance(eighteen, s.night_minutes() * 60.0, s.rates()), six + tod::kDay, 1e-6));
            assert(!tod::is_night(tod::advance(six, s.day_minutes() * 60.0 - 1, s.rates()), s.rates()));
            assert(tod::is_night(tod::advance(six, s.day_minutes() * 60.0 + 1, s.rates()), s.rates()));
        }

        // The minutes win over scalars given beside them, and say so.
        warnings.clear();
        const auto both = WorldTimeSettings::from_json(
            nlohmann::json::parse(R"({"scalar": 1, "night_scalar": 5, "day_minutes": 120, "night_minutes": 80})"), &warnings);
        assert(both.scalar == 6.0 && both.night_scalar == 1.5 && warnings.size() == 2);
        // A scalar alone still works (a file written before the minutes keys).
        warnings.clear();
        const auto old = WorldTimeSettings::from_json(nlohmann::json::parse(R"({"scalar": 12})"), &warnings);
        assert(warnings.empty() && old.day_minutes() == 60.0 && old.night_minutes() == 40.0);
        // Wrong kinds and out-of-range lengths keep the defaults, each said once.
        warnings.clear();
        const auto wrong = WorldTimeSettings::from_json(
            nlohmann::json::parse(R"({"day_minutes": 0, "night_minutes": "long"})"), &warnings);
        assert(warnings.size() == 2 && wrong.day_minutes() == 120.0 && wrong.night_minutes() == 80.0);
        warnings.clear();
        const auto extreme = WorldTimeSettings::from_json(
            nlohmann::json::parse(R"({"day_minutes": 120, "night_minutes": 0.001})"), &warnings);   // factor > 100
        assert(warnings.size() == 1 && extreme.night_minutes() == 80.0);
        // Setting only one length leaves the other at its retail default (120 / 80), even when the other is invalid.
        warnings.clear();
        const auto day_only = WorldTimeSettings::from_json(nlohmann::json::parse(R"({"day_minutes": 60})"), &warnings);
        assert(warnings.empty() && day_only.day_minutes() == 60.0 && near(day_only.night_minutes(), 80.0, 1e-9));
        const auto night_only =
            WorldTimeSettings::from_json(nlohmann::json::parse(R"({"night_minutes": 40})"), &warnings);
        assert(warnings.empty() && night_only.day_minutes() == 120.0 && near(night_only.night_minutes(), 40.0, 1e-9));
        const auto day_with_bad_night = WorldTimeSettings::from_json(
            nlohmann::json::parse(R"({"day_minutes": 60, "night_minutes": 0})"), &warnings);
        assert(warnings.size() == 1 && day_with_bad_night.day_minutes() == 60.0 &&
               near(day_with_bad_night.night_minutes(), 80.0, 1e-9));
    }

    // ---- One clock for every zone, instance and process; a restart carries on ------------------------------------
    {
        // The world clock is a pure function of the synchronized clock (wall-clock Unix time, world/game_clock.h) and the rates: nothing a zone, an instance, a process or a run adds to it.
        const TimeRates rates = WorldTimeSettings{}.rates();
        const double sync = aoc::world::GameClock::seconds();
        assert(near(sync, std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count(), 1.0));
        // Two clients in different zones are told the world clock at their own login instants: each reads the same
        // curve, so the one who logs in later is told what the one before has been counting to.
        const WorldTime world(tod::base_at(sync, rates), sync, rates);
        const double zone_a_login = sync + 3.0, zone_b_login = sync + 90.0;
        const double told_a = world.game_at(zone_a_login), told_b = world.game_at(zone_b_login);
        assert(near(told_a, tod::base_at(zone_a_login, rates), 1e-6));
        assert(near(told_b, tod::base_at(zone_b_login, rates), 1e-6));
        // ... and the client advancing client A from its login to B's lands where B was told.
        assert(near(tod::advance(told_a, zone_b_login - zone_a_login, rates), told_b, 1e-6));
        // Another process built at another moment with the same rates agrees at every instant (community nodes).
        const WorldTime other_process(tod::base_at(sync + 5000.0, rates), sync + 5000.0, rates);
        for (double at = sync + 6000.0; at < sync + 6000.0 + 30000.0; at += 777.0)
            assert(near(other_process.game_at(at), world.game_at(at), 1e-3));
        // A restart is the same: a server stopped for 40 minutes and built again states the time the first would have.
        const WorldTime restarted(tod::base_at(sync + 2400.0, rates), sync + 2400.0, rates);
        assert(near(restarted.game_at(sync + 2400.0), world.game_at(sync + 2400.0), 1e-3));
        assert(restarted.game_at(sync + 2400.0) > told_b);   // never goes back
        // Also across a night/day boundary and a whole number of cycles.
        for (const double gap : {7200.0, 7201.0, 12000.0, 12000.0 * 3 + 4799.0}) {
            const WorldTime later(tod::base_at(sync + gap, rates), sync + gap, rates);
            assert(near(later.game_at(sync + gap + 1.0), world.game_at(sync + gap + 1.0), 1e-3));
        }
        // GM !time set / freeze / speed (net/game_server/time_commands.inl) are edits of this one object and stay
        // exact on top of it.
        WorldTime gm(tod::base_at(sync, rates), sync, rates);
        gm.set_game(sync + 10.0, tod::next_at_hour(gm.game_at(sync + 10.0), 12.0));
        assert(near(tod::hour_of(gm.game_at(sync + 10.0)), 12.0, 1e-9));
        gm.set_frozen(sync + 20.0, true);
        assert(gm.game_at(sync + 5000.0) == gm.game_at(sync + 20.0) && gm.scalar_to_send() == 0.0);
        gm.set_frozen(sync + 30.0, false);
        gm.set_rates(sync + 30.0, {60.0, 1.0, 18, 6});
        assert(near(gm.game_at(sync + 40.0) - gm.game_at(sync + 30.0), 600.0, 1e-6));
    }

    std::cout << "world time: a game day is " << tod::real_day(retail) << " real s; base now "
              << tod::clock_text(tod::base_at(tod::kCountsFrom + 9.78e6, retail)) << "\n";
    return 0;
}
