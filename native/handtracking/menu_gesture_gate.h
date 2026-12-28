#pragma once

// Engine-agnostic system menu gesture gate for PICO OS 5.13.7 (both Quest and Stock backends).
//
// PICO's XRShell triggers the system menu when a palm-facing fist opens, and recenters while
// that fist is held (reading HandState::Status bits kSystemGestureInProgress | kFistGesture |
// kReleaseGesture). In daily use, closing a fist while looking at the palm easily misfires.
//
// Modes (persist.pxr.quest_hand.menu_gesture):
//   - PICO  (default): passthrough, zero modification.
//   - QUEST          : dominant hand (default Right, synced with persist.pxr.hand_ext.dominant_hand)
//                      maps a deliberate palm-facing open-hand index pinch to XRShell's fist/release
//                      signal while blocking real fists; non-dominant hand suppresses fists while
//                      preserving open-hand palm-facing index pinch for XR_FB_hand_tracking_aim
//                      MENU_PRESSED synthesis. Middle/ring/little pinches are never modified.
//   - OFF            : suppresses kSystemGestureInProgress | kFistGesture on both hands.
//
// Pure header-only logic (host-testable with zero Android dependencies).

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>

#include "pico_handtracking_abi.h"

namespace qmenu {

enum class MenuGestureMode : int {
    PICO  = 0,
    QUEST = 1,
    OFF   = 2,
};

inline constexpr float kPi                     = 3.14159265358979323846f;
inline constexpr float kDegToRad               = kPi / 180.0f;
inline constexpr float kMinSegLen              = 1e-4f;
inline constexpr float kTimeEps                = 1e-4f; // 0.1 ms float32 boundary tolerance

// Hold duration required for a deliberate palm-facing open-hand index pinch before
// presenting the shell's fist signal (long enough to reject fist-closing transitions,
// short enough to keep quick menu pinches responsive).
inline constexpr float kConfirmSeconds         = 0.25f;
// Brief tolerance for 1-4 frame palm_facing boundary flicker during kPending so minor
// wrist jitter neither leaks a ghost click nor aborts an intentional menu pinch.
inline constexpr float kPendingAwayGraceSec    = 0.08f;
// Of middle/ring/little, this many curled fingers (>= 45 deg PIP/DIP and MCP) classify
// the hand as closing/fisted rather than open-hand pinching.
inline constexpr int   kClosedFingerCount      = 2;
// Minimum duration of the emitted shell fist signal so a brief confirmed pinch is not missed.
inline constexpr float kMinSignalSeconds       = 0.30f;
// Clean release pulse window after an emitted menu pinch finishes so XRShell reliably sees
// (kSystemGestureInProgress | kReleaseGesture, !kFistGesture) even if the user begins
// lowering their wrist during kSignalTail or resting fingers remain slightly past 40 deg.
inline constexpr float kReleasePulseSeconds    = 0.10f;
// Temporal break threshold matching QuestEngine::process_frame (250 ms).
inline constexpr float kMaxFrameDtSeconds      = 0.25f;

inline const char* mode_to_string(MenuGestureMode mode) {
    switch (mode) {
        case MenuGestureMode::QUEST: return "quest";
        case MenuGestureMode::OFF:   return "off";
        case MenuGestureMode::PICO:
        default:                     return "pico";
    }
}

namespace detail {

inline std::string normalize_ascii_token(const char* raw) {
    if (!raw) return {};
    const char* p = raw;
    while (*p != '\0' && std::isspace(static_cast<unsigned char>(*p))) ++p;
    const char* end = p + std::strlen(p);
    while (end > p && std::isspace(static_cast<unsigned char>(end[-1]))) --end;
    std::string out;
    out.reserve(static_cast<size_t>(end - p));
    for (const char* q = p; q < end; ++q) {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(*q))));
    }
    return out;
}

inline bool finite_vec(const Vectf& v) {
    return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
}

inline Vectf sub_vec(const Vectf& a, const Vectf& b) {
    return {a.x - b.x, a.y - b.y, a.z - b.z};
}

inline float dot_vec(const Vectf& a, const Vectf& b) {
    return a.x * b.x + a.y * b.y + a.z * b.z;
}

inline float norm_vec(const Vectf& a) {
    return std::sqrt(dot_vec(a, a));
}

