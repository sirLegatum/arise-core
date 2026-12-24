#pragma once
// The clock an absolute time from this server is read on.
//
// `UAoCAbilityComponent::GetRemainingAbilityCooldown` does not ask
// `AGameStateBase::GetServerWorldTimeSeconds()`. It asks the *game instance*,
// and that is a different clock entirely: measured live it read 9115609
// while the game state's world time read 439 (docs/cooldown-clock.md). A
// cooldown stated on the world clock is therefore nine million seconds in the
// past, which the client clamps to zero -- no timer -- and treats as expired,
// which hands the spent charge straight back.
//
// `AAoCPlayerController::ClientSetTime(double NewGameTime, double
// NewSynchronizedTime)` is the only thing that sets it. Its implementation
// resolves the game instance and writes:
//
//     NewGameTime         -> +0x1F58, with the previous value kept at +0x1F70
//     NewSynchronizedTime -> +0x1F60, with the previous value kept at +0x1F68
//
// and the getter returns `max(previous, current)`. Both clocks then tick on
// their own: the synchronized one at real time, the game one at the world's
// time scalar, measured at six times real time.
//
// ## Two consequences that decide how this is used
//
// **The `max` is a guard one send deep.** A value below what the client
// already holds is held off once: the old value is kept and wins, and the
// clock stands still until the new one catches up. The tick advances only the
// current slot, so a second lower send is taken. Two equal sends leave exactly
// that value, whatever was held before (docs/time-of-day.md). A fresh client
// starts every clock at 9115200 -- exactly 105.5 days, compiled into its game
// instance's constructor (protocol-ref), 12:00 on the sky -- so a clock this
// server states has to start above that. GameClock starts at 1e7 with every
// server start and so goes back across a restart; the login send is doubled
// for that (send_client_time).
//
// **Every send writes both clocks.** So the synchronized parameter is always
// the server's clock at the moment of the send, never a stored value: a stale
// one stops every cooldown on the client for the gap, and a second one rolls
// it back.
//
// With config/world-time.json off this is sent at login only, both
// parameters the same value, as it always was -- but stated twice, since a
// relogging client may hold a later game time from an earlier session; the
// game clock then runs at the client's own rates. On the world clock the
// game time is the world's,
// stated twice at login, again every ten seconds as retail does and twice
// after a jump (net/game_server/world_time.inl).
#include "protocol/emit/bunch_writer.h"
#include "protocol/emit/rpc_parameters.h"
#include <cstdint>
#include <stdexcept>

namespace aoc::protocol::emit {

class ClientTimeCodec {
public:
    // The net cache index, read out of the running client with
    // `design generator AoCPlayerController
    //  --calibrate ClientReceiveStoragePayload=237`, which reproduces the two
    // independently verified indices 208 and 219 in the same listing.
    static constexpr uint32_t kClientSetTimeField = 260;

    /// The parameters of `ClientSetTime`: two doubles, in declaration order,
    /// each behind the bit that says it was written (docs/rpc-parameter-wire.md).
    /// Sending the bare doubles is what the client answers with
    /// `ReceivePropertiesForRPC - Mismatch read`, measured 2026-09-14.
    static BunchWriter set_time(double game_time, double synchronized_time) {
        if (!(game_time > 0.0) || !(synchronized_time > 0.0))
            throw std::invalid_argument("A client clock needs a positive time");
        BunchWriter out;
        RpcParameterWriter(out).float64(game_time).float64(synchronized_time);
        return out;
    }
};
}
