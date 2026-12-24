// Holds the bodies moved out of crowd_control_state_codec.h.
// The header's own file comment explains the thing.
#include "protocol/emit/crowd_control_state_codec.h"
#include "world/game_clock.h"

#include <algorithm>
#include <stdexcept>

namespace aoc::protocol::emit {

std::optional<double> CrowdControlStateCodec::end_lead(uint8_t request) {
        if (request == static_cast<uint8_t>(CrowdControlAnimationRequest::kStunned)) return kStunEndLead;
        if (request == static_cast<uint8_t>(CrowdControlAnimationRequest::kTripped)) return kTripEndLead;
        return std::nullopt;
}

CrowdControlState CrowdControlStateCodec::combined(const std::vector<StandingLock>& standing) {
        CrowdControlState state;
        const StandingLock* animating = nullptr;
        for (const auto& lock : standing) {
            state.status_flags |= lock.applied_status;
            if (lock.snares && lock.snare_value > state.snare_value) state.snare_value = lock.snare_value;
            if (!end_lead(lock.animation_request)
                && lock.animation_request != static_cast<uint8_t>(CrowdControlAnimationRequest::kCustom)) continue;
            if (!animating || lock.priority > animating->priority) {
                animating = &lock;
            } else if (lock.priority == animating->priority) {
                const double lock_end = lock.start + lock.duration;
                const double animating_end = animating->start + animating->duration;
                if (lock_end > animating_end) animating = &lock;
            }
        }
        if (animating) {
            state.animation_request = animating->animation_request;
            state.record_to_animate = static_cast<int64_t>(animating->record_id);
            state.sync_start = animating->start;
            state.duration = animating->duration;
            // Never before the start: a lock shorter than its lead -- a
            // Tank's 2.0 s Tremoring Strike without its passive -- ends its
            // animation at once. Both captured trips are 3.108 s, so how
            // retail places the end of a shorter one is not read.
            // Custom reads its montage from the record; native14610B424 computes its end after playing it.
            if (const auto lead = end_lead(animating->animation_request))
                state.end_anim_time = std::max(animating->start, animating->start + animating->duration - *lead);
        }
        return state;
}

BunchWriter CrowdControlStateCodec::properties(const CrowdControlState& state) {
        BunchWriter body;
        body.write_bit(0);   // checksums disabled, as every other property stream here
        body.write_sip(kStatusFlags);
        body.write_uint8(state.status_flags);
        body.write_sip(kAnimationRequest);
        body.write_uint8(state.animation_request);
        body.write_sip(kRecordToAnimate);
        body.write_uint64(static_cast<uint64_t>(state.record_to_animate));
        body.write_sip(kSyncStartAnimTime);
        body.write_double(aoc::world::GameClock::to_client(state.sync_start));
        body.write_sip(kDuration);
        body.write_float(state.duration);
        body.write_sip(kEndAnimTime);
        body.write_double(aoc::world::GameClock::to_client(state.end_anim_time));
        body.write_sip(0);   // the property terminator
        return body;
}

BunchWriter CrowdControlStateCodec::displacement_properties(uint8_t status_flags,
                                                            const CrowdControlDisplacement& state) {
    BunchWriter body;
    body.write_bit(0);
    body.write_sip(kStatusFlags);
    body.write_uint8(status_flags);
    body.write_sip(kOverrideClientAuthMovement);
    body.write_bit(state.override_client_auth_movement);
    body.write_sip(kRecordToDisplace);
    body.write_uint64(static_cast<uint64_t>(state.record_to_displace));
    for (size_t word = 0; word < state.instigator_guid.size(); ++word) {
        body.write_sip(kPushInstigatorGuid + static_cast<uint32_t>(word));
        body.write_uint32(state.instigator_guid[word]);
    }
    for (size_t word = 0; word < state.source_guid.size(); ++word) {
        body.write_sip(kPushSourceGuid + static_cast<uint32_t>(word));
        body.write_uint32(state.source_guid[word]);
    }
    body.write_sip(kSyncStartPushTime);
    body.write_double(aoc::world::GameClock::to_client(state.sync_start));
    body.write_sip(kInitialOriginRotation);
    for (const auto coordinate : state.origin_rotation_xyz) body.write_double(coordinate);
    body.write_sip(kInitialOriginTranslation);
    for (const auto coordinate : state.origin_translation) body.write_double(coordinate);
    body.write_sip(0);
    return body;
}

BunchWriter CrowdControlStateCodec::component_at_displacement(uint64_t component_guid, uint32_t server_id,
                                                              uint32_t randomizer, uint8_t status_flags,
                                                              const CrowdControlDisplacement& state) {
    if (!component_guid) throw std::invalid_argument("A crowd-control state needs its component");
    return CharacterInfoCodec::block({component_guid, server_id, randomizer},
                                     displacement_properties(status_flags, state));
}

BunchWriter CrowdControlStateCodec::snare_properties(uint8_t status_flags, float snare_value) {
        BunchWriter body;
        body.write_bit(0);
        body.write_sip(kStatusFlags);
        body.write_uint8(status_flags);
        body.write_sip(kSnareValue);
        body.write_float(snare_value);
        body.write_sip(0);
        return body;
}

BunchWriter CrowdControlStateCodec::snare_value_properties(float snare_value) {
        BunchWriter body;
        body.write_bit(0);
        body.write_sip(kSnareValue);
        body.write_float(snare_value);
        body.write_sip(0);
        return body;
}

BunchWriter CrowdControlStateCodec::component_at_snare(uint64_t component_guid, uint32_t server_id, uint32_t randomizer,
                                                      uint8_t status_flags, float snare_value) {
        if (!component_guid) throw std::invalid_argument("A crowd-control state needs its component");
        return CharacterInfoCodec::block({component_guid, server_id, randomizer},
                                         snare_properties(status_flags, snare_value));
}

BunchWriter CrowdControlStateCodec::component_at_snare_value(uint64_t component_guid, uint32_t server_id, uint32_t randomizer,
                                                            float snare_value) {
        if (!component_guid) throw std::invalid_argument("A crowd-control state needs its component");
        return CharacterInfoCodec::block({component_guid, server_id, randomizer},
                                         snare_value_properties(snare_value));
}

}  // namespace aoc::protocol::emit