inline float clamp_strength_cap(float v, float cap) {
    if (!std::isfinite(v) || v < 0.0f) return 0.0f;
    return (v > cap) ? cap : v;
}

inline bool joint_pos_ok(const HandJointsLocation& j) {
    return ((j.locationFlags & HandJointLocationBits::kPositionValid) != 0) &&
           finite_vec(j.pose.Position);
}

// Compute curl state for one non-index finger using the same PIP/DIP + MCP bend thresholds
// as stock libHandTracking.so sub_25DA6C (>= 45 deg). Fail-safe returns 1 on invalid joints
// so degraded tracking cannot falsely open the system menu.
inline int finger_curled_from_bones(const HandState& st,
                                    int meta, int prox, int interm, int dist, int tip) {
    if (!joint_pos_ok(st.BonePose[meta]) ||
        !joint_pos_ok(st.BonePose[prox]) ||
        !joint_pos_ok(st.BonePose[interm]) ||
        !joint_pos_ok(st.BonePose[dist]) ||
        !joint_pos_ok(st.BonePose[tip])) {
        return 1;
    }

    auto strict_angle = [](const Vectf& a, const Vectf& b, bool& ok) -> float {
        const float na = norm_vec(a);
        const float nb = norm_vec(b);
        if (!std::isfinite(na) || !std::isfinite(nb) || na < kMinSegLen || nb < kMinSegLen) {
            ok = false;
            return kPi * 0.5f;
        }
        const float c = std::clamp(dot_vec(a, b) / (na * nb), -1.0f, 1.0f);
        return std::acos(c);
    };

    const Vectf& p_meta   = st.BonePose[meta].pose.Position;
    const Vectf& p_prox   = st.BonePose[prox].pose.Position;
    const Vectf& p_interm = st.BonePose[interm].pose.Position;
    const Vectf& p_dist   = st.BonePose[dist].pose.Position;
    const Vectf& p_tip    = st.BonePose[tip].pose.Position;

    bool geom_ok = true;
    const float a_pip = strict_angle(sub_vec(p_prox, p_interm), sub_vec(p_dist, p_interm), geom_ok);
    const float a_dip = strict_angle(sub_vec(p_interm, p_dist), sub_vec(p_tip, p_dist), geom_ok);
    const float a_mcp = strict_angle(sub_vec(p_meta, p_prox), sub_vec(p_interm, p_prox), geom_ok);
    if (!geom_ok) {
        return 1;
    }

    const float bd  = kPi - 0.5f * (a_pip + a_dip);
    const float mcp = kPi - a_mcp;
    constexpr float kThreshRad = 45.0f * kDegToRad;
    return (bd >= kThreshRad && mcp >= kThreshRad) ? 1 : 0;
}

} // namespace detail

inline MenuGestureMode parse_mode_string(const char* raw) {
    const std::string tok = detail::normalize_ascii_token(raw);
    if (tok == "quest" || tok == "1") return MenuGestureMode::QUEST;
    if (tok == "off" || tok == "2")   return MenuGestureMode::OFF;
    return MenuGestureMode::PICO;
}

inline int parse_dominant_side_string(const char* raw) {
    const std::string tok = detail::normalize_ascii_token(raw);
    if (tok == "left" || tok == "0") return 0;
    return 1; // Default Right (matches OpenXR mm_layer default)
}

inline int count_curled_non_index_fingers(const HandState& st) {
    return detail::finger_curled_from_bones(st,
               XR_HAND_JOINT_MIDDLE_METACARPAL_EXT,
               XR_HAND_JOINT_MIDDLE_PROXIMAL_EXT,
               XR_HAND_JOINT_MIDDLE_INTERMEDIATE_EXT,
               XR_HAND_JOINT_MIDDLE_DISTAL_EXT,
               XR_HAND_JOINT_MIDDLE_TIP_EXT) +
           detail::finger_curled_from_bones(st,
               XR_HAND_JOINT_RING_METACARPAL_EXT,
               XR_HAND_JOINT_RING_PROXIMAL_EXT,
               XR_HAND_JOINT_RING_INTERMEDIATE_EXT,
               XR_HAND_JOINT_RING_DISTAL_EXT,
               XR_HAND_JOINT_RING_TIP_EXT) +
           detail::finger_curled_from_bones(st,
               XR_HAND_JOINT_LITTLE_METACARPAL_EXT,
               XR_HAND_JOINT_LITTLE_PROXIMAL_EXT,
               XR_HAND_JOINT_LITTLE_INTERMEDIATE_EXT,
               XR_HAND_JOINT_LITTLE_DISTAL_EXT,
               XR_HAND_JOINT_LITTLE_TIP_EXT);
}

