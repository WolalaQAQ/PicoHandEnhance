// Host unit tests for native/handtracking/quest_mg30.h and QuestEngine microgesture/pinch logic.
// Verifies:
//   1. BoltNN / Hexagon OP_Caffe2_QuantizedConv2d_8x8to8 pre-baked int32 bias convention
//      (non-zero in_zp=195 must NOT be subtracted a second time in run_conv1d_3tap/1tap).
//   2. QuestEngine::update_microgesture_state single-frame Quest-native 0.3333f peak detection,
//      latch hysteresis, cooldown, low-confidence gating, and NaN rejection.
//   3. QuestEngine::update_pinch_state neural PinchStart/PinchEnd priority & holdoff.

#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <vector>

#include "quest_engine.h"
#include "quest_mg30.h"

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

void test_conv_prebaked_bias_no_double_in_zp() {
    // 1. 3-tap conv with in_zp=195 (matching MGV30MG block 0 conv1)
    qmg30::Mg30Conv c3{};
    c3.kw = 3;
    c3.cin = 4;
    c3.cout = 2;
    c3.dil = 1;
    c3.in_zp = 195;
    c3.out_zp = 116;
    c3.mult = 0.01;
    c3.w = {
        // co=0: 12 signed weights (sum = +18)
        3, -1, 2, 1,   4, 0, -2, 3,   1, 2, 4, 1,
        // co=1: 12 signed weights (sum = -15)
        -3, 1, -2, -1, -4, 1, 2, -2,  -1, -3, -2, -1,
    };
    const int32_t b_true_3[2] = {500, -300};
    c3.b.resize(2);
    for (int co = 0; co < 2; ++co) {
        int32_t wsum = 0;
        for (int j = 0; j < 12; ++j) wsum += c3.w[static_cast<size_t>(co * 12 + j)];
        // BoltNN pre-baked bias: b_i32 = b_true - in_zp * sum(w_sub)
        c3.b[static_cast<size_t>(co)] = b_true_3[co] - c3.in_zp * wsum;
    }

    // Zero real input => quantized uint8 == in_zp (195).
    // Must produce round(b_true * mult + out_zp) = {121, 113}, NOT clip to 0/255!
    const uint8_t z[4] = {195, 195, 195, 195};
    uint8_t out3[2] = {};
    qmg30::run_conv1d_3tap(c3, z, z, z, out3);
    CHECK(out3[0] == 121u);
    CHECK(out3[1] == 113u);

    // Non-zero delta dx around in_zp: x = in_zp + dx
    const uint8_t t0[4] = {205, 185, 200, 195}; // dx = [+10, -10, +5, 0]
    const uint8_t t1[4] = {190, 215, 195, 205}; // dx = [-5, +20, 0, +10]
    const uint8_t t2[4] = {200, 195, 185, 215}; // dx = [+5, 0, -10, +20]
    const int32_t dx3[12] = {10, -10, 5, 0, -5, 20, 0, 10, 5, 0, -10, 20};
    qmg30::run_conv1d_3tap(c3, t0, t1, t2, out3);
    for (int co = 0; co < 2; ++co) {
        int32_t acc = b_true_3[co];
        for (int j = 0; j < 12; ++j) acc += dx3[j] * static_cast<int32_t>(c3.w[static_cast<size_t>(co * 12 + j)]);
        const uint8_t expected = qmg30::round_u8_even(static_cast<double>(acc) * c3.mult + static_cast<double>(c3.out_zp));
        CHECK(out3[co] == expected);
    }

    // 2. 1-tap skip conv with in_zp=195 (matching MGV30MG block 0 skip)
    qmg30::Mg30Conv c1{};
    c1.kw = 1;
    c1.cin = 4;
    c1.cout = 2;
    c1.dil = 1;
    c1.in_zp = 195;
    c1.out_zp = 116;
    c1.mult = 0.01;
    c1.w = {
        5, -2, 3, 4,   // sum = +10
        -6, 1, -4, -1, // sum = -10
    };
    const int32_t b_true_1[2] = {200, -400};
    c1.b.resize(2);
    for (int co = 0; co < 2; ++co) {
        int32_t wsum = 0;
        for (int j = 0; j < 4; ++j) wsum += c1.w[static_cast<size_t>(co * 4 + j)];
        c1.b[static_cast<size_t>(co)] = b_true_1[co] - c1.in_zp * wsum;
    }

    uint8_t out1[2] = {};
    qmg30::run_conv1d_1tap(c1, z, out1);
    CHECK(out1[0] == 118u);
    CHECK(out1[1] == 112u);

    qmg30::run_conv1d_1tap(c1, t0, out1);
    for (int co = 0; co < 2; ++co) {
        int32_t acc = b_true_1[co];
        for (int j = 0; j < 4; ++j) acc += dx3[j] * static_cast<int32_t>(c1.w[static_cast<size_t>(co * 4 + j)]);
        const uint8_t expected = qmg30::round_u8_even(static_cast<double>(acc) * c1.mult + static_cast<double>(c1.out_zp));
        CHECK(out1[co] == expected);
    }
}

