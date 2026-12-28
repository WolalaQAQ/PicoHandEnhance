// Host unit tests for native/handtracking/menu_gesture_gate.h
// Verifies PICO/QUEST/OFF modes, dominant vs non-dominant hand synergy with
// XR_FB_hand_tracking_aim MENU_PRESSED, non-index pinch preservation, fist blocking,
// confirmation & minimum-pulse timing, release assist, timestamp jumps, tracking drops,
// and engine/mode switch resets.

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "menu_gesture_gate.h"

namespace {

int g_checks = 0;

#define CHECK(cond)                                                                         \
    do {                                                                                    \
        ++g_checks;                                                                         \
        if (!(cond)) {                                                                      \
            std::fprintf(stderr, "FAIL at %s:%d: %s\n", __FILE__, __LINE__, #cond);         \
            std::exit(1);                                                                   \
        }                                                                                   \
    } while (0)

void set_finger_bones(HandState& st, int meta, int prox, int interm, int dist, int tip, bool curled, float x_off) {
    auto put = [&](int idx, float x, float y, float z) {
        st.BonePose[idx].locationFlags = HandJointLocationBits::kAllValidTracked;
        st.BonePose[idx].pose.Orientation = {0.0f, 0.0f, 0.0f, 1.0f};
        st.BonePose[idx].pose.Position = {x, y, z};
        st.BonePose[idx].radius = kDefaultJointRadiusMeters;
    };
    if (!curled) {
        // Straight along -Z (0 deg bend at MCP, PIP, DIP)
        put(meta,   x_off, 0.0f,  0.00f);
        put(prox,   x_off, 0.0f, -0.04f);
        put(interm, x_off, 0.0f, -0.08f);
        put(dist,   x_off, 0.0f, -0.11f);
        put(tip,    x_off, 0.0f, -0.13f);
    } else {
        // 90 deg curl at MCP, 90 deg at PIP, 90 deg at DIP (inward toward -Y then +Z)
        put(meta,   x_off,  0.00f,  0.00f);
        put(prox,   x_off,  0.00f, -0.04f);
        put(interm, x_off, -0.04f, -0.04f);
        put(dist,   x_off, -0.04f, -0.01f);
        put(tip,    x_off, -0.01f, -0.01f);
    }
}

HandState make_hand_state(int hand_idx,
                          bool tracked,
                          bool palm_facing,
                          bool index_pinching,
                          bool mid_curled,
                          bool rng_curled,
                          bool pnk_curled,
                          bool raw_fist = false,
                          bool raw_release = false,
                          int64_t ts_ns = 0,
                          bool stock_like = false) {
    HandState st{};
    st.SampleTimeStamp = ts_ns;
    st.OutputTimeStamp = ts_ns;
    st.HandType = (hand_idx == 0) ? SkeletonType::HandLeft : SkeletonType::HandRight;
    st.HandScale = 1.0f;

    if (!tracked) {
        st.Status = 0;
        st.ClickType = static_cast<int16_t>(HandClickType::null_click);
        return st;
    }

    for (int j = 0; j < 26; ++j) {
        st.BonePose[j].locationFlags = HandJointLocationBits::kAllValidTracked;
        st.BonePose[j].pose.Orientation = {0.0f, 0.0f, 0.0f, 1.0f};
        st.BonePose[j].pose.Position = {0.0f, 0.0f, -0.01f * static_cast<float>(j)};
        st.BonePose[j].radius = kDefaultJointRadiusMeters;
    }
    set_finger_bones(st, 11, 12, 13, 14, 15, mid_curled, 0.00f);
    set_finger_bones(st, 16, 17, 18, 19, 20, rng_curled, 0.02f);
    set_finger_bones(st, 21, 22, 23, 24, 25, pnk_curled, 0.04f);

    uint16_t status = HandStatusBits::kHandTracked | HandStatusBits::kRayValid;
    if (palm_facing)    status |= HandStatusBits::kSystemGestureInProgress;
    if (index_pinching) status |= HandStatusBits::kInputStateValid;
    if (raw_fist)       status |= HandStatusBits::kFistGesture;
    if (raw_release)    status |= HandStatusBits::kReleaseGesture;
    st.Status = static_cast<int16_t>(status);

    st.ClickStrength = index_pinching ? 1.0f : 0.75f;
    st.ClickType = index_pinching ? static_cast<int16_t>(HandClickType::pinch_click)
                                  : static_cast<int16_t>(HandClickType::null_click);
    st.AimActionReadyOpenxr = true;
    st.AimActionValueOpenxr = st.ClickStrength;
    if (!stock_like) {
        st.Pinches = index_pinching ? static_cast<int16_t>(1 << 1) : 0;
        st.PinchStrength[1] = st.ClickStrength;
        st.PinchActionReadyOpenxr[0] = true;
        st.PinchActionValueOpenxr[0] = st.ClickStrength;
    }
    return st;
}

void test_parsers_and_curl_counter() {
    using namespace qmenu;
    CHECK(parse_mode_string(nullptr) == MenuGestureMode::PICO);
    CHECK(parse_mode_string("") == MenuGestureMode::PICO);
    CHECK(parse_mode_string("pico") == MenuGestureMode::PICO);
    CHECK(parse_mode_string("0") == MenuGestureMode::PICO);
    CHECK(parse_mode_string("quest") == MenuGestureMode::QUEST);
    CHECK(parse_mode_string(" QUEST ") == MenuGestureMode::QUEST);
    CHECK(parse_mode_string("1") == MenuGestureMode::QUEST);
    CHECK(parse_mode_string("off") == MenuGestureMode::OFF);
    CHECK(parse_mode_string(" OFF ") == MenuGestureMode::OFF);
    CHECK(parse_mode_string("2") == MenuGestureMode::OFF);
    CHECK(parse_mode_string("bogus") == MenuGestureMode::PICO);

    CHECK(parse_dominant_side_string(nullptr) == 1);
    CHECK(parse_dominant_side_string("") == 1);
    CHECK(parse_dominant_side_string("auto") == 1);
    CHECK(parse_dominant_side_string("right") == 1);
    CHECK(parse_dominant_side_string("left") == 0);
    CHECK(parse_dominant_side_string(" LEFT ") == 0);
    CHECK(parse_dominant_side_string("0") == 0);

    HandState open = make_hand_state(1, true, true, false, false, false, false);
    CHECK(count_curled_non_index_fingers(open) == 0);
    HandState one = make_hand_state(1, true, true, false, true, false, false);
    CHECK(count_curled_non_index_fingers(one) == 1);
    HandState two = make_hand_state(1, true, true, false, true, true, false);
    CHECK(count_curled_non_index_fingers(two) == 2);
    HandState three = make_hand_state(1, true, true, false, true, true, true);
    CHECK(count_curled_non_index_fingers(three) == 3);

    // Invalid locationFlags or NaN must fail-safe to curled (count == 3)
    HandState bad = open;
    bad.BonePose[XR_HAND_JOINT_MIDDLE_TIP_EXT].locationFlags = 0;
    bad.BonePose[XR_HAND_JOINT_RING_TIP_EXT].pose.Position.x = NAN;
    bad.BonePose[XR_HAND_JOINT_LITTLE_TIP_EXT].pose.Position = bad.BonePose[XR_HAND_JOINT_LITTLE_DISTAL_EXT].pose.Position;
    CHECK(count_curled_non_index_fingers(bad) == 3);
}

void test_pico_and_off_modes() {
    using namespace qmenu;
    MenuGestureRouter router;

    // PICO mode: byte-for-byte passthrough
    HandState orig = make_hand_state(1, true, true, true, true, true, true, /*raw_fist=*/true);
    orig.Pinches |= static_cast<int16_t>(1 << 2);
    orig.PinchStrength[2] = 0.85f;
    HandState st = orig;
    router.apply(1, MenuGestureMode::PICO, 1, 1, st, 1.0f / 60.0f);
    CHECK(std::memcmp(&st, &orig, sizeof(HandState)) == 0);

    // OFF mode: clears sys + fist on BOTH hands while preserving all click/pinch fields
    for (int h = 0; h < 2; ++h) {
        HandState s = make_hand_state(h, true, true, true, true, true, true, /*raw_fist=*/true);
        s.Pinches |= static_cast<int16_t>(1 << 3);
        s.PinchStrength[3] = 0.9f;
        router.apply(h, MenuGestureMode::OFF, 1, 1, s, 1.0f / 60.0f);
        const uint16_t bits = static_cast<uint16_t>(s.Status);
        CHECK((bits & HandStatusBits::kHandTracked) != 0);
        CHECK((bits & HandStatusBits::kInputStateValid) != 0);
        CHECK((bits & HandStatusBits::kSystemGestureInProgress) == 0);
        CHECK((bits & HandStatusBits::kFistGesture) == 0);
        CHECK(s.ClickStrength == 1.0f);
        CHECK(s.ClickType == static_cast<int16_t>(HandClickType::pinch_click));
        CHECK((s.Pinches & (1 << 1)) != 0);
        CHECK((s.Pinches & (1 << 3)) != 0);
        CHECK(std::fabs(s.PinchStrength[1] - 1.0f) < 1e-5f);
        CHECK(std::fabs(s.PinchStrength[3] - 0.9f) < 1e-5f);
    }
}

void test_quest_dominant_short_pinch_and_recenter() {
    using namespace qmenu;
    MenuGestureRouter router;
    constexpr float dt = 0.05f; // 20 Hz steps for exact arithmetic

    // 1) Open palm approaching pinch (not yet pinching): kSystemGestureInProgress kept,
    //    ClickStrength / PinchStrength[1] NOT clamped to 0.5!
    HandState idle = make_hand_state(1, true, true, false, false, false, false, false, true);
    router.apply(1, MenuGestureMode::QUEST, 1, 1, idle, dt);
    CHECK((static_cast<uint16_t>(idle.Status) & HandStatusBits::kSystemGestureInProgress) != 0);
    CHECK((static_cast<uint16_t>(idle.Status) & HandStatusBits::kFistGesture) == 0);
    CHECK(std::fabs(idle.ClickStrength - 0.75f) < 1e-5f);
    CHECK(std::fabs(idle.PinchStrength[1] - 0.75f) < 1e-5f);

    // 2) Start deliberate palm-facing open index pinch: enters kPending on frame 0 (held=0),
    //    then frames 1..4 reach held=0.20s (< 0.25s): still kPending, click blocked, no fist yet.
    for (int f = 0; f < 5; ++f) {
        HandState s = make_hand_state(1, true, true, true, false, false, false, false, false);
        router.apply(1, MenuGestureMode::QUEST, 1, 1, s, dt);
        CHECK(router.phase_for_test(1) == MenuPinchGate::Phase::kPending);
        const uint16_t bits = static_cast<uint16_t>(s.Status);
        CHECK((bits & HandStatusBits::kInputStateValid) == 0);
        CHECK((bits & HandStatusBits::kFistGesture) == 0);
        CHECK((bits & HandStatusBits::kSystemGestureInProgress) != 0);
        CHECK(s.ClickType == static_cast<int16_t>(HandClickType::null_click));
        CHECK((s.Pinches & (1 << 1)) == 0);
        CHECK(s.ClickStrength <= 0.5f + 1e-5f);
        CHECK(s.PinchStrength[1] <= 0.5f + 1e-5f);
    }

    // 3) Frame 5 (held=0.25s >= kConfirmSeconds): enters kAccepted, emits Sys|Fist & clears Release & index click.
    HandState acc = make_hand_state(1, true, true, true, false, false, false, false, true);
    router.apply(1, MenuGestureMode::QUEST, 1, 1, acc, dt);
    CHECK(router.phase_for_test(1) == MenuPinchGate::Phase::kAccepted);
    {
        const uint16_t bits = static_cast<uint16_t>(acc.Status);
        CHECK((bits & HandStatusBits::kSystemGestureInProgress) != 0);
        CHECK((bits & HandStatusBits::kFistGesture) != 0);
        CHECK((bits & HandStatusBits::kReleaseGesture) == 0);
        CHECK((bits & HandStatusBits::kInputStateValid) == 0);
        CHECK(acc.ClickStrength == 0.0f);
        CHECK(acc.PinchStrength[1] == 0.0f);
        CHECK(acc.PinchActionValueOpenxr[0] == 0.0f);
        CHECK(acc.AimActionValueOpenxr == 0.0f);
    }

    // 4) Release immediately on next frame -> enters kSignalTail for remaining 0.30s pulse.
    //    (1st release frame decrements signal_left 0.30 -> 0.25, then 5 more frames hit 0.00.)
    for (int f = 0; f < 5; ++f) {
        HandState s = make_hand_state(1, true, true, false, false, false, false, false, false);
        router.apply(1, MenuGestureMode::QUEST, 1, 1, s, dt);
        CHECK(router.phase_for_test(1) == MenuPinchGate::Phase::kSignalTail);
        const uint16_t bits = static_cast<uint16_t>(s.Status);
        CHECK((bits & HandStatusBits::kSystemGestureInProgress) != 0);
        CHECK((bits & HandStatusBits::kFistGesture) != 0);
        CHECK((bits & HandStatusBits::kReleaseGesture) == 0);
    }

    // Next frame finishes tail -> transitions to kIdle with Sys=1, Fist=0, Release=1 (assist_release)
    // EVEN IF the user already started lowering their wrist (palm_facing = false) during kSignalTail!
    HandState rel = make_hand_state(1, true, /*palm_facing=*/false, false, false, false, false, false, /*raw_release=*/false);
    router.apply(1, MenuGestureMode::QUEST, 1, 1, rel, dt);
    CHECK(router.phase_for_test(1) == MenuPinchGate::Phase::kIdle);
    {
        const uint16_t bits = static_cast<uint16_t>(rel.Status);
        CHECK((bits & HandStatusBits::kSystemGestureInProgress) != 0);
        CHECK((bits & HandStatusBits::kFistGesture) == 0);
        CHECK((bits & HandStatusBits::kReleaseGesture) != 0);
    }
    // Assist stays alive for kReleasePulseSeconds (0.10s), then decays cleanly back to raw palm_facing=false.
    HandState rel2 = make_hand_state(1, true, false, false, false, false, false, false, false);
    router.apply(1, MenuGestureMode::QUEST, 1, 1, rel2, dt); // 0.10 -> 0.05
    CHECK((static_cast<uint16_t>(rel2.Status) & HandStatusBits::kSystemGestureInProgress) != 0);
    CHECK((static_cast<uint16_t>(rel2.Status) & HandStatusBits::kReleaseGesture) != 0);
    HandState rel3 = make_hand_state(1, true, false, false, false, false, false, false, false);
    router.apply(1, MenuGestureMode::QUEST, 1, 1, rel3, dt); // 0.05 -> 0.00
    CHECK((static_cast<uint16_t>(rel3.Status) & HandStatusBits::kSystemGestureInProgress) == 0);
    CHECK((static_cast<uint16_t>(rel3.Status) & HandStatusBits::kReleaseGesture) == 0);

    // 5) Long hold (recenter): confirm (6 frames), hold 1.0s (20 frames, even while turning palm away),
    //    then release -> exits kAccepted directly to kIdle with ZERO tail delay.
    for (int f = 0; f < 6; ++f) {
        HandState s = make_hand_state(1, true, true, true, false, false, false);
        router.apply(1, MenuGestureMode::QUEST, 1, 1, s, dt);
    }
    CHECK(router.phase_for_test(1) == MenuPinchGate::Phase::kAccepted);
    for (int f = 0; f < 20; ++f) {
        // Turning palm slightly away mid-recenter stays latched until release
        HandState s = make_hand_state(1, true, (f < 10), true, false, false, false);
        router.apply(1, MenuGestureMode::QUEST, 1, 1, s, dt);
        CHECK(router.phase_for_test(1) == MenuPinchGate::Phase::kAccepted);
        const uint16_t bits = static_cast<uint16_t>(s.Status);
        CHECK((bits & HandStatusBits::kSystemGestureInProgress) != 0);
        CHECK((bits & HandStatusBits::kFistGesture) != 0);
    }
    HandState done = make_hand_state(1, true, true, false, false, false, false);
    router.apply(1, MenuGestureMode::QUEST, 1, 1, done, dt);
    CHECK(router.phase_for_test(1) == MenuPinchGate::Phase::kIdle);
    CHECK((static_cast<uint16_t>(done.Status) & HandStatusBits::kFistGesture) == 0);
}

void test_quest_repinch_during_tail_blocks_until_release() {
    using namespace qmenu;
    MenuGestureRouter router;
    constexpr float dt = 0.05f;

    for (int f = 0; f < 6; ++f) {
        HandState s = make_hand_state(1, true, true, true, false, false, false);
        router.apply(1, MenuGestureMode::QUEST, 1, 1, s, dt);
    }
    CHECK(router.phase_for_test(1) == MenuPinchGate::Phase::kAccepted);

    // Release -> enters kSignalTail
    HandState r1 = make_hand_state(1, true, true, false, false, false, false);
    router.apply(1, MenuGestureMode::QUEST, 1, 1, r1, dt);
    CHECK(router.phase_for_test(1) == MenuPinchGate::Phase::kSignalTail);

    // Re-pinch before tail finishes: stays in kSignalTail until signal_left expires, then goes to kBlocked
    for (int f = 0; f < 4; ++f) {
        HandState s = make_hand_state(1, true, true, true, false, false, false);
        router.apply(1, MenuGestureMode::QUEST, 1, 1, s, dt);
        CHECK(router.phase_for_test(1) == MenuPinchGate::Phase::kSignalTail);
    }
    HandState tail_end = make_hand_state(1, true, true, true, false, false, false);
    router.apply(1, MenuGestureMode::QUEST, 1, 1, tail_end, dt);
    CHECK(router.phase_for_test(1) == MenuPinchGate::Phase::kBlocked);
    CHECK((static_cast<uint16_t>(tail_end.Status) & HandStatusBits::kFistGesture) == 0);
    CHECK((static_cast<uint16_t>(tail_end.Status) & HandStatusBits::kInputStateValid) == 0);
}

void test_quest_fist_and_outside_blocking() {
    using namespace qmenu;
    MenuGestureRouter router;
    constexpr float dt = 0.05f;

    // 1) Pure fist while palm facing: Sys & Fist hidden, opening fist does NOT emit menu
    for (int f = 0; f < 10; ++f) {
        HandState s = make_hand_state(1, true, true, false, true, true, true, /*raw_fist=*/true);
        router.apply(1, MenuGestureMode::QUEST, 1, 1, s, dt);
        const uint16_t bits = static_cast<uint16_t>(s.Status);
        CHECK((bits & HandStatusBits::kSystemGestureInProgress) == 0);
        CHECK((bits & HandStatusBits::kFistGesture) == 0);
        CHECK(s.ClickStrength == 0.0f);
    }

    // 2) Fist-closing race: thumb+index pinch touches for 0.15s, then 2 fingers curl -> kBlocked
    for (int f = 0; f < 3; ++f) {
        HandState s = make_hand_state(1, true, true, true, false, false, false);
        router.apply(1, MenuGestureMode::QUEST, 1, 1, s, dt);
        CHECK(router.phase_for_test(1) == MenuPinchGate::Phase::kPending);
    }
    for (int f = 0; f < 10; ++f) {
        HandState s = make_hand_state(1, true, true, true, true, true, false);
        router.apply(1, MenuGestureMode::QUEST, 1, 1, s, dt);
        CHECK(router.phase_for_test(1) == MenuPinchGate::Phase::kBlocked);
        const uint16_t bits = static_cast<uint16_t>(s.Status);
        CHECK((bits & HandStatusBits::kSystemGestureInProgress) == 0);
        CHECK((bits & HandStatusBits::kFistGesture) == 0);
        CHECK((bits & HandStatusBits::kInputStateValid) == 0);
    }
    // Opening hand resets cleanly to kIdle without firing menu
    HandState open = make_hand_state(1, true, true, false, false, false, false, false, true);
    router.apply(1, MenuGestureMode::QUEST, 1, 1, open, dt);
    CHECK(router.phase_for_test(1) == MenuPinchGate::Phase::kIdle);
    CHECK((static_cast<uint16_t>(open.Status) & HandStatusBits::kFistGesture) == 0);

    // 3) Brief palm_facing boundary flicker during kPending (< 0.08s) must NOT leak a ghost click
    //    or abort confirmation; sustained turn-away (>= 0.08s) hands off cleanly to kOutside.
    {
        MenuGestureRouter flicker_router;
        // Enter kPending and accumulate 0.10s
        for (int f = 0; f < 3; ++f) {
            HandState s = make_hand_state(1, true, true, true, false, false, false);
            flicker_router.apply(1, MenuGestureMode::QUEST, 1, 1, s, dt);
            CHECK(flicker_router.phase_for_test(1) == MenuPinchGate::Phase::kPending);
        }
        // 1-frame flicker (0.05s < 0.08s): stays kPending and keeps index click suppressed
        HandState flk = make_hand_state(1, true, false, true, false, false, false);
        flicker_router.apply(1, MenuGestureMode::QUEST, 1, 1, flk, dt);
        CHECK(flicker_router.phase_for_test(1) == MenuPinchGate::Phase::kPending);
        CHECK((static_cast<uint16_t>(flk.Status) & HandStatusBits::kInputStateValid) == 0);
        // Palm returns -> finishes remaining 0.15s (3 frames) and confirms kAccepted
        for (int f = 0; f < 3; ++f) {
            HandState s = make_hand_state(1, true, true, true, false, false, false);
            flicker_router.apply(1, MenuGestureMode::QUEST, 1, 1, s, dt);
        }
        CHECK(flicker_router.phase_for_test(1) == MenuPinchGate::Phase::kAccepted);

        // Fresh pinch turning away for 0.10s (>= 0.08s) hands off to kOutside
        MenuGestureRouter away_router;
        HandState p0 = make_hand_state(1, true, true, true, false, false, false);
        away_router.apply(1, MenuGestureMode::QUEST, 1, 1, p0, dt);
        CHECK(away_router.phase_for_test(1) == MenuPinchGate::Phase::kPending);
        HandState a1 = make_hand_state(1, true, false, true, false, false, false);
        away_router.apply(1, MenuGestureMode::QUEST, 1, 1, a1, dt);
        CHECK(away_router.phase_for_test(1) == MenuPinchGate::Phase::kPending);
        HandState a2 = make_hand_state(1, true, false, true, false, false, false);
        away_router.apply(1, MenuGestureMode::QUEST, 1, 1, a2, dt);
        CHECK(away_router.phase_for_test(1) == MenuPinchGate::Phase::kOutside);
        CHECK((static_cast<uint16_t>(a2.Status) & HandStatusBits::kInputStateValid) != 0);
    }

    // 4) Outside pinch (palm facing away VR click/drag) stays intact even if wrist rotates
    //    briefly into palm_facing view, while suppressing system gesture & fist bits.
    HandState out = make_hand_state(1, true, false, true, false, false, false);
    router.apply(1, MenuGestureMode::QUEST, 1, 1, out, dt);
    CHECK(router.phase_for_test(1) == MenuPinchGate::Phase::kOutside);
    CHECK((static_cast<uint16_t>(out.Status) & HandStatusBits::kInputStateValid) != 0);
    CHECK(out.ClickStrength == 1.0f);
    CHECK(out.PinchStrength[1] == 1.0f);

    for (int f = 0; f < 10; ++f) {
        HandState dragged = make_hand_state(1, true, true, true, false, false, false);
        router.apply(1, MenuGestureMode::QUEST, 1, 1, dragged, dt);
        CHECK(router.phase_for_test(1) == MenuPinchGate::Phase::kOutside);
        CHECK((static_cast<uint16_t>(dragged.Status) & HandStatusBits::kSystemGestureInProgress) == 0);
        CHECK((static_cast<uint16_t>(dragged.Status) & HandStatusBits::kFistGesture) == 0);
        CHECK((static_cast<uint16_t>(dragged.Status) & HandStatusBits::kInputStateValid) != 0);
        CHECK(dragged.ClickStrength == 1.0f);
    }
}

void test_non_index_pinches_preserved_and_non_dominant_aim_menu() {
    using namespace qmenu;
    MenuGestureRouter router;
    constexpr float dt = 0.05f;

    // 1) Dominant hand: middle/ring/little pinches with palm facing NEVER trigger menu and stay intact
    for (int f = 0; f < 10; ++f) {
        HandState s = make_hand_state(1, true, true, /*index_pinching=*/false, false, false, false);
        s.Pinches = static_cast<int16_t>((1 << 2) | (1 << 3) | (1 << 4));
        s.PinchStrength[2] = 0.92f;
        s.PinchStrength[3] = 0.88f;
        s.PinchStrength[4] = 0.81f;
        s.PinchActionValueOpenxr[1] = 0.92f;
        s.PinchActionValueOpenxr[2] = 0.88f;
        s.PinchActionValueOpenxr[3] = 0.81f;
        router.apply(1, MenuGestureMode::QUEST, 1, 1, s, dt);
        CHECK(router.phase_for_test(1) == MenuPinchGate::Phase::kIdle);
        CHECK((static_cast<uint16_t>(s.Status) & HandStatusBits::kFistGesture) == 0);
        CHECK((s.Pinches & (1 << 2)) != 0);
        CHECK((s.Pinches & (1 << 3)) != 0);
        CHECK((s.Pinches & (1 << 4)) != 0);
        CHECK(std::fabs(s.PinchStrength[2] - 0.92f) < 1e-5f);
        CHECK(std::fabs(s.PinchStrength[3] - 0.88f) < 1e-5f);
        CHECK(std::fabs(s.PinchStrength[4] - 0.81f) < 1e-5f);
        CHECK(std::fabs(s.PinchActionValueOpenxr[1] - 0.92f) < 1e-5f);
    }

    // 2) Dominant hand during kAccepted index menu pinch: middle/ring/little remain untouched
    for (int f = 0; f < 6; ++f) {
        HandState s = make_hand_state(1, true, true, true, false, false, false);
        s.Pinches |= static_cast<int16_t>(1 << 2);
        s.PinchStrength[2] = 0.77f;
        s.PinchActionValueOpenxr[1] = 0.77f;
        router.apply(1, MenuGestureMode::QUEST, 1, 1, s, dt);
        CHECK((s.Pinches & (1 << 1)) == 0);
        CHECK((s.Pinches & (1 << 2)) != 0);
        CHECK(std::fabs(s.PinchStrength[2] - 0.77f) < 1e-5f);
        CHECK(std::fabs(s.PinchActionValueOpenxr[1] - 0.77f) < 1e-5f);
    }

    // 3) Non-dominant hand (Left when dominant=Right):
    //    - Open palm-facing index pinch stays completely intact for XR_FB_hand_tracking_aim MENU_PRESSED
    //      and NEVER synthesizes kFistGesture.
    for (int f = 0; f < 10; ++f) {
        HandState l = make_hand_state(0, true, true, true, false, false, false);
        router.apply(0, MenuGestureMode::QUEST, 1, 1, l, dt);
        const uint16_t bits = static_cast<uint16_t>(l.Status);
        CHECK((bits & HandStatusBits::kSystemGestureInProgress) != 0);
        CHECK((bits & HandStatusBits::kInputStateValid) != 0);
        CHECK((bits & HandStatusBits::kFistGesture) == 0);
        CHECK((l.Pinches & (1 << 1)) != 0);
        CHECK(l.ClickStrength == 1.0f);
        CHECK(l.PinchStrength[1] == 1.0f);
    }
    //    - Closed fist on non-dominant hand clears both kFistGesture and kSystemGestureInProgress
    HandState lfist = make_hand_state(0, true, true, true, true, true, true, /*raw_fist=*/true);
    router.apply(0, MenuGestureMode::QUEST, 1, 1, lfist, dt);
    CHECK((static_cast<uint16_t>(lfist.Status) & HandStatusBits::kFistGesture) == 0);
    CHECK((static_cast<uint16_t>(lfist.Status) & HandStatusBits::kSystemGestureInProgress) == 0);

    // 4) Flip dominant hand to Left (0): Right stops menu gate, Left takes over menu gate
    CHECK(router.phase_for_test(1) == MenuPinchGate::Phase::kAccepted);
    for (int f = 0; f < 6; ++f) {
        HandState l = make_hand_state(0, true, true, true, false, false, false);
        router.apply(0, MenuGestureMode::QUEST, 0, 1, l, dt);
    }
    CHECK(router.phase_for_test(0) == MenuPinchGate::Phase::kAccepted);
    CHECK(router.phase_for_test(1) == MenuPinchGate::Phase::kIdle);
    HandState r_open = make_hand_state(1, true, true, true, false, false, false);
    router.apply(1, MenuGestureMode::QUEST, 0, 1, r_open, dt);
    CHECK((static_cast<uint16_t>(r_open.Status) & HandStatusBits::kSystemGestureInProgress) != 0);
    CHECK((static_cast<uint16_t>(r_open.Status) & HandStatusBits::kInputStateValid) != 0);
    CHECK((static_cast<uint16_t>(r_open.Status) & HandStatusBits::kFistGesture) == 0);
}

void test_timestamp_dt_and_resets_and_stock_backend() {
    using namespace qmenu;
    MenuGestureRouter router;

    // 1) Stock-like HandState (Pinches=0, PinchStrength=0, only kInputStateValid + BonePose)
    //    driven purely by SampleTimeStamp ns (60 Hz = 16,666,667 ns)
    int64_t ts = 1'000'000'000LL;
    const int64_t step_ns = 16'666'667LL;
    for (int f = 0; f < 15; ++f) {
        HandState s = make_hand_state(1, true, true, true, false, false, false, false, false, ts, /*stock_like=*/true);
        router.apply(1, MenuGestureMode::QUEST, 1, 1, s);
        CHECK(router.phase_for_test(1) == MenuPinchGate::Phase::kPending);
        ts += step_ns;
    }
    HandState confirm = make_hand_state(1, true, true, true, false, false, false, false, false, ts, /*stock_like=*/true);
    router.apply(1, MenuGestureMode::QUEST, 1, 1, confirm);
    CHECK(router.phase_for_test(1) == MenuPinchGate::Phase::kAccepted);
    CHECK((static_cast<uint16_t>(confirm.Status) & HandStatusBits::kFistGesture) != 0);

    // 2) Huge timestamp jump (> 250 ms) resets state rather than confirming in one jump
    ts += 500'000'000LL;
    HandState after_gap = make_hand_state(1, true, true, true, false, false, false, false, false, ts, true);
    router.apply(1, MenuGestureMode::QUEST, 1, 1, after_gap);
    CHECK(router.phase_for_test(1) == MenuPinchGate::Phase::kPending);
    CHECK((static_cast<uint16_t>(after_gap.Status) & HandStatusBits::kFistGesture) == 0);

    // 3) Tracking drop resets state
    HandState lost = make_hand_state(1, false, false, false, false, false, false, false, false, ts + step_ns);
    router.apply(1, MenuGestureMode::QUEST, 1, 1, lost);
    CHECK(router.phase_for_test(1) == MenuPinchGate::Phase::kIdle);

    // 4) Engine hot-switch generation bump resets active kAccepted, and stale generation (< current)
    //    is ignored without clobbering the new backend's live state.
    for (int f = 0; f < 6; ++f) {
        HandState s = make_hand_state(1, true, true, true, false, false, false);
        router.apply(1, MenuGestureMode::QUEST, 1, 1, s, 0.05f);
    }
    CHECK(router.phase_for_test(1) == MenuPinchGate::Phase::kAccepted);
    HandState post_switch = make_hand_state(1, true, true, true, false, false, false);
    router.apply(1, MenuGestureMode::QUEST, 1, /*engine_gen=*/2, post_switch, 0.05f);
    CHECK(router.phase_for_test(1) == MenuPinchGate::Phase::kPending);
    CHECK((static_cast<uint16_t>(post_switch.Status) & HandStatusBits::kFistGesture) == 0);

    // Advance gen=2 to kAccepted, then inject a stale gen=1 frame -> must NOT reset gen=2!
    for (int f = 0; f < 5; ++f) {
        HandState s = make_hand_state(1, true, true, true, false, false, false);
        router.apply(1, MenuGestureMode::QUEST, 1, /*engine_gen=*/2, s, 0.05f);
    }
    CHECK(router.phase_for_test(1) == MenuPinchGate::Phase::kAccepted);
    HandState stale = make_hand_state(1, true, true, false, false, false, false);
    router.apply(1, MenuGestureMode::QUEST, 1, /*engine_gen=*/1, stale, 0.05f);
    CHECK(router.phase_for_test(1) == MenuPinchGate::Phase::kAccepted);
}

} // namespace

int main() {
    test_parsers_and_curl_counter();
    test_pico_and_off_modes();
    test_quest_dominant_short_pinch_and_recenter();
    test_quest_repinch_during_tail_blocks_until_release();
    test_quest_fist_and_outside_blocking();
    test_non_index_pinches_preserved_and_non_dominant_aim_menu();
    test_timestamp_dt_and_resets_and_stock_backend();
    std::printf("ALL menu_gesture_gate_test CHECKS PASSED! (%d checks)\n", g_checks);
    return 0;
}