struct MenuPinchGate {
    enum class Phase {
        kIdle,       // not index-pinching
        kOutside,    // index pinch began while palm was not facing user (VR drag/click stays intact)
        kPending,    // palm-facing open-hand index pinch awaiting confirmation
        kAccepted,   // confirmed menu/recenter pinch held until released
        kSignalTail, // released before kMinSignalSeconds elapsed; finishing pulse cleanly
        kBlocked,    // closed hand or re-pinch during tail; wait for release
    };

    struct Result {
        bool suppress_index_click = false;
        bool cap_pending_strength = false;
        bool hide_system_gesture  = false;
        bool clear_fist           = false;
        bool emit_menu_pinch      = false;
        bool assist_release       = false; // assert Sys | Release (and !Fist) for XRShell menu edge
    };

    Phase phase = Phase::kIdle;
    float held_s = 0.0f;
    float pending_away_s = 0.0f;
    float signal_left_s = 0.0f;
    float release_assist_left_s = 0.0f;

    void reset() {
        phase = Phase::kIdle;
        held_s = 0.0f;
        pending_away_s = 0.0f;
        signal_left_s = 0.0f;
        release_assist_left_s = 0.0f;
    }

    Result update(bool palm_facing, bool index_pinching, bool closed, float dt) {
        if (!std::isfinite(dt) || dt < 0.0f) {
            dt = 0.0f;
        } else if (dt > kMaxFrameDtSeconds) {
            // Break temporal state across tracking pauses so a single huge dt cannot falsely confirm.
            reset();
            dt = 0.0f;
        }

        // 1. Finishing minimum-duration shell pulse after an early release.
        if (phase == Phase::kSignalTail) {
            signal_left_s -= dt;
            if (signal_left_s > kTimeEps) {
                return {true, false, false, false, true, false};
            }
            signal_left_s = 0.0f;
            if (index_pinching) {
                phase = Phase::kBlocked;
                held_s = 0.0f;
                pending_away_s = 0.0f;
                return {true, false, palm_facing && closed, true, false, false};
            }
            phase = Phase::kIdle;
            held_s = 0.0f;
            pending_away_s = 0.0f;
            // Deliver a guaranteed (Sys=1, Fist=0, Release=1) edge when released open-handed,
            // even if the user already started lowering their wrist during kSignalTail.
            release_assist_left_s = !closed ? kReleasePulseSeconds : 0.0f;
            return {false, false, palm_facing && closed, true, false, release_assist_left_s > kTimeEps};
        }

        // 2. Confirmed menu/recenter pinch held until released.
        if (phase == Phase::kAccepted) {
            if (signal_left_s > kTimeEps) {
                signal_left_s -= dt;
                if (signal_left_s <= kTimeEps) signal_left_s = 0.0f;
            }
            if (index_pinching) {
                return {true, false, false, false, true, false};
            }
            held_s = 0.0f;
            pending_away_s = 0.0f;
            if (signal_left_s > kTimeEps) {
                phase = Phase::kSignalTail;
                return {true, false, false, false, true, false};
            }
            phase = Phase::kIdle;
            release_assist_left_s = !closed ? kReleasePulseSeconds : 0.0f;
            return {false, false, palm_facing && closed, true, false, release_assist_left_s > kTimeEps};
        }

        // 3. Decay post-release assist while remaining open & unpinched (do not cancel on palm_facing
        //    flicker or early wrist lowering so XRShell reliably catches the menu release edge).
        if (!index_pinching && !closed && release_assist_left_s > kTimeEps) {
            release_assist_left_s -= dt;
            if (release_assist_left_s <= kTimeEps) release_assist_left_s = 0.0f;
        } else {
            release_assist_left_s = 0.0f;
        }

        // 4. Not pinching -> idle; block closed-hand palm-facing gestures, leave open hand clean.
        if (!index_pinching) {
            phase = Phase::kIdle;
            held_s = 0.0f;
            pending_away_s = 0.0f;
            if (palm_facing && closed) {
                return {true, false, true, true, false, false};
            }
            return {false, false, false, true, false, release_assist_left_s > kTimeEps};
        }

        // 5. Pinching in non-accepted phases.
        if (phase == Phase::kBlocked) {
            return {true, false, palm_facing && closed, true, false, false};
        }

        // A pinch started while palm was NOT facing the user (normal VR click/drag) remains
        // intact even if the user rotates their wrist briefly into palm-facing view, while
        // hiding system gesture & fist bits so it can never fire the system menu or palm icon.
        if (phase == Phase::kOutside) {
            return {false, false, palm_facing, true, false, false};
        }

        if (phase == Phase::kPending) {
            if (closed) {
                phase = Phase::kBlocked;
                held_s = 0.0f;
                pending_away_s = 0.0f;
                return {true, false, palm_facing, true, false, false};
            }
            if (!palm_facing) {
                pending_away_s += dt;
                if (pending_away_s + kTimeEps >= kPendingAwayGraceSec) {
                    // User deliberately turned palm away without confirming -> hand off to outside pinch.
                    phase = Phase::kOutside;
                    held_s = 0.0f;
                    pending_away_s = 0.0f;
                    return {false, false, false, true, false, false};
                }
                // Brief boundary flicker: stay pending (pause held_s, keep click suppressed).
                return {true, true, false, true, false, false};
            }
            pending_away_s = 0.0f;
            held_s += dt;
            if (held_s + kTimeEps >= kConfirmSeconds) {
                phase = Phase::kAccepted;
                signal_left_s = kMinSignalSeconds;
                return {true, false, false, false, true, false};
            }
            return {true, true, false, true, false, false};
        }

        // Entering from kIdle with index_pinching == true.
        if (!palm_facing) {
            phase = Phase::kOutside;
            held_s = 0.0f;
            pending_away_s = 0.0f;
            return {false, false, false, true, false, false};
        }
        if (closed) {
            phase = Phase::kBlocked;
            held_s = 0.0f;
            pending_away_s = 0.0f;
            return {true, false, true, true, false, false};
        }
        phase = Phase::kPending;
        held_s = 0.0f;
        pending_away_s = 0.0f;
        return {true, true, false, true, false, false};
    }
};