void test_microgesture_single_frame_detector() {
    auto probs_for = [](int cls, float p) {
        std::array<float, qmg30::kNumClasses> arr{};
        arr[0] = (cls == 0) ? p : (1.0f - p);
        if (cls != 0) arr[static_cast<size_t>(cls)] = p;
        return arr;
    };

    QuestEngine::MicrogestureDetectorState st{};

    // 1. Below 0.3333f must NOT fire, and losing argmax to NoGesture (0.62 vs 0.38) must NOT fire
    const std::array<float, qmg30::kNumClasses> p_low_3way = {0.32f, 0.31f, 0.04f, 0.0f, 0.0f, 0.33f, 0.0f, 0.0f};
    CHECK(!QuestEngine::update_microgesture_state(st, true, p_low_3way.data(), 0.90f, 1000));
    const auto p_nogest_wins = probs_for(qmg30::kThumbTap, 0.38f); // arr[0]=0.62 > arr[5]=0.38
    CHECK(!QuestEngine::update_microgesture_state(st, true, p_nogest_wins.data(), 0.90f, 1016));
    CHECK(st.seq == 0);

    // 2. Single-frame top-1 peak at 0.38f (> 0.3333f, winning 3-way argmax) MUST fire immediately
    const std::array<float, qmg30::kNumClasses> p_tap_38 = {0.32f, 0.30f, 0.0f, 0.0f, 0.0f, 0.38f, 0.0f, 0.0f};
    CHECK(QuestEngine::update_microgesture_state(st, true, p_tap_38.data(), 0.90f, 1033));
    CHECK(st.seq == 1);
    CHECK(st.last_event.mg_class == qmg30::kThumbTap);
    CHECK(st.last_event.timestamp_ms == 1033);

    // 3. Sustained high frame for the SAME latched class must NOT double-fire (even after cooldown)
    const auto p_tap_95 = probs_for(qmg30::kThumbTap, 0.95f);
    CHECK(!QuestEngine::update_microgesture_state(st, true, p_tap_95.data(), 0.90f, 1300));
    CHECK(st.seq == 1);

    // 4. Mid-decay frame above kReleaseProb (0.25 >= 0.22) keeps latch held
    const auto p_tap_25 = probs_for(qmg30::kThumbTap, 0.25f);
    CHECK(!QuestEngine::update_microgesture_state(st, true, p_tap_25.data(), 0.90f, 1333));
    CHECK(!QuestEngine::update_microgesture_state(st, true, p_tap_95.data(), 0.90f, 1366));
    CHECK(st.seq == 1);

    // 5. Dropping below kReleaseProb unlatches; next event inside cooldown (< 180ms) is suppressed
    const auto p_none = probs_for(qmg30::kNoGesture, 0.99f);
    CHECK(!QuestEngine::update_microgesture_state(st, true, p_none.data(), 0.90f, 1400));
    const auto p_swipe = probs_for(qmg30::kSwipeTip, 0.80f);
    // Still >= 180ms since last fire at 1033 -> fires cleanly at 1433
    CHECK(QuestEngine::update_microgesture_state(st, true, p_swipe.data(), 0.90f, 1433));
    CHECK(st.seq == 2);
    CHECK(st.last_event.mg_class == qmg30::kSwipeTip);

    // Unlatch at 1466, then attempt fire at 1550 (117ms < 180ms cooldown) -> blocked
    CHECK(!QuestEngine::update_microgesture_state(st, true, p_none.data(), 0.90f, 1466));
    const auto p_back = probs_for(qmg30::kSwipeBackward, 0.90f);
    CHECK(!QuestEngine::update_microgesture_state(st, true, p_back.data(), 0.90f, 1550));
    CHECK(st.seq == 2);

    // After cooldown (>= 180ms: 1433 + 180 = 1613) -> fires
    CHECK(QuestEngine::update_microgesture_state(st, true, p_back.data(), 0.90f, 1613));
    CHECK(st.seq == 3);
    CHECK(st.last_event.mg_class == qmg30::kSwipeBackward);

    // 6. PinchStart(6) / PinchEnd(7) must NOT trigger discrete microgesture events
    CHECK(!QuestEngine::update_microgesture_state(st, true, p_none.data(), 0.90f, 1800));
    const auto p_pinch = probs_for(qmg30::kPinchStart, 0.99f);
    CHECK(!QuestEngine::update_microgesture_state(st, true, p_pinch.data(), 0.90f, 1850));
    CHECK(st.seq == 3);

    // 7. Low local_conf (< 0.35f) and NaN must be rejected cleanly
    CHECK(!QuestEngine::update_microgesture_state(st, true, p_swipe.data(), 0.20f, 2100));
    auto p_nan = p_swipe;
    p_nan[1] = std::numeric_limits<float>::quiet_NaN();
    CHECK(!QuestEngine::update_microgesture_state(st, true, p_nan.data(), 0.95f, 2300));
    CHECK(st.seq == 3);
}

