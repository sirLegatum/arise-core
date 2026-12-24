#pragma once
// The server's synchronized clock: Unix seconds, the one every absolute time on the server (cooldowns, gathering and
// spawn timers, plot phase ends, processing jobs, quests) is read on and every stored one persisted on (migration 233).
// The client reads these times on its own clock and casts them to float, so the codecs state them with to_client.
// docs/cooldown-clock.md "The server's clock (2026-09-30)", probe P1 (docs/crafting-wire.md "Probe P1").
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>

namespace aoc::world {

class GameClock {
public:
    /// What the client's clock reads when the process starts. The client casts absolute times to float, exact to the
    /// second only below 2^24 = 16777216, and starts its own instance clock at 9115200 (protocol-ref). Starting at 1e7
    /// keeps the client's clock exact for about 78 days of uptime. A restart moves it back; the login ClientSetTime is
    /// sent twice so the client's max(previous, current) guard does not hold the lower value off (send_client_time).
    static constexpr double kStartValue = 10'000'000.0;

    /// Seconds now: Unix time.
    static double seconds() {
        return std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count();
    }

    /// Unix seconds subtracted on the way to the client: whole seconds, fixed at first use for the life of the process.
    static int64_t epoch() { return epoch_value().load(std::memory_order_relaxed); }

    /// Tests only: fix the epoch, before anything is encoded. A test that compares an encoding with retail's captured
    /// bytes pins it at 0, so the times it gives are the client's own clock and come out bit for bit; going through a
    /// Unix value would round off their low bits (a 2^31 Unix time leaves 2^-22 s, retail's times carry 2^-29 s).
    static void pin_epoch_for_tests(int64_t value) { epoch_value().store(value, std::memory_order_relaxed); }

    /// The earliest time the client's clock can state: 1 s. Anything older (kStartValue seconds before boot, about
    /// 115 days) goes out as this rather than as a negative value, so 0 and below stay free for the sentinels and
    /// every value to_client sends comes back through from_client. The client only compares these against its own
    /// clock, where everything that old is equally long past.
    static constexpr double kEarliest = 1.0;

    /// A time as the client's clock states it. 0 and below ("never", "not yet") pass through as they are.
    static double to_client(double unix_seconds) {
        if (unix_seconds <= 0.0) return unix_seconds;
        const double client = unix_seconds - static_cast<double>(epoch());
        return client < kEarliest ? kEarliest : client;
    }

    /// A time the client stated on its clock, as Unix seconds: to_client undone (exactly, for any time from
    /// epoch() + kEarliest on; an older one came out as kEarliest and comes back as epoch() + kEarliest).
    static double from_client(double client_seconds) {
        return client_seconds > 0.0 ? client_seconds + static_cast<double>(epoch()) : client_seconds;
    }

    /// The same two for whole seconds, the int64 times the client's RPCs carry (plot phase ends, mayor commissions).
    /// Exact: Unix seconds and the client's clock both sit far below 2^53.
    static int64_t to_client_whole(int64_t unix_seconds) {
        return static_cast<int64_t>(to_client(static_cast<double>(unix_seconds)));
    }
    static int64_t from_client_whole(int64_t client_seconds) {
        return static_cast<int64_t>(from_client(static_cast<double>(client_seconds)));
    }

private:
    static std::atomic<int64_t>& epoch_value() {
        static std::atomic<int64_t> value{static_cast<int64_t>(std::floor(seconds())) - static_cast<int64_t>(kStartValue)};
        return value;
    }
};

}  // namespace aoc::world