class MenuGestureRouter {
public:
    void reset() {
        for (int h = 0; h < 2; ++h) {
            gates_[h].reset();
            last_ts_ns_[h] = 0;
        }
    }

    // Apply configured menu gesture policy in-place to one hand's HandState.
    // Pass explicit_dt_s >= 0.0f in unit tests, or < 0.0f to compute dt from SampleTimeStamp.
    void apply(int hand_idx,
               MenuGestureMode mode,
               int dominant_side,
               uint64_t engine_gen,
               HandState& st,
               float explicit_dt_s = -1.0f) {
        // Reject stale generation frames (e.g., if a pre-switch frame ever arrived late)
        // so last_engine_gen_ only moves forward and never clobbers the new backend's state.
        if (engine_gen < last_engine_gen_) {
            return;
        }
        const int norm_dom = (dominant_side == 0) ? 0 : 1;
        if (mode != last_mode_ || norm_dom != last_dominant_side_ || engine_gen > last_engine_gen_) {
            reset();
            last_mode_ = mode;
            last_dominant_side_ = norm_dom;
            last_engine_gen_ = engine_gen;
        }

        if (mode == MenuGestureMode::PICO || hand_idx < 0 || hand_idx > 1) {
            return;
        }

        uint16_t status = static_cast<uint16_t>(st.Status);
        if ((status & HandStatusBits::kHandTracked) == 0) {
            gates_[hand_idx].reset();
            last_ts_ns_[hand_idx] = 0;
            return;
        }

        if (mode == MenuGestureMode::OFF) {
            gates_[hand_idx].reset();
            last_ts_ns_[hand_idx] = 0;
            status &= static_cast<uint16_t>(~(HandStatusBits::kSystemGestureInProgress |
                                              HandStatusBits::kFistGesture));
            st.Status = static_cast<int16_t>(status);
            return;
        }

        // MenuGestureMode::QUEST
        const bool palm_facing = (status & HandStatusBits::kSystemGestureInProgress) != 0;
        const bool raw_fist    = (status & HandStatusBits::kFistGesture) != 0;
        const int  curled      = count_curled_non_index_fingers(st);
        const bool closed      = raw_fist || (curled >= kClosedFingerCount);

        // Non-dominant hand: block accidental fists (both XRShell and AIM MENU_PRESSED false triggers),
        // while preserving open-hand palm-facing index pinch for standard XR_FB_hand_tracking_aim
        // MENU_PRESSED synthesis.
        if (hand_idx != norm_dom) {
            gates_[hand_idx].reset();
            last_ts_ns_[hand_idx] = 0;
            status &= static_cast<uint16_t>(~HandStatusBits::kFistGesture);
            if (palm_facing && closed) {
                status &= static_cast<uint16_t>(~HandStatusBits::kSystemGestureInProgress);
            }
            st.Status = static_cast<int16_t>(status);
            return;
        }

        // Dominant hand: derive dt and run Quest-style pinch gate on index pinch only.
        float dt = 0.0f;
        if (explicit_dt_s >= 0.0f) {
            dt = explicit_dt_s;
        } else if (st.SampleTimeStamp > 0) {
            if (last_ts_ns_[hand_idx] > 0) {
                const double raw_dt = static_cast<double>(st.SampleTimeStamp - last_ts_ns_[hand_idx]) * 1e-9;
                if (raw_dt < 0.0 || raw_dt > static_cast<double>(kMaxFrameDtSeconds)) {
                    gates_[hand_idx].reset();
                    dt = 0.0f;
                } else {
                    dt = static_cast<float>(raw_dt);
                }
            }
            last_ts_ns_[hand_idx] = st.SampleTimeStamp;
        }

        const bool index_pinching = (status & HandStatusBits::kInputStateValid) != 0;
        const MenuPinchGate::Result res = gates_[hand_idx].update(palm_facing, index_pinching, closed, dt);

        if (res.suppress_index_click) {
            status &= static_cast<uint16_t>(~HandStatusBits::kInputStateValid);
            st.ClickType = static_cast<int16_t>(HandClickType::null_click);
            // Clear ONLY index pinch bit (bit 1); middle/ring/little (bits 2..4) stay untouched.
            st.Pinches = static_cast<int16_t>(static_cast<uint16_t>(st.Pinches) & static_cast<uint16_t>(~(1u << 1)));
            const float cap = res.cap_pending_strength ? 0.5f : 0.0f;
            st.ClickStrength = detail::clamp_strength_cap(st.ClickStrength, cap);
            st.AimActionValueOpenxr = detail::clamp_strength_cap(st.AimActionValueOpenxr, cap);
            st.PinchActionValueOpenxr[0] = detail::clamp_strength_cap(st.PinchActionValueOpenxr[0], cap);
            st.PinchStrength[1] = detail::clamp_strength_cap(st.PinchStrength[1], cap);
        }
        if (res.clear_fist) {
            status &= static_cast<uint16_t>(~HandStatusBits::kFistGesture);
        }
        if (res.hide_system_gesture) {
            status &= static_cast<uint16_t>(~HandStatusBits::kSystemGestureInProgress);
        }
        if (res.emit_menu_pinch) {
            status |= HandStatusBits::kSystemGestureInProgress | HandStatusBits::kFistGesture;
            status &= static_cast<uint16_t>(~HandStatusBits::kReleaseGesture);
        } else if (res.assist_release) {
            // Assert both Sys and Release (with Fist cleared above) so XRShell reliably opens
            // the menu even if the user began lowering their wrist during kSignalTail.
            status |= HandStatusBits::kSystemGestureInProgress | HandStatusBits::kReleaseGesture;
        }
        st.Status = static_cast<int16_t>(status);
    }

    MenuPinchGate::Phase phase_for_test(int hand_idx) const {
        return (hand_idx == 0 || hand_idx == 1) ? gates_[hand_idx].phase : MenuPinchGate::Phase::kIdle;
    }

private:
    MenuPinchGate gates_[2]{};
    int64_t last_ts_ns_[2] = {0, 0};
    MenuGestureMode last_mode_ = MenuGestureMode::PICO;
    int last_dominant_side_ = 1;
    uint64_t last_engine_gen_ = 0;
};

} // namespace qmenu