void test_pinch_state_neural_priority() {
    auto probs_for = [](int cls, float p) {
        std::array<float, qmg30::kNumClasses> arr{};
        arr[0] = (cls == 0) ? p : (1.0f - p);
        if (cls != 0) arr[static_cast<size_t>(cls)] = p;
        return arr;
    };

    QuestEngine::PinchMachineState sm{};
    const auto p_start = probs_for(qmg30::kPinchStart, 0.85f);
    const auto p_end = probs_for(qmg30::kPinchEnd, 0.85f);
    const auto p_none = probs_for(qmg30::kNoGesture, 0.99f);

    // Neural PinchStart fires at occluded d=0.038 (< 0.045) and holds for 5 frames
    QuestEngine::update_pinch_state(sm, 0.038f, true, p_start.data(), true);
    CHECK(sm.pinching);
    QuestEngine::update_pinch_state(sm, 0.042f, true, p_none.data(), true);
    CHECK(sm.pinching);

    // Neural PinchEnd releases even when d=0.013 (> 0.010) and suppresses immediate geometric re-entry
    QuestEngine::update_pinch_state(sm, 0.013f, true, p_end.data(), true);
    CHECK(!sm.pinching);
    QuestEngine::update_pinch_state(sm, 0.013f, true, p_none.data(), true);
    CHECK(!sm.pinching);

    // Hard outer bound (> 0.055) always releases pinch immediately
    QuestEngine::update_pinch_state(sm, 0.030f, true, p_start.data(), true);
    CHECK(sm.pinching);
    QuestEngine::update_pinch_state(sm, 0.060f, true, p_none.data(), true);
    CHECK(!sm.pinching);

    // Distant false PinchStart (>= 0.045) is blocked
    QuestEngine::update_pinch_state(sm, 0.050f, true, p_start.data(), true);
    CHECK(!sm.pinching);
}

} // namespace

int main() {
    test_conv_prebaked_bias_no_double_in_zp();
    test_microgesture_single_frame_detector();
    test_pinch_state_neural_priority();
    std::printf("ALL quest_mg30_test CHECKS PASSED! (%d checks)\n", g_checks);
    return 0;
}
