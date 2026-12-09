#include "quest_engine.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>

#ifndef _WIN32
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#endif

namespace {

#ifndef QUEST_HOST_CPU_ONLY
using SteadyClock = std::chrono::steady_clock;

double ms_between(SteadyClock::time_point t0, SteadyClock::time_point t1) {
    return std::chrono::duration<double, std::milli>(t1 - t0).count();
}

// P1-2: Exact ARM64 QTIMER clock matching stock libHandTracking.so sub_304A94 & frames[0].qtime.
int64_t qtimer_now_ns() {
#if defined(__aarch64__)
    uint64_t cnt = 0;
    uint64_t freq = 0;
    asm volatile("mrs %0, cntvct_el0" : "=r"(cnt));
    asm volatile("mrs %0, cntfrq_el0" : "=r"(freq));
    if (freq > 0) {
        const unsigned __int128 ns = (static_cast<unsigned __int128>(cnt) * 1000000000ULL) / freq;
        return static_cast<int64_t>(ns);
    }
#endif
#ifndef _WIN32
    struct timespec ts{};
    if (clock_gettime(CLOCK_BOOTTIME, &ts) == 0) {
        return static_cast<int64_t>(ts.tv_sec) * 1000000000LL + static_cast<int64_t>(ts.tv_nsec);
    }
#endif
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               SteadyClock::now().time_since_epoch())
        .count();
}

int64_t monotonic_now_ms() {
#ifndef _WIN32
    struct timespec ts{};
    if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0) {
        return static_cast<int64_t>(ts.tv_sec) * 1000LL + static_cast<int64_t>(ts.tv_nsec) / 1000000LL;
    }
#endif
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}
#endif

inline float sigmoidf_fast(float x) {
    if (x >= 0.0f) {
        return 1.0f / (1.0f + std::exp(-x));
    }
    const float e = std::exp(x);
    return e / (1.0f + e);
}

inline float softplusf(float x) {
    // PyTorch F.softplus(x, beta=1.0, threshold=20.0)
    if (x > 20.0f) return x;
    return std::log1pf(std::exp(x));
}

inline float clamp_act(float v, float mn, float mx) {
    if (v < mn) v = mn;
    if (v > mx) v = mx;
    return v;
}

// Fast 1x1 Conv2d on NCHW [C_in, H, W] -> [C_out, H, W] (H*W <= 16).
void conv1x1_nchw(const float* in,
                  const float* w,
                  const float* b,
                  int cin,
                  int cout,
                  int hw,
                  float clamp_min,
                  float clamp_max,
                  float* out) {
    for (int oc = 0; oc < cout; ++oc) {
        float acc[16];
        const float bias = b[oc];
        for (int p = 0; p < hw; ++p) acc[p] = bias;

        const float* w_row = w + oc * cin;
        for (int ic = 0; ic < cin; ++ic) {
            const float wt = w_row[ic];
            const float* src = in + ic * hw;
            for (int p = 0; p < hw; ++p) {
                acc[p] += wt * src[p];
            }
        }
        float* dst = out + oc * hw;
        for (int p = 0; p < hw; ++p) {
            dst[p] = clamp_act(acc[p], clamp_min, clamp_max);
        }
    }
}

// Fast 3x3 Conv2d with pad=1 on 4x4 spatial map: [cin, 4, 4] -> [cout, 4, 4].
void conv3x3_pad1_4x4(const float* in,
                      const float* w,
                      const float* b,
                      int cin,
                      int cout,
                      float clamp_min,
                      float clamp_max,
                      float* out) {
    for (int oc = 0; oc < cout; ++oc) {
        float acc[16];
        const float bias = b[oc];
        for (int p = 0; p < 16; ++p) acc[p] = bias;

        const float* w_oc = w + oc * cin * 9;
        for (int ic = 0; ic < cin; ++ic) {
            const float* src = in + ic * 16;
            const float* kw = w_oc + ic * 9;

            // Pad input 4x4 into a 6x6 stack patch so the 3x3 inner loop has zero branches.
            float patch[36] = {};
            for (int r = 0; r < 4; ++r) {
                const float* sr = src + r * 4;
                float* pr = patch + (r + 1) * 6 + 1;
                pr[0] = sr[0];
                pr[1] = sr[1];
                pr[2] = sr[2];
                pr[3] = sr[3];
            }

            const float k0 = kw[0], k1 = kw[1], k2 = kw[2];
            const float k3 = kw[3], k4 = kw[4], k5 = kw[5];
            const float k6 = kw[6], k7 = kw[7], k8 = kw[8];

            for (int r = 0; r < 4; ++r) {
                const float* p0 = patch + r * 6;
                const float* p1 = p0 + 6;
                const float* p2 = p1 + 6;
                float* ar = acc + r * 4;
                for (int c = 0; c < 4; ++c) {
                    ar[c] += k0 * p0[c] + k1 * p0[c + 1] + k2 * p0[c + 2]
                           + k3 * p1[c] + k4 * p1[c + 1] + k5 * p1[c + 2]
                           + k6 * p2[c] + k7 * p2[c + 1] + k8 * p2[c + 2];
                }
            }
        }
        float* dst = out + oc * 16;
        for (int p = 0; p < 16; ++p) {
            dst[p] = clamp_act(acc[p], clamp_min, clamp_max);
        }
    }
}

// Fast 3x3 Conv2d with pad=0 on 4x4 -> 2x2: [cin, 4, 4] -> [cout, 2, 2].
void conv3x3_pad0_4x4_to_2x2(const float* in,
                             const float* w,
                             const float* b,
                             int cin,
                             int cout,
                             float clamp_min,
                             float clamp_max,
                             float* out) {
    for (int oc = 0; oc < cout; ++oc) {
        float acc[4] = {b[oc], b[oc], b[oc], b[oc]};
        const float* w_oc = w + oc * cin * 9;
        for (int ic = 0; ic < cin; ++ic) {
            const float* s = in + ic * 16;
            const float* kw = w_oc + ic * 9;
            for (int r = 0; r < 2; ++r) {
                for (int c = 0; c < 2; ++c) {
                    const float* s0 = s + r * 4 + c;
                    const float* s1 = s0 + 4;
                    const float* s2 = s1 + 4;
                    acc[r * 2 + c] += kw[0] * s0[0] + kw[1] * s0[1] + kw[2] * s0[2]
                                    + kw[3] * s1[0] + kw[4] * s1[1] + kw[5] * s1[2]
                                    + kw[6] * s2[0] + kw[7] * s2[1] + kw[8] * s2[2];
                }
            }
        }
        float* dst = out + oc * 4;
        for (int p = 0; p < 4; ++p) {
            dst[p] = clamp_act(acc[p], clamp_min, clamp_max);
        }
    }
}

// Fast 4x4 valid Conv2d on [cin, 4, 4] -> [cout, 1, 1] (used by DPEV30MG c16_mg_proj 60->128).
void conv4x4_valid_4x4(const float* in,
                       const float* w,
                       const float* b,
                       int cin,
                       int cout,
                       float clamp_min,
                       float clamp_max,
                       float* out) {
    const int klen = cin * 16;
    for (int oc = 0; oc < cout; ++oc) {
        const float* w_row = w + oc * klen;
        float acc = b[oc];
        for (int i = 0; i < klen; ++i) {
            acc += w_row[i] * in[i];
        }
        out[oc] = clamp_act(acc, clamp_min, clamp_max);
    }
}

// Build OpenXR-compliant orientation matrix from forward (-Z) and up (+Y) hints.
qmath::Quatf quat_from_forward_up(const qmath::Vec3f& forward_neg_z, const qmath::Vec3f& up_hint) {
    qmath::Vec3f z = qmath::normalized(-forward_neg_z, {0.0f, 0.0f, 1.0f});
    qmath::Vec3f x = qmath::cross(up_hint, z);
    if (qmath::norm(x) < 1e-5f) {
        x = qmath::cross({1.0f, 0.0f, 0.0f}, z);
    }
    x = qmath::normalized(x, {1.0f, 0.0f, 0.0f});
    qmath::Vec3f y = qmath::normalized(qmath::cross(z, x), {0.0f, 1.0f, 0.0f});

    qmath::Mat3f R;
    R(0, 0) = x.x; R(0, 1) = y.x; R(0, 2) = z.x;
    R(1, 0) = x.y; R(1, 1) = y.y; R(1, 2) = z.y;
    R(2, 0) = x.z; R(2, 1) = y.z; R(2, 2) = z.z;
    return qmath::mat3_to_quat(R);
}

inline Posef make_posef(const qmath::Quatf& q, const qmath::Vec3f& p) {
    Posef out{};
    out.Orientation = {q.x, q.y, q.z, q.w};
    out.Position = {p.x, p.y, p.z};
    return out;
}

} // namespace

bool QuestEngine::load_conv(const char* name, int cout, int cin, int k, ConvWeights& dst, std::string* err) {
    std::string nm(name);
    const auto* wv = qbin_.require(nm + ".w", static_cast<size_t>(cout) * cin * k * k, err);
    const auto* bv = qbin_.require(nm + ".b", static_cast<size_t>(cout), err);
    const auto* mv = qbin_.require(nm + ".meta", 8, err);
    if (!wv || !bv || !mv) return false;
    dst.w = wv->data;
    dst.b = bv->data;
    dst.cout = cout;
    dst.cin = cin;
    dst.kh = k;
    dst.kw = k;
    dst.pad = static_cast<int>(std::lrintf(mv->data[2]));
    dst.clamp_min = mv->data[6];
    dst.clamp_max = mv->data[7];
    return true;
}

bool QuestEngine::load_linear(const char* name, int out_d, int in_d, LinearWeights& dst, std::string* err) {
    std::string nm(name);
    const auto* wv = qbin_.require(nm + ".w", static_cast<size_t>(out_d) * in_d, err);
    const auto* bv = qbin_.require(nm + ".b", static_cast<size_t>(out_d), err);
    const auto* cv = qbin_.require(nm + ".clamp", 2, err);
    if (!wv || !bv || !cv) return false;
    dst.w = wv->data;
    dst.b = bv->data;
    dst.out_dim = out_d;
    dst.in_dim = in_d;
    dst.clamp_min = cv->data[0];
    dst.clamp_max = cv->data[1];
    return true;
}

bool QuestEngine::bind_qbin_weights(std::string* err) {
    auto req = [&](const char* name, size_t n, const float*& ptr) -> bool {
        const auto* v = qbin_.require(name, n, err);
        if (!v) return false;
        ptr = v->data;
        return true;
    };

    if (!req("det_conv_w", 32 * 9, det_conv_w_) ||
        !req("det_conv_b", 32, det_conv_b_) ||
        !req("det_conv_params", 3, det_conv_params_) ||
        !req("det_post_params", 6, det_post_params_) ||
        !req("det_hd_lut", 256, det_hd_lut_)) {
        return false;
    }

    if (!load_linear("c1_skel_lin", 64, 132, c1_skel_lin_, err) ||
        !req("c2_bn_w", 4, c2_bn_w_) ||
        !req("c3_bn_b", 4, c3_bn_b_) ||
        !req("c4_bn_mean", 4, c4_bn_mean_) ||
        !req("c5_bn_var", 4, c5_bn_var_)) {
        return false;
    }

    if (!load_conv("c6_rnn0", 78, 78, 1, c6_rnn0_, err) ||
        !load_conv("c7_rnn1", 78, 78, 1, c7_rnn1_, err) ||
        !load_conv("c8_rnn2", 78, 78, 1, c8_rnn2_, err) ||
        !load_conv("c9_pose_r0c0", 64, 64, 3, c9_pose_r0c0_, err) ||
        !load_conv("c10_pose_r0c1", 64, 64, 3, c10_pose_r0c1_, err) ||
        !load_conv("c11_pose_r1c0", 64, 64, 3, c11_pose_r1c0_, err) ||
        !load_conv("c12_pose_r1c1", 64, 64, 3, c12_pose_r1c1_, err) ||
        !load_conv("c13_pose_out", 62, 64, 1, c13_pose_out_, err) ||
        !load_conv("c14_exist0", 60, 60, 3, c14_exist0_, err) ||
        !load_conv("c15_exist1", 1, 60, 1, c15_exist1_, err) ||
        !load_conv("c16_mg_proj", 128, 60, 4, c16_mg_proj_, err) ||
        !load_conv("c17_scale_r0c0", 60, 60, 3, c17_scale_r0c0_, err) ||
        !load_conv("c18_scale_r0c1", 60, 60, 3, c18_scale_r0c1_, err) ||
        !load_conv("c19_scale_r1c0", 60, 60, 3, c19_scale_r1c0_, err) ||
        !load_conv("c20_scale_r1c1", 60, 60, 3, c20_scale_r1c1_, err) ||
        !load_conv("c21_scale_out", 63, 60, 1, c21_scale_out_, err)) {
        return false;
    }

    if (!req("wrist_sample_pts", 7 * 3, wrist_sample_pts_) ||
        !req("dpe_rest_axes", 22 * 3, dpe_rest_axes_) ||
        !req("dpe_rest_pos_m", 22 * 3, dpe_rest_pos_m_) ||
        !req("skel_bone_parent", 19, skel_bone_parent_) ||
        !req("skel_bone_t_mm", 2 * 19 * 3, skel_bone_t_mm_) ||
        !req("skel_bone_q_xyzw", 2 * 19 * 4, skel_bone_q_xyzw_) ||
        !req("skel_joint_axes", 2 * 22 * 3, skel_joint_axes_) ||
        !req("skel_joint_limits", 2 * 22 * 2, skel_joint_limits_) ||
        !req("skel_markers_mm", 2 * 6 * 3, skel_markers_mm_) ||
        !req("sigma_mv", 21, sigma_mv_) ||
        !req("sigma_sv", 21, sigma_sv_)) {
        return false;
    }

    // Validate complete 19-bone parent table at bind time: finite integral values, root sentinel (-1)
    // on bone 0, and strict topological order (0 <= parent < b) for all non-root bones.
    for (int b = 0; b < 19; ++b) {
        const float raw = skel_bone_parent_[b];
        if (!std::isfinite(raw)) {
            if (err) *err = "Non-finite skel_bone_parent at bone " + std::to_string(b);
            return false;
        }
        const float rounded = std::round(raw);
        if (std::fabs(raw - rounded) > 1e-4f) {
            if (err) *err = "Non-integral skel_bone_parent at bone " + std::to_string(b);
            return false;
        }
        const int p = static_cast<int>(rounded);
        if (b == 0) {
            if (p != -1) {
                if (err) *err = "Invalid root skel_bone_parent (expected -1, got " + std::to_string(p) + ")";
                return false;
            }
        } else if (p < 0 || p >= b) {
            if (err) {
                *err = "Invalid skel_bone_parent[" + std::to_string(b) + "]=" + std::to_string(p) +
                       " (expected 0 <= parent < " + std::to_string(b) + ")";
            }
            return false;
        }
        skel_bone_parent_idx_[b] = p;
    }

    // Load MGV30MG streaming causal TCN weights if packed in QBIN (required whenever mg_in_quant is present).
    if (qbin_.find("mg_in_quant") != nullptr) {
        if (!mg30_weights_.load_from_qbin(qbin_, err)) {
            return false;
        }
    } else {
        mg30_weights_.loaded = false;
    }
    return true;
}

QuestEngine::~QuestEngine() {
#ifndef QUEST_HOST_CPU_ONLY
    shutdown();
#endif
}

bool QuestEngine::load_cpu_weights(const std::string& qbin_path, std::string* err) {
    if (!qbin_.load(qbin_path, err)) return false;
    if (!bind_qbin_weights(err)) return false;
    cpu_ready_ = true;
    det_input_nhwc_.resize(4 * 61 * 81 * 32, 0);
    reset_temporal_state(/*reset_scale=*/true);
    return true;
}

void QuestEngine::reset_temporal_state(bool reset_scale) {
    std::memset(rnn_mem_, 0, sizeof(rnn_mem_));
    for (int h = 0; h < 2; ++h) {
        const float keep_scale = hand_state_[h].skel_scale;
        const int keep_samples = hand_state_[h].scale_samples;
        const uint64_t keep_mg_seq = hand_state_[h].mg_det.seq;
        const int64_t keep_mg_fire_ms = hand_state_[h].mg_det.last_fire_ms;
        const MicrogestureEvent keep_mg_ev = hand_state_[h].mg_det.last_event;
        hand_state_[h] = HandTrackState{};
        hand_state_[h].mg_det.seq = keep_mg_seq;
        hand_state_[h].mg_det.last_fire_ms = keep_mg_fire_ms;
        hand_state_[h].mg_det.last_event = keep_mg_ev;
        if (reset_scale) {
            hand_state_[h].skel_scale = 1.0f;
            hand_state_[h].scale_samples = 0;
        } else {
            hand_state_[h].skel_scale = keep_scale;
            hand_state_[h].scale_samples = keep_samples;
        }
        hand_state_[h].scale_mismatch_frames = 0;
        hand_state_[h].reset_filters();
        hand_state_[h].mg_state.reset(mg30_weights_);
        hand_state_[h].mg_dirty = false;
    }
    last_qtime_ns_ = 0;
    frame_counter_ = 0;
    force_det_next_frame_ = false;
}

void QuestEngine::compute_unc_confidences(const float unc_sigma[21],
                                          float palm_sigma_thresh,
                                          float fingertip_sigma_thresh,
                                          float local_sigma_thresh,
                                          float& out_local_conf,
                                          float& out_palm_conf,
                                          float out_finger_conf[5]) {
    // Exact Quest 2 v2.10.0 DPEPredictorV2 confidence formulas (libtrackingengines.so 0x179e5b0..0x179e890):
    //   unc_sigma[0..4] = [thumb, index, middle, ring, pinky] fingertip sigmas (m)
    //   unc_sigma[20]   = palm sigma (m)
    const float sum = 1.1f * unc_sigma[0] + 1.1f * unc_sigma[1] +
                      unc_sigma[2] + unc_sigma[3] + unc_sigma[4] + local_sigma_thresh;
    const float local_c = 1.0f - sigmoidf_fast(45.0f * sum);
    out_local_conf = std::clamp(local_c, 0.0f, 1.0f);

    out_palm_conf = sigmoidf_fast(-300.0f * (unc_sigma[20] - palm_sigma_thresh));
    for (int k = 0; k < 5; ++k) {
        out_finger_conf[k] = sigmoidf_fast(-300.0f * (unc_sigma[k] - fingertip_sigma_thresh));
    }
}

void QuestEngine::update_pinch_state(PinchMachineState& st,
                                     float d_pinch_norm,
                                     bool mg_ready,
                                     const float mg_probs[qmg30::kNumClasses],
                                     bool thumb_idx_conf_ok) {
    if (st.mg_start_holdoff > 0) --st.mg_start_holdoff;
    if (st.mg_end_holdoff > 0) --st.mg_end_holdoff;

    if (!std::isfinite(d_pinch_norm)) {
        st.pinching = false;
        st.mg_start_holdoff = 0;
        st.mg_end_holdoff = 0;
        return;
    }

    // 1. Hard outer geometric release bound always prevents stuck pinch on open hands.
    if (st.pinching && d_pinch_norm > 0.055f) {
        st.pinching = false;
        st.mg_start_holdoff = 0;
        return;
    }

    // 2. Single unified decision: neural MGV30MG PinchStart/PinchEnd takes priority over
    //    narrow geometric failsafe on the same frame, with a 5-frame holdoff so filtered FK
    //    lag cannot immediately cancel a fresh neural edge.
    if (mg_ready && mg_probs != nullptr) {
        int top_cls = qmg30::kNoGesture;
        float top_p = mg_probs[0];
        bool finite_probs = std::isfinite(top_p);
        for (int c = 1; c < qmg30::kNumClasses; ++c) {
            if (!std::isfinite(mg_probs[c])) {
                finite_probs = false;
                break;
            }
            if (mg_probs[c] > top_p) {
                top_p = mg_probs[c];
                top_cls = c;
            }
        }
        // Quest sub_1735B60/sub_1737150 top-1 > 0.3333f gate on PinchStart(6) / PinchEnd(7).
        if (finite_probs && top_p > 0.3333f) {
            if (top_cls == qmg30::kPinchStart && !st.pinching && d_pinch_norm < 0.045f) {
                st.pinching = true;
                st.mg_start_holdoff = 5;
                st.mg_end_holdoff = 0;
                return;
            }
            if (top_cls == qmg30::kPinchEnd && st.pinching && d_pinch_norm > 0.010f) {
                st.pinching = false;
                st.mg_end_holdoff = 5;
                st.mg_start_holdoff = 0;
                return;
            }
        }
        // Geometric failsafe when no neural edge fired this frame (decoupled from low finger conf).
        if (!st.pinching && st.mg_end_holdoff == 0 && thumb_idx_conf_ok && d_pinch_norm < 0.015f) {
            st.pinching = true;
        } else if (st.pinching && st.mg_start_holdoff == 0 && d_pinch_norm > 0.032f) {
            st.pinching = false;
        }
        return;
    }

    // 3. Fallback geometric hysteresis when MGV30MG is disabled, unloaded, or warming up.
    if (!st.pinching && thumb_idx_conf_ok && d_pinch_norm < 0.018f) {
        st.pinching = true;
    } else if (st.pinching && d_pinch_norm > 0.028f) {
        st.pinching = false;
    }
}

bool QuestEngine::update_microgesture_state(MicrogestureDetectorState& st,
                                            bool mg_ready,
                                            const float mg_probs[qmg30::kNumClasses],
                                            float local_conf,
                                            int64_t now_mono_ms) {
    static constexpr float kTriggerProb = 0.34f;
    static constexpr float kFastPeakProb = 0.48f;
    static constexpr float kReleaseProb = 0.22f;
    static constexpr int   kConsecutiveFrames = 2;
    static constexpr int64_t kCooldownMs = 200;

    if (!mg_ready || mg_probs == nullptr || !std::isfinite(local_conf) || local_conf < 0.35f) {
        st.reset_transient();
        return false;
    }

    int top_cls = qmg30::kNoGesture;
    float top_p = mg_probs[0];
    if (!std::isfinite(top_p)) {
        st.reset_transient();
        return false;
    }
    for (int c = 1; c < qmg30::kNumClasses; ++c) {
        if (!std::isfinite(mg_probs[c])) {
            st.reset_transient();
            return false;
        }
        if (mg_probs[c] > top_p) {
            top_p = mg_probs[c];
            top_cls = c;
        }
    }

    if (st.latched_cls >= qmg30::kSwipeTip && st.latched_cls <= qmg30::kThumbTap) {
        if (top_cls != st.latched_cls && mg_probs[st.latched_cls] < kReleaseProb) {
            st.latched_cls = 0;
        }
    }

    if (top_cls >= qmg30::kSwipeTip && top_cls <= qmg30::kThumbTap && top_p >= kTriggerProb) {
        if (top_cls == st.cand_cls) {
            ++st.cand_frames;
        } else {
            st.cand_cls = top_cls;
            st.cand_frames = 1;
        }
        const bool streak_ok = (st.cand_frames >= kConsecutiveFrames) || (top_p >= kFastPeakProb);
        const bool cooldown_ok = (st.last_fire_ms == 0) || (now_mono_ms - st.last_fire_ms >= kCooldownMs);
        if (streak_ok && cooldown_ok && top_cls != st.latched_cls) {
            ++st.seq;
            st.latched_cls = top_cls;
            st.last_fire_ms = now_mono_ms;
            st.cand_cls = 0;
            st.cand_frames = 0;
            st.last_event = {st.seq, top_cls, now_mono_ms};
            return true;
        }
        return false;
    }

    st.cand_cls = 0;
    st.cand_frames = 0;
    return false;
}

void QuestEngine::eval_pico_gestures(PicoGestureState& gs,
                                     const qmath::Vec3f xr_pos[26],
                                     const qmath::Quatf& q_wrist,
                                     const qmath::Vec3f& head_pos,
                                     const qmath::Mat3f& head_rot,
                                     const qmath::Vec3f& wrist_in_body) {
    constexpr float kPi = 3.14159265358979323846f;
    constexpr float kDegToRad = kPi / 180.0f;
    constexpr float kRadToDeg = 180.0f / kPi;
    constexpr float kMinSegLen = 1e-4f;
    constexpr float kRayMaxOrientRad = 2.0943951f; // 120 deg (stock sub_25E7F4)

    bool all_finite = qmath::is_finite(head_pos) && qmath::is_finite(wrist_in_body) &&
                      std::isfinite(q_wrist.x) && std::isfinite(q_wrist.y) &&
                      std::isfinite(q_wrist.z) && std::isfinite(q_wrist.w);
    for (int k = 0; k < 9 && all_finite; ++k) {
        if (!std::isfinite(head_rot.m[k])) all_finite = false;
    }
    for (int j = 0; j < 26 && all_finite; ++j) {
        if (!qmath::is_finite(xr_pos[j])) all_finite = false;
    }
    if (!all_finite) {
        gs.sys_gesture = false;
        gs.fist_active = false;
        gs.release_active = false;
        gs.ray_valid = false;
        return;
    }

    // Match stock zero-vector behavior: degenerate segments yield pi/2 (90 deg bend after pi - angle),
    // never 0 deg bend, and explicitly disqualify finger-curl gesture classification.
    bool finger_geom_ok = true;
    auto vec_angle_strict = [&](const qmath::Vec3f& a, const qmath::Vec3f& b) -> float {
        const float na = qmath::norm(a);
        const float nb = qmath::norm(b);
        if (!std::isfinite(na) || !std::isfinite(nb) || na < kMinSegLen || nb < kMinSegLen) {
            finger_geom_ok = false;
            return kPi * 0.5f;
        }
        const float c = std::clamp(qmath::dot(a, b) / (na * nb), -1.0f, 1.0f);
        return std::acos(c);
    };
    auto vec_angle_dir = [](const qmath::Vec3f& a, const qmath::Vec3f& b) -> float {
        const float na = qmath::norm(a);
        const float nb = qmath::norm(b);
        if (!std::isfinite(na) || !std::isfinite(nb) || na < 1e-6f || nb < 1e-6f) {
            return kPi;
        }
        const float c = std::clamp(qmath::dot(a, b) / (na * nb), -1.0f, 1.0f);
        return std::acos(c);
    };

    // Stock sub_25D4B4: mean bend angle across PIP and DIP (0 = straight, pi/2 = 90 deg bent).
    auto pip_dip_bend = [&](int prox, int interm, int dist, int tip) -> float {
        const float a_pip = vec_angle_strict(xr_pos[prox] - xr_pos[interm], xr_pos[dist] - xr_pos[interm]);
        const float a_dip = vec_angle_strict(xr_pos[interm] - xr_pos[dist], xr_pos[tip] - xr_pos[dist]);
        return kPi - 0.5f * (a_pip + a_dip);
    };

    // Stock sub_25DA6C / sub_25DEA8 MCP bend angle (0 = straight, pi/2 = 90 deg bent).
    auto mcp_bend = [&](int meta, int prox, int interm) -> float {
        return kPi - vec_angle_strict(xr_pos[meta] - xr_pos[prox], xr_pos[interm] - xr_pos[prox]);
    };

    const float bd_idx = pip_dip_bend(7, 8, 9, 10);
    const float bd_mid = pip_dip_bend(12, 13, 14, 15);
    const float bd_rng = pip_dip_bend(17, 18, 19, 20);
    const float bd_pnk = pip_dip_bend(22, 23, 24, 25);

    const float mcp_idx = mcp_bend(6, 7, 8);
    const float mcp_mid = mcp_bend(11, 12, 13);
    const float mcp_rng = mcp_bend(16, 17, 18);
    const float mcp_pnk = mcp_bend(21, 22, 23);
    const float thm_bnd = mcp_bend(2, 3, 4);

    // Stock sub_25DA6C(hand, 1): FistGesture (0x1000).
    const bool fist = finger_geom_ok &&
                      (bd_idx >= 30.0f * kDegToRad) &&
                      (bd_mid >= 45.0f * kDegToRad) &&
                      (bd_rng >= 45.0f * kDegToRad) &&
                      (bd_pnk >= 45.0f * kDegToRad) &&
                      (mcp_idx >= 30.0f * kDegToRad) &&
                      (mcp_mid >= 45.0f * kDegToRad) &&
                      (mcp_rng >= 45.0f * kDegToRad) &&
                      (mcp_pnk >= 45.0f * kDegToRad) &&
                      (thm_bnd >= 10.0f * kDegToRad);

    // Stock sub_25DEA8(hand): ReleaseGesture (0x2000) — continuous open-hand state bit.
    const bool release = finger_geom_ok &&
                         (bd_idx <= 40.0f * kDegToRad) &&
                         (bd_mid <= 40.0f * kDegToRad) &&
                         (bd_rng <= 40.0f * kDegToRad) &&
                         (bd_pnk <= 40.0f * kDegToRad) &&
                         (mcp_idx <= 50.0f * kDegToRad) &&
                         (mcp_mid <= 50.0f * kDegToRad) &&
                         (mcp_rng <= 50.0f * kDegToRad) &&
                         (mcp_pnk <= 50.0f * kDegToRad);

    // Stock sub_25E25C + sub_262C68 (release.json): SystemGestureInProgress (0x0040).
    // Does NOT require index/middle extended so pinching ("搓") or closing fist keeps 0x0040 latched.
    const qmath::Vec3f& wrist = xr_pos[XR_HAND_JOINT_WRIST_EXT];
    const qmath::Vec3f& mid_prox = xr_pos[XR_HAND_JOINT_MIDDLE_PROXIMAL_EXT];
    const qmath::Vec3f palm_mid = (wrist + mid_prox) * 0.5f;

    const qmath::Quatf qw = q_wrist.normalized();
    const qmath::Vec3f hand_fwd = qmath::normalized(qmath::rotate(qw, {0.0f, 0.0f, -1.0f}), {0.0f, 0.0f, -1.0f});
    const qmath::Vec3f dorsal_y = qmath::normalized(qmath::rotate(qw, {0.0f, 1.0f, 0.0f}), {0.0f, 1.0f, 0.0f});
    const qmath::Vec3f head_up  = qmath::normalized(qmath::mul_vec(head_rot, {0.0f, 1.0f, 0.0f}), {0.0f, 1.0f, 0.0f});
    const qmath::Vec3f head_fwd = qmath::normalized(qmath::mul_vec(head_rot, {0.0f, 0.0f, -1.0f}), {0.0f, 0.0f, -1.0f});

    // Stock sub_25E25C compares projected head-to-wrist vector against rotated +Y (dorsal_y).
    const qmath::Vec3f v_h2w = qmath::normalized(wrist - head_pos, {0.0f, 0.0f, -1.0f});
    const qmath::Vec3f v_perp = v_h2w - hand_fwd * qmath::dot(v_h2w, hand_fwd);
    const float s = qmath::norm(v_perp);
    float hand_angle = gs.prev_hand_angle_rad;
    if (s > 1e-5f) {
        const float raw_ang = std::acos(std::clamp(qmath::dot(v_perp * (1.0f / s), dorsal_y), -1.0f, 1.0f));
        hand_angle = s * raw_ang;
        if (s <= 0.9f) {
            hand_angle = (s * s) * hand_angle + (1.0f - s * s) * gs.prev_hand_angle_rad;
        }
    }
    gs.prev_hand_angle_rad = hand_angle;

    const float head_angle = vec_angle_dir(head_fwd, palm_mid - head_pos);
    const float hand_head_angle = vec_angle_dir(head_up, hand_fwd);
    const float dy = wrist.y - head_pos.y;
    // Stock 0x2633E4-0x2633F0: requires body-local wrist X < 0 (Body +X = Up on PICO 4 Pro rig).
    const bool body_x_ok = (wrist_in_body.x < 0.0f);

    bool sys = false;
    // Stock 0x26337c: (prev_SystemGestureInProgress || !current_FistGesture) == 1.
    if (gs.sys_gesture || !fist) {
        sys = body_x_ok &&
              (dy > -0.55f && dy < 0.25f) &&
              (hand_angle < 40.0f * kDegToRad) &&
              (head_angle < 40.0f * kDegToRad) &&
              (hand_head_angle < 55.0f * kDegToRad);
    }

    // Stock sub_25E7F4(hand, 30.0, 85.0): independent ray validity gate for kRayValid (0x0004).
    bool ray_ok = true;
    const float abs_bx = std::fabs(wrist_in_body.x);
    const float abs_bz = std::fabs(wrist_in_body.z);
    const float elev_deg = (abs_bz > 1e-9f)
                               ? (std::atan(abs_bx / abs_bz) * kRadToDeg)
                               : ((abs_bx > 1e-9f) ? 90.0f : 0.0f);
    if ((wrist_in_body.x > 0.0f && elev_deg > 30.0f) ||
        (wrist_in_body.x < 0.0f && elev_deg > 85.0f)) {
        ray_ok = false;
    }
    if (ray_ok) {
        const float cos_y = std::clamp(qmath::dot(dorsal_y, head_up), -1.0f, 1.0f);
        const float cos_z = std::clamp(qmath::dot(hand_fwd, head_fwd), -1.0f, 1.0f);
        if (std::acos(cos_y) > kRayMaxOrientRad || std::acos(cos_z) > kRayMaxOrientRad) {
            ray_ok = false;
        }
    }

    gs.sys_gesture = sys;
    gs.fist_active = fist;
    gs.release_active = release;
    gs.ray_valid = ray_ok;
}

int16_t QuestEngine::classify_click_type(const qmath::Vec3f xr_pos[26]) {
    auto seg_dist = [](const qmath::Vec3f& p1, const qmath::Vec3f& q1,
                       const qmath::Vec3f& p2, const qmath::Vec3f& q2) -> float {
        const qmath::Vec3f d1 = q1 - p1;
        const qmath::Vec3f d2 = q2 - p2;
        const qmath::Vec3f r = p1 - p2;
        const float a = qmath::dot(d1, d1);
        const float e = qmath::dot(d2, d2);
        const float f = qmath::dot(d2, r);
        constexpr float kEps = 1e-12f;
        float s = 0.0f, t = 0.0f;
        if (a <= kEps && e <= kEps) {
            return qmath::norm(p1 - p2);
        }
        if (a <= kEps) {
            t = std::clamp(f / e, 0.0f, 1.0f);
        } else {
            const float c = qmath::dot(d1, r);
            if (e <= kEps) {
                s = std::clamp(-c / a, 0.0f, 1.0f);
            } else {
                const float b = qmath::dot(d1, d2);
                const float denom = a * e - b * b;
                if (denom > kEps) {
                    s = std::clamp((b * f - c * e) / denom, 0.0f, 1.0f);
                } else {
                    s = 0.0f;
                }
                t = (b * s + f) / e;
                if (t < 0.0f) {
                    t = 0.0f;
                    s = std::clamp(-c / a, 0.0f, 1.0f);
                } else if (t > 1.0f) {
                    t = 1.0f;
                    s = std::clamp((b - c) / a, 0.0f, 1.0f);
                }
            }
        }
        const qmath::Vec3f c1 = p1 + d1 * s;
        const qmath::Vec3f c2 = p2 + d2 * t;
        return qmath::norm(c1 - c2);
    };

    // Stock 0x264D24-0x264E48: compare thumb(4->5) against index(8->9) vs index(9->10).
    const float d_interm = seg_dist(xr_pos[XR_HAND_JOINT_THUMB_DISTAL_EXT],
                                    xr_pos[XR_HAND_JOINT_THUMB_TIP_EXT],
                                    xr_pos[XR_HAND_JOINT_INDEX_INTERMEDIATE_EXT],
                                    xr_pos[XR_HAND_JOINT_INDEX_DISTAL_EXT]);
    const float d_distal = seg_dist(xr_pos[XR_HAND_JOINT_THUMB_DISTAL_EXT],
                                    xr_pos[XR_HAND_JOINT_THUMB_TIP_EXT],
                                    xr_pos[XR_HAND_JOINT_INDEX_DISTAL_EXT],
                                    xr_pos[XR_HAND_JOINT_INDEX_TIP_EXT]);
    return (d_interm > d_distal) ? static_cast<int16_t>(HandClickType::pinch_click)
                                 : static_cast<int16_t>(HandClickType::fist_click);
}

void QuestEngine::build_untracked_pair(int64_t qtime_ns, HandState out_states[2]) {
    reset_temporal_state();
#ifndef QUEST_HOST_CPU_ONLY
    const int64_t out_ts_ns = qtimer_now_ns();
#else
    const int64_t out_ts_ns = qtime_ns;
#endif
    FkOutput empty_fk{};
    const qmath::Mat4d id = qmath::Mat4d::identity();
    for (int h = 0; h < 2; ++h) {
        build_hand_state(h, false, empty_fk, id, id, 1.0f / 60.0f, qtime_ns, out_ts_ns, out_states[h]);
    }
}

void QuestEngine::request_reset(bool reset_scale) {
    if (reset_scale) {
        reset_scale_requested_.store(true, std::memory_order_release);
    }
    reset_requested_.store(true, std::memory_order_release);
}

void QuestEngine::set_high_frequency(bool enabled) {
    high_freq_.store(enabled, std::memory_order_relaxed);
}

void QuestEngine::set_det_interval(int interval) {
    det_interval_tracked_.store(std::clamp(interval, 1, 6), std::memory_order_relaxed);
}

void QuestEngine::set_debug_overrides(int crop_mode, bool disable_rnn, bool request_dump_crop) {
    crop_mode_.store(std::clamp(crop_mode, 0, 2), std::memory_order_relaxed);
    disable_rnn_.store(disable_rnn, std::memory_order_relaxed);
    if (request_dump_crop) {
        dump_crop_req_.store(true, std::memory_order_release);
    }
}

void QuestEngine::det_preprocess(const uint8_t* const imgs[4],
                                 uint8_t* out_nhwc_4_61_81_32,
                                 uint32_t flip180_mask) const {
    const float in_zp = det_conv_params_[0];
    const float out_zp = det_conv_params_[1];
    const float mult = det_conv_params_[2];

    // Transpose weights [32][9] -> [9][32] so the inner 32-channel loop vectorizes cleanly on NEON.
    alignas(16) float wt[9][32];
    alignas(16) float bt[32];
    for (int oc = 0; oc < 32; ++oc) {
        bt[oc] = det_conv_b_[oc];
        for (int k = 0; k < 9; ++k) {
            wt[k][oc] = det_conv_w_[oc * 9 + k];
        }
    }

    uint8_t pool[121 * 161];

    for (int cam = 0; cam < 4; ++cam) {
        const uint8_t* src = imgs[cam];

        // Node 13: 4x4 AvgPool (stride=4, pad=2, count_include_pad=true) -> [121, 161] rounded uint8.
        // Interior [1..119] x [1..159] has zero bounds checks.
        for (int oh = 0; oh < 121; ++oh) {
            const int ih0 = oh * 4 - 2;
            uint8_t* pool_row = pool + oh * 161;
            const bool y_inside = (ih0 >= 0 && ih0 + 3 < 480);

            if (y_inside) {
                const uint8_t* r0 = src + (ih0 + 0) * 640;
                const uint8_t* r1 = src + (ih0 + 1) * 640;
                const uint8_t* r2 = src + (ih0 + 2) * 640;
                const uint8_t* r3 = src + (ih0 + 3) * 640;

                // Left border ow = 0 (iw0 = -2, valid iw in {0, 1})
                {
                    int s = r0[0] + r0[1] + r1[0] + r1[1] + r2[0] + r2[1] + r3[0] + r3[1];
                    pool_row[0] = static_cast<uint8_t>(std::clamp(static_cast<int>(std::nearbyintf(s * 0.0625f)), 0, 255));
                }
                // Interior ow = 1..159 (iw0 = 2..634)
                for (int ow = 1; ow < 160; ++ow) {
                    const int iw0 = ow * 4 - 2;
                    int s = r0[iw0] + r0[iw0 + 1] + r0[iw0 + 2] + r0[iw0 + 3]
                          + r1[iw0] + r1[iw0 + 1] + r1[iw0 + 2] + r1[iw0 + 3]
                          + r2[iw0] + r2[iw0 + 1] + r2[iw0 + 2] + r2[iw0 + 3]
                          + r3[iw0] + r3[iw0 + 1] + r3[iw0 + 2] + r3[iw0 + 3];
                    pool_row[ow] = static_cast<uint8_t>(std::clamp(static_cast<int>(std::nearbyintf(s * 0.0625f)), 0, 255));
                }
                // Right border ow = 160 (iw0 = 638, valid iw in {638, 639})
                {
                    int s = r0[638] + r0[639] + r1[638] + r1[639] + r2[638] + r2[639] + r3[638] + r3[639];
                    pool_row[160] = static_cast<uint8_t>(std::clamp(static_cast<int>(std::nearbyintf(s * 0.0625f)), 0, 255));
                }
            } else {
                for (int ow = 0; ow < 161; ++ow) {
                    const int iw0 = ow * 4 - 2;
                    int s = 0;
                    for (int dy = 0; dy < 4; ++dy) {
                        const int ih = ih0 + dy;
                        if (ih < 0 || ih >= 480) continue;
                        const uint8_t* row = src + ih * 640;
                        for (int dx = 0; dx < 4; ++dx) {
                            const int iw = iw0 + dx;
                            if (iw >= 0 && iw < 640) s += row[iw];
                        }
                    }
                    pool_row[ow] = static_cast<uint8_t>(std::clamp(static_cast<int>(std::nearbyintf(s * 0.0625f)), 0, 255));
                }
            }
        }

        // Optional 180-deg flip for upside-down upper tracking cameras (exact on symmetric 121x161 pool).
        if ((flip180_mask & (1u << cam)) != 0u) {
            std::reverse(pool, pool + 121 * 161);
        }

        // Node 14: 3x3 Conv2d (Cin=1, Cout=32, stride=2, pad=1) -> [61, 81, 32] NHWC uint8.
        uint8_t* cam_out = out_nhwc_4_61_81_32 + cam * (61 * 81 * 32);
        for (int oh = 0; oh < 61; ++oh) {
            const int ih_center = oh * 2;
            const bool y_mid = (ih_center >= 1 && ih_center <= 119);
            uint8_t* row_out = cam_out + oh * (81 * 32);

            for (int ow = 0; ow < 81; ++ow) {
                const int iw_center = ow * 2;
                float p[9];
                if (y_mid && iw_center >= 1 && iw_center <= 159) {
                    const uint8_t* r0 = pool + (ih_center - 1) * 161 + (iw_center - 1);
                    const uint8_t* r1 = r0 + 161;
                    const uint8_t* r2 = r1 + 161;
                    p[0] = static_cast<float>(r0[0]) - in_zp;
                    p[1] = static_cast<float>(r0[1]) - in_zp;
                    p[2] = static_cast<float>(r0[2]) - in_zp;
                    p[3] = static_cast<float>(r1[0]) - in_zp;
                    p[4] = static_cast<float>(r1[1]) - in_zp;
                    p[5] = static_cast<float>(r1[2]) - in_zp;
                    p[6] = static_cast<float>(r2[0]) - in_zp;
                    p[7] = static_cast<float>(r2[1]) - in_zp;
                    p[8] = static_cast<float>(r2[2]) - in_zp;
                } else {
                    for (int kh = 0; kh < 3; ++kh) {
                        const int ih = ih_center + kh - 1;
                        for (int kw = 0; kw < 3; ++kw) {
                            const int iw = iw_center + kw - 1;
                            if (ih >= 0 && ih < 121 && iw >= 0 && iw < 161) {
                                p[kh * 3 + kw] = static_cast<float>(pool[ih * 161 + iw]) - in_zp;
                            } else {
                                p[kh * 3 + kw] = 0.0f;
                            }
                        }
                    }
                }

                uint8_t* dst = row_out + ow * 32;
                alignas(16) float acc[32];
                for (int oc = 0; oc < 32; ++oc) acc[oc] = bt[oc];
                for (int k = 0; k < 9; ++k) {
                    const float pk = p[k];
                    const float* wk = wt[k];
                    for (int oc = 0; oc < 32; ++oc) {
                        acc[oc] += pk * wk[oc];
                    }
                }
                for (int oc = 0; oc < 32; ++oc) {
                    const float v = std::nearbyintf(acc[oc] * mult + out_zp);
                    dst[oc] = static_cast<uint8_t>(v <= 0.0f ? 0 : (v >= 255.0f ? 255 : static_cast<int>(v)));
                }
            }
        }
    }
}

void QuestEngine::det_decode(const uint8_t* out0_16,
                             const uint8_t* out1_8,
                             const uint8_t* out2_8,
                             int img_w,
                             int img_h,
                             DetResult& res,
                             uint32_t flip180_mask) const {
    const float hc_zp = det_post_params_[0];
    const float hc_sc = det_post_params_[1];
    const float hc_mul = det_post_params_[2];
    const float hr_zp = det_post_params_[3];
    const float hr_sc = det_post_params_[4];
    const float hr_mul = det_post_params_[5];

    const float sx = static_cast<float>(img_w) / 640.0f;
    const float sy = static_cast<float>(img_h) / 480.0f;
    const float smax = std::max(sx, sy);

    for (int cam = 0; cam < 4; ++cam) {
        const bool flipped = ((flip180_mask & (1u << cam)) != 0u);
        for (int h = 0; h < 2; ++h) {
            const float cx = (static_cast<float>(out0_16[cam * 4 + h * 2 + 0]) - hc_zp) * hc_sc * hc_mul;
            const float cy = (static_cast<float>(out0_16[cam * 4 + h * 2 + 1]) - hc_zp) * hc_sc * hc_mul;
            const float r = (static_cast<float>(out1_8[cam * 2 + h]) - hr_zp) * hr_sc * hr_mul;
            res.center[cam][h][0] = flipped ? (static_cast<float>(img_w - 1) - cx * sx) : (cx * sx);
            res.center[cam][h][1] = flipped ? (static_cast<float>(img_h - 1) - cy * sy) : (cy * sy);
            res.radius[cam][h] = r * smax;
            res.score[cam][h] = det_hd_lut_[out2_8[cam * 2 + h]];
        }
    }
}

void QuestEngine::apply_ftl(const qmath::Mat4f* xfs,
                            const float* in_nchw,
                            float* out_nchw,
                            int N,
                            int C,
                            int H,
                            int W,
                            float ftl_ratio) {
    const int hw = H * W;
    const int ftl_c = static_cast<int>(std::llround(static_cast<double>(C) * ftl_ratio));
    const int k = ftl_c / 3;
    const int M = k * hw;
    const int rem_elems = (C - ftl_c) * hw;

    for (int n = 0; n < N; ++n) {
        const float* src_n = in_nchw + n * C * hw;
        float* dst_n = out_nchw + n * C * hw;

        if (ftl_c > 0) {
            const qmath::Mat4f& T = xfs[n];
            const float r00 = T(0, 0), r01 = T(0, 1), r02 = T(0, 2), tx = T(0, 3);
            const float r10 = T(1, 0), r11 = T(1, 1), r12 = T(1, 2), ty = T(1, 3);
            const float r20 = T(2, 0), r21 = T(2, 1), r22 = T(2, 2), tz = T(2, 3);

            // Channel-grouped [3, (ftl_c/3)*H*W] — NOT interleaved!
            const float* px = src_n;
            const float* py = src_n + M;
            const float* pz = src_n + 2 * M;
            float* ox = dst_n;
            float* oy = dst_n + M;
            float* oz = dst_n + 2 * M;

            for (int m = 0; m < M; ++m) {
                const float x = px[m];
                const float y = py[m];
                const float z = pz[m];
                ox[m] = r00 * x + r01 * y + r02 * z + tx;
                oy[m] = r10 * x + r11 * y + r12 * z + ty;
                oz[m] = r20 * x + r21 * y + r22 * z + tz;
            }
        }
        if (rem_elems > 0) {
            std::memcpy(dst_n + ftl_c * hw, src_n + ftl_c * hw, static_cast<size_t>(rem_elems) * sizeof(float));
        }
    }
}

void QuestEngine::compute_view_xfs(const float fx[4],
                                   const qmath::Mat4f E[4],
                                   qmath::Mat4f T_camera_image[4],
                                   qmath::Mat4f T_canonical_image[4],
                                   qmath::Mat4f T_camera0_canonical[2]) {
    for (int i = 0; i < 4; ++i) {
        T_camera_image[i] = qmath::Mat4f::identity();
        T_camera_image[i](2, 2) = fx[i] / 200.0f;
    }

    for (int h = 0; h < 2; ++h) {
        const int i0 = h * 2;
        const int i1 = h * 2 + 1;

        T_camera0_canonical[h] = T_camera_image[i0];
        T_canonical_image[i0] = qmath::Mat4f::identity();

        qmath::Mat4f S0_inv = qmath::Mat4f::identity();
        S0_inv(2, 2) = (fx[i0] > 1e-6f) ? (200.0f / fx[i0]) : 1.0f;

        // T_canonical_image[h, 1] = inv(S_0) * E_0 * inv(E_1) * S_1
        qmath::Mat4f E0_E1inv = qmath::mul(E[i0], qmath::inv_ortho(E[i1]));
        T_canonical_image[i1] = qmath::mul(qmath::mul(S0_inv, E0_E1inv), T_camera_image[i1]);
    }
}

void QuestEngine::dpe_cpu_pre_fusion(const float* per_view_feats_4_60_4_4,
                                     const qmath::Mat4f T_camera_image[4],
                                     const qmath::Mat4f T_canonical_image[4],
                                     float* sv_feats_2_60_4_4,
                                     float* mv_canon_2_120_4_4) const {
    // Single-view fallback branch: slice cam0 per hand (indices 0 and 2).
    qmath::Mat4f sv_xfs[2] = {T_camera_image[0], T_camera_image[2]};
    float sv_in[2 * 60 * 16];
    std::memcpy(sv_in, per_view_feats_4_60_4_4, 60 * 16 * sizeof(float));
    std::memcpy(sv_in + 60 * 16, per_view_feats_4_60_4_4 + 2 * 60 * 16, 60 * 16 * sizeof(float));
    apply_ftl(sv_xfs, sv_in, sv_feats_2_60_4_4, 2, 60, 4, 4, 0.5f);

    // Multi-view canonical FTL: (4, 60, 4, 4) -> reinterpret as (2, 120, 4, 4).
    apply_ftl(T_canonical_image, per_view_feats_4_60_4_4, mv_canon_2_120_4_4, 4, 60, 4, 4, 0.5f);
}

void QuestEngine::dpe_cpu_post_fusion(const float* sv_feats_2_60_4_4,
                                      const float* fused_2_60_4_4,
                                      const float valid_multi_view[2],
                                      const qmath::Mat4f T_camera0_canonical[2],
                                      const qmath::Mat4f T_cur_prev[2],
                                      const float* rnn_mem_in_2_18_4_4,
                                      const float skel_scale[2],
                                      const qmath::Mat4f E_cam0[2],
                                      bool do_shape_prediction,
                                      DpeCpuOutputs& out,
                                      bool strict_mv_scale_gate,
                                      const bool* per_hand_shape_pred,
                                      bool compute_mg_features) const {
    // 1. Transform fused multi-view features back to cam0 and blend with single-view fallback.
    float mv_feats[2 * 60 * 16];
    apply_ftl(T_camera0_canonical, fused_2_60_4_4, mv_feats, 2, 60, 4, 4, 0.5f);

    for (int h = 0; h < 2; ++h) {
        const float w_mv = valid_multi_view[h];
        const float w_sv = 1.0f - w_mv;
        const float* sv = sv_feats_2_60_4_4 + h * 60 * 16;
        const float* mv = mv_feats + h * 60 * 16;
        float* dst = out.img_features + h * 60 * 16;
        for (int i = 0; i < 60 * 16; ++i) {
            dst[i] = sv[i] * w_sv + mv[i] * w_mv;
        }
    }

    // 2. Hand existence head (_img_feat_regressor: c14 3x3 pad0 ReLU -> c15 1x1 -> avgpool 2x2 -> sigmoid).
    float exist_mid[60 * 4];
    float exist_out[4];
    for (int h = 0; h < 2; ++h) {
        const float* img_f = out.img_features + h * 60 * 16;
        conv3x3_pad0_4x4_to_2x2(img_f, c14_exist0_.w, c14_exist0_.b, 60, 60,
                                c14_exist0_.clamp_min, c14_exist0_.clamp_max, exist_mid);
        conv1x1_nchw(exist_mid, c15_exist1_.w, c15_exist1_.b, 60, 1, 4,
                     c15_exist1_.clamp_min, c15_exist1_.clamp_max, exist_out);
        const float logit = 0.25f * (exist_out[0] + exist_out[1] + exist_out[2] + exist_out[3]);
        out.hand_existence[h] = sigmoidf_fast(logit);

        // 2b. Microgesture image feature projection (_feature_proj_encode: Conv2d(60->128, 4x4, valid)).
        if (compute_mg_features) {
            conv4x4_valid_4x4(img_f, c16_mg_proj_.w, c16_mg_proj_.b, 60, 128,
                              c16_mg_proj_.clamp_min, c16_mg_proj_.clamp_max, out.mg_img_features[h]);
        }
    }

    // 3. Temporal SimpleConvRNN: warp memory with T_cur_prev -> cat([mem(18), img(60)]) -> c6 -> c7 -> c8.
    float warped_mem[2 * 18 * 16];
    apply_ftl(T_cur_prev, rnn_mem_in_2_18_4_4, warped_mem, 2, 18, 4, 4, 0.5f);

    float rnn_buf_a[78 * 16];
    float rnn_buf_b[78 * 16];
    for (int h = 0; h < 2; ++h) {
        std::memcpy(rnn_buf_a, warped_mem + h * 18 * 16, 18 * 16 * sizeof(float));
        std::memcpy(rnn_buf_a + 18 * 16, out.img_features + h * 60 * 16, 60 * 16 * sizeof(float));

        conv1x1_nchw(rnn_buf_a, c6_rnn0_.w, c6_rnn0_.b, 78, 78, 16,
                     c6_rnn0_.clamp_min, c6_rnn0_.clamp_max, rnn_buf_b);
        conv1x1_nchw(rnn_buf_b, c7_rnn1_.w, c7_rnn1_.b, 78, 78, 16,
                     c7_rnn1_.clamp_min, c7_rnn1_.clamp_max, rnn_buf_a);
        conv1x1_nchw(rnn_buf_a, c8_rnn2_.w, c8_rnn2_.b, 78, 78, 16,
                     c8_rnn2_.clamp_min, c8_rnn2_.clamp_max, rnn_buf_b);

        std::memcpy(out.rnn_mem_out + h * 18 * 16, rnn_buf_b, 18 * 16 * sizeof(float));
        std::memcpy(out.temporal_feat + h * 60 * 16, rnn_buf_b + 18 * 16, 60 * 16 * sizeof(float));
    }

    // 4. Skeleton feature encoder (_skel_proj_layers: Linear(132->64) -> (4,4,4) -> BN(eps=1e-5) -> ReLU).
    float skel_feat[2 * 4 * 16];
    float bn_scale[4];
    for (int c = 0; c < 4; ++c) {
        bn_scale[c] = c2_bn_w_[c] / std::sqrt(c5_bn_var_[c] + 1e-5f);
    }
    for (int h = 0; h < 2; ++h) {
        float skel_in[132];
        const float sc = skel_scale[h];
        // torch.cat([joint_rotation_axes (22,3), joint_rest_positions (22,3)], dim=-1).reshape(132)
        for (int j = 0; j < 22; ++j) {
            skel_in[j * 6 + 0] = dpe_rest_axes_[j * 3 + 0];
            skel_in[j * 6 + 1] = dpe_rest_axes_[j * 3 + 1];
            skel_in[j * 6 + 2] = dpe_rest_axes_[j * 3 + 2];
            skel_in[j * 6 + 3] = dpe_rest_pos_m_[j * 3 + 0] * sc;
            skel_in[j * 6 + 4] = dpe_rest_pos_m_[j * 3 + 1] * sc;
            skel_in[j * 6 + 5] = dpe_rest_pos_m_[j * 3 + 2] * sc;
        }
        float* dst = skel_feat + h * 64;
        for (int o = 0; o < 64; ++o) {
            const float* w_row = c1_skel_lin_.w + o * 132;
            float acc = c1_skel_lin_.b[o];
            for (int i = 0; i < 132; ++i) acc += w_row[i] * skel_in[i];
            acc = clamp_act(acc, c1_skel_lin_.clamp_min, c1_skel_lin_.clamp_max);
            const int ch = o / 16;
            const float bn = (acc - c4_bn_mean_[ch]) * bn_scale[ch] + c3_bn_b_[ch];
            dst[o] = bn > 0.0f ? bn : 0.0f;
        }
    }

    // 5. Primary pose regressor (_skel_pose_regressor: cat(60,4)->64 -> 2 ResBlocks -> 1x1(62) -> AvgPool).
    float pose_x[64 * 16];
    float pose_mid[64 * 16];
    float pose_r0[64 * 16];
    float pose_r1[64 * 16];
    float pose_head[62 * 16];

    for (int h = 0; h < 2; ++h) {
        std::memcpy(pose_x, out.temporal_feat + h * 60 * 16, 60 * 16 * sizeof(float));
        std::memcpy(pose_x + 60 * 16, skel_feat + h * 4 * 16, 4 * 16 * sizeof(float));

        conv3x3_pad1_4x4(pose_x, c9_pose_r0c0_.w, c9_pose_r0c0_.b, 64, 64,
                         c9_pose_r0c0_.clamp_min, c9_pose_r0c0_.clamp_max, pose_mid);
        conv3x3_pad1_4x4(pose_mid, c10_pose_r0c1_.w, c10_pose_r0c1_.b, 64, 64,
                         c10_pose_r0c1_.clamp_min, c10_pose_r0c1_.clamp_max, pose_r0);
        for (int i = 0; i < 64 * 16; ++i) {
            float v = pose_r0[i] + pose_x[i];
            pose_r0[i] = v > 0.0f ? v : 0.0f;
        }

        conv3x3_pad1_4x4(pose_r0, c11_pose_r1c0_.w, c11_pose_r1c0_.b, 64, 64,
                         c11_pose_r1c0_.clamp_min, c11_pose_r1c0_.clamp_max, pose_mid);
        conv3x3_pad1_4x4(pose_mid, c12_pose_r1c1_.w, c12_pose_r1c1_.b, 64, 64,
                         c12_pose_r1c1_.clamp_min, c12_pose_r1c1_.clamp_max, pose_r1);
        for (int i = 0; i < 64 * 16; ++i) {
            float v = pose_r1[i] + pose_r0[i];
            pose_r1[i] = v > 0.0f ? v : 0.0f;
        }

        conv1x1_nchw(pose_r1, c13_pose_out_.w, c13_pose_out_.b, 64, 62, 16,
                     c13_pose_out_.clamp_min, c13_pose_out_.clamp_max, pose_head);

        float pooled[62];
        for (int c = 0; c < 62; ++c) {
            const float* ch = pose_head + c * 16;
            float s = 0.0f;
            for (int p = 0; p < 16; ++p) s += ch[p];
            pooled[c] = s * 0.0625f;
        }

        std::memcpy(out.joint_angles[h], pooled, 20 * sizeof(float));
        std::memcpy(out.wrist_xfs[h], pooled + 20, 21 * sizeof(float));
        std::memcpy(out.unc_raw[h], pooled + 41, 21 * sizeof(float));

        const float* sig_tbl = (valid_multi_view[h] > 0.5f) ? sigma_mv_ : sigma_sv_;
        for (int k = 0; k < 21; ++k) {
            const float sp = std::max(softplusf(out.unc_raw[h][k]), 1e-5f);
            out.unc_sigma[h][k] = sp * sig_tbl[k];
        }
        compute_unc_confidences(out.unc_sigma[h],
                                cfg_.palm_sigma_thresh,
                                cfg_.fingertip_sigma_thresh,
                                cfg_.local_sigma_thresh,
                                out.local_confidence[h],
                                out.palm_confidence[h],
                                out.finger_confidence[h]);

        // 7-point Procrustes / Kabsch SVD in meters -> cam0 -> world.
        out.wrist_T_cam0[h] = qmath::procrustes_align(wrist_sample_pts_, out.wrist_xfs[h], 7);
        qmath::Mat4f W_world = qmath::mul(qmath::inv_ortho(E_cam0[h]), out.wrist_T_cam0[h]);
        if (h == 0) {
            // P0-2: DPEV30MG wrist frame is defaultProfile Left = Rx(180) * defaultfbx_restSkeletons[0].
            // Right-multiply by Rx(180) = diag(1, -1, -1) (det = +1) so FK on restSkeletons[0] matches world.
            for (int r = 0; r < 3; ++r) {
                W_world(r, 1) = -W_world(r, 1);
                W_world(r, 2) = -W_world(r, 2);
            }
        } else {
            // Right-multiply by M_x = diag(-1, 1, 1, 1): negate column 0 so det(W_world) = +1
            // and defaultfbx_restSkeletons[1] matches world.
            for (int r = 0; r < 3; ++r) {
                W_world(r, 0) = -W_world(r, 0);
            }
        }
        out.wrist_T_world[h] = W_world;
    }

    // 6. Optional scale / shape regressor (_preds_pose_regressor on temporal_feat 60ch).
    // P0-3: When strict_mv_scale_gate is enabled (live runtime), only run _preds_pose_regressor
    // on multi-view high-confidence hands (valid_multi_view[h] > 0.5 && hand_existence[h] > 0.7).
    if (do_shape_prediction) {
        float sc_mid[60 * 16];
        float sc_r0[60 * 16];
        float sc_r1[60 * 16];
        float sc_out0[16];

        for (int h = 0; h < 2; ++h) {
            if ((per_hand_shape_pred && !per_hand_shape_pred[h]) ||
                (strict_mv_scale_gate &&
                 !(valid_multi_view[h] > 0.5f && out.hand_existence[h] > 0.7f))) {
                out.pred_skel_scale[h] = skel_scale[h];
                continue;
            }
            const float* tf = out.temporal_feat + h * 60 * 16;

            conv3x3_pad1_4x4(tf, c17_scale_r0c0_.w, c17_scale_r0c0_.b, 60, 60,
                             c17_scale_r0c0_.clamp_min, c17_scale_r0c0_.clamp_max, sc_mid);
            conv3x3_pad1_4x4(sc_mid, c18_scale_r0c1_.w, c18_scale_r0c1_.b, 60, 60,
                             c18_scale_r0c1_.clamp_min, c18_scale_r0c1_.clamp_max, sc_r0);
            for (int i = 0; i < 60 * 16; ++i) {
                float v = sc_r0[i] + tf[i];
                sc_r0[i] = v > 0.0f ? v : 0.0f;
            }

            conv3x3_pad1_4x4(sc_r0, c19_scale_r1c0_.w, c19_scale_r1c0_.b, 60, 60,
                             c19_scale_r1c0_.clamp_min, c19_scale_r1c0_.clamp_max, sc_mid);
            conv3x3_pad1_4x4(sc_mid, c20_scale_r1c1_.w, c20_scale_r1c1_.b, 60, 60,
                             c20_scale_r1c1_.clamp_min, c20_scale_r1c1_.clamp_max, sc_r1);
            for (int i = 0; i < 60 * 16; ++i) {
                float v = sc_r1[i] + sc_r0[i];
                sc_r1[i] = v > 0.0f ? v : 0.0f;
            }

            // Only output channel 0 (`skel_scales` = [0:1]) is needed from c21_scale_out (63x60x1x1).
            conv1x1_nchw(sc_r1, c21_scale_out_.w, c21_scale_out_.b, 60, 1, 16,
                         c21_scale_out_.clamp_min, c21_scale_out_.clamp_max, sc_out0);
            float s = 0.0f;
            for (int p = 0; p < 16; ++p) s += sc_out0[p];
            out.pred_skel_scale[h] = std::exp(s * 0.0625f);
        }
    } else {
        out.pred_skel_scale[0] = skel_scale[0];
        out.pred_skel_scale[1] = skel_scale[1];
    }
}

void QuestEngine::compute_fk(int hand_idx,
                             const qmath::Mat4f& W_world,
                             const float joint_angles_20[20],
                             float skel_scale,
                             bool clamp_limits,
                             FkOutput& out) const {
    float theta[22] = {};
    for (int u = 0; u < 20; ++u) {
        float a = joint_angles_20[u];
        if (clamp_limits) {
            const float lo = skel_joint_limits_[(hand_idx * 22 + u) * 2 + 0];
            const float hi = skel_joint_limits_[(hand_idx * 22 + u) * 2 + 1];
            a = std::clamp(a, lo, hi);
        }
        theta[u] = a;
    }
    theta[20] = 0.0f; // WRIST_AA
    theta[21] = 0.0f; // WRIST_FE

    // Exact bone -> Utility::Joint DoF mapping (quest_runtime_spec.md §6.1).
    static constexpr int kBoneDofCount[19] = {
        0, 2, 1, 1, 1, 1, 2, 1, 1, 2, 1, 1, 2, 1, 1, 0, 2, 1, 1
    };
    static constexpr int kBoneDofs[19][2] = {
        {-1, -1}, {20, 21},
        {0, -1},  {1, -1},  {2, -1},  {3, -1},
        {4, 5},   {6, -1},  {7, -1},
        {8, 9},   {10, -1}, {11, -1},
        {12, 13}, {14, -1}, {15, -1},
        {-1, -1}, {16, 17}, {18, -1}, {19, -1}
    };

    const qmath::Mat3f R_w = W_world.rot();
    const qmath::Vec3f t_w_mm = W_world.trans() * 1000.0f;

    qmath::Vec3f p_mm[19];
    for (int b = 0; b < 19; ++b) {
        const float* bt = skel_bone_t_mm_ + (hand_idx * 19 + b) * 3;
        const float* bq = skel_bone_q_xyzw_ + (hand_idx * 19 + b) * 4;
        const qmath::Vec3f t_scaled{bt[0] * skel_scale, bt[1] * skel_scale, bt[2] * skel_scale};
        const qmath::Mat3f R_rest = qmath::quat_to_mat3(qmath::Quatf{bq[0], bq[1], bq[2], bq[3]});

        qmath::Mat3f R_joint = qmath::Mat3f::identity();
        const int ndof = kBoneDofCount[b];
        if (ndof == 1) {
            const int u0 = kBoneDofs[b][0];
            const float* ax0 = skel_joint_axes_ + (hand_idx * 22 + u0) * 3;
            R_joint = qmath::axis_angle_to_mat3({ax0[0], ax0[1], ax0[2]}, theta[u0]);
        } else if (ndof == 2) {
            const int u0 = kBoneDofs[b][0];
            const int u1 = kBoneDofs[b][1];
            const float* ax0 = skel_joint_axes_ + (hand_idx * 22 + u0) * 3;
            const float* ax1 = skel_joint_axes_ + (hand_idx * 22 + u1) * 3;
            const qmath::Mat3f R0 = qmath::axis_angle_to_mat3({ax0[0], ax0[1], ax0[2]}, theta[u0]);
            const qmath::Mat3f R1 = qmath::axis_angle_to_mat3({ax1[0], ax1[1], ax1[2]}, theta[u1]);
            R_joint = qmath::mul(R0, R1);
        }

        const int parent = skel_bone_parent_idx_[b];
        if (parent < 0) {
            p_mm[b] = t_w_mm + qmath::mul_vec(R_w, t_scaled);
            out.bone_rot[b] = qmath::mul(R_w, R_rest);
        } else {
            p_mm[b] = p_mm[parent] + qmath::mul_vec(out.bone_rot[parent], t_scaled);
            out.bone_rot[b] = qmath::mul(qmath::mul(out.bone_rot[parent], R_rest), R_joint);
        }
        out.bone_pos_m[b] = p_mm[b] * 0.001f;
    }

    // 6 markers: [thumb_tip(5), index_tip(8), middle_tip(11), ring_tip(14), pinky_tip(18), palm(1)]
    static constexpr int kMarkerParent[6] = {5, 8, 11, 14, 18, 1};
    for (int m = 0; m < 6; ++m) {
        const int pb = kMarkerParent[m];
        const float* mo = skel_markers_mm_ + (hand_idx * 6 + m) * 3;
        const qmath::Vec3f off_mm{mo[0] * skel_scale, mo[1] * skel_scale, mo[2] * skel_scale};
        out.marker_pos_m[m] = (p_mm[pb] + qmath::mul_vec(out.bone_rot[pb], off_mm)) * 0.001f;
    }

    // Exact verified Quest-to-OpenXR bone basis rotation (det = +1):
    //   Left:  [[0, 0, -1], [0, -1, 0], [-1, 0, 0]]
    //   Right: [[0, 0,  1], [0,  1, 0], [-1, 0, 0]]
    qmath::Mat3f R_q2xr{};
    if (hand_idx == 0) {
        R_q2xr(0, 0) =  0.0f; R_q2xr(0, 1) =  0.0f; R_q2xr(0, 2) = -1.0f;
        R_q2xr(1, 0) =  0.0f; R_q2xr(1, 1) = -1.0f; R_q2xr(1, 2) =  0.0f;
        R_q2xr(2, 0) = -1.0f; R_q2xr(2, 1) =  0.0f; R_q2xr(2, 2) =  0.0f;
    } else {
        R_q2xr(0, 0) =  0.0f; R_q2xr(0, 1) =  0.0f; R_q2xr(0, 2) =  1.0f;
        R_q2xr(1, 0) =  0.0f; R_q2xr(1, 1) =  1.0f; R_q2xr(1, 2) =  0.0f;
        R_q2xr(2, 0) = -1.0f; R_q2xr(2, 1) =  0.0f; R_q2xr(2, 2) =  0.0f;
    }

    auto bone_q_xr = [&](int b) -> qmath::Quatf {
        return qmath::mat3_to_quat(qmath::mul(out.bone_rot[b], R_q2xr));
    };

    const qmath::Vec3f& p_wrist = out.bone_pos_m[1];
    const qmath::Quatf q_wrist = bone_q_xr(1);
    const qmath::Vec3f wrist_dorsal_y = qmath::normalized(
        qmath::rotate(q_wrist, {0.0f, 1.0f, 0.0f}), {0.0f, 1.0f, 0.0f});

    // Helper: OpenXR metacarpal orientation has -Z pointing cleanly from metacarpal base toward
    // its MCP knuckle and +Y aligned with the dorsal wrist normal (eliminates the Quest pinky0
    // 24 deg roll / 16.9 mm lateral gap discontinuity on PICO's skinned hand mesh).
    auto metacarpal_rot = [&](const qmath::Vec3f& p_meta, const qmath::Vec3f& p_mcp) -> qmath::Quatf {
        const qmath::Vec3f dir = p_mcp - p_meta;
        if (qmath::norm(dir) < 1e-4f) return q_wrist;
        return quat_from_forward_up(dir, wrist_dorsal_y);
    };

    // 1: WRIST (0: PALM is computed below as midpoint of middle metacarpal & middle1 per P1-7 / pico_abi_spec §6.1)
    out.xr_pos_m[1] = p_wrist;
    out.xr_rot[1] = q_wrist;

    // 2..5: THUMB {META=thumb1(3, carrying THUMB_CMC_AA per P1-7), PROX=thumb2(4), DIST=thumb3(5), TIP=thumb_tip}
    out.xr_pos_m[2] = out.bone_pos_m[3]; out.xr_rot[2] = bone_q_xr(3);
    out.xr_pos_m[3] = out.bone_pos_m[4]; out.xr_rot[3] = bone_q_xr(4);
    out.xr_pos_m[4] = out.bone_pos_m[5]; out.xr_rot[4] = bone_q_xr(5);
    out.xr_pos_m[5] = out.marker_pos_m[0]; out.xr_rot[5] = out.xr_rot[4];

    // 6..10: INDEX
    out.xr_pos_m[6] = p_wrist + (out.bone_pos_m[6] - p_wrist) * 0.35f;
    out.xr_rot[6]   = metacarpal_rot(out.xr_pos_m[6], out.bone_pos_m[6]);
    out.xr_pos_m[7] = out.bone_pos_m[6]; out.xr_rot[7] = bone_q_xr(6);
    out.xr_pos_m[8] = out.bone_pos_m[7]; out.xr_rot[8] = bone_q_xr(7);
    out.xr_pos_m[9] = out.bone_pos_m[8]; out.xr_rot[9] = bone_q_xr(8);
    out.xr_pos_m[10] = out.marker_pos_m[1]; out.xr_rot[10] = out.xr_rot[9];

    // 11..15: MIDDLE
    out.xr_pos_m[11] = p_wrist + (out.bone_pos_m[9] - p_wrist) * 0.35f;
    out.xr_rot[11]   = metacarpal_rot(out.xr_pos_m[11], out.bone_pos_m[9]);
    out.xr_pos_m[12] = out.bone_pos_m[9];  out.xr_rot[12] = bone_q_xr(9);
    out.xr_pos_m[13] = out.bone_pos_m[10]; out.xr_rot[13] = bone_q_xr(10);
    out.xr_pos_m[14] = out.bone_pos_m[11]; out.xr_rot[14] = bone_q_xr(11);
    out.xr_pos_m[15] = out.marker_pos_m[2]; out.xr_rot[15] = out.xr_rot[14];

    // 0: PALM = anatomical midpoint of middle metacarpal (11) and middle1/proximal (12)
    out.xr_pos_m[0] = (out.xr_pos_m[11] + out.xr_pos_m[12]) * 0.5f;
    out.xr_rot[0] = out.xr_rot[11];

    // 16..20: RING
    out.xr_pos_m[16] = p_wrist + (out.bone_pos_m[12] - p_wrist) * 0.35f;
    out.xr_rot[16]   = metacarpal_rot(out.xr_pos_m[16], out.bone_pos_m[12]);
    out.xr_pos_m[17] = out.bone_pos_m[12]; out.xr_rot[17] = bone_q_xr(12);
    out.xr_pos_m[18] = out.bone_pos_m[13]; out.xr_rot[18] = bone_q_xr(13);
    out.xr_pos_m[19] = out.bone_pos_m[14]; out.xr_rot[19] = bone_q_xr(14);
    out.xr_pos_m[20] = out.marker_pos_m[3]; out.xr_rot[20] = out.xr_rot[19];

    // 21..25: LITTLE (uniform 0.35 wrist->pinky1 metacarpal base + aligned OpenXR metacarpal orientation)
    out.xr_pos_m[21] = p_wrist + (out.bone_pos_m[16] - p_wrist) * 0.35f;
    out.xr_rot[21]   = metacarpal_rot(out.xr_pos_m[21], out.bone_pos_m[16]);
    out.xr_pos_m[22] = out.bone_pos_m[16]; out.xr_rot[22] = bone_q_xr(16);
    out.xr_pos_m[23] = out.bone_pos_m[17]; out.xr_rot[23] = bone_q_xr(17);
    out.xr_pos_m[24] = out.bone_pos_m[18]; out.xr_rot[24] = bone_q_xr(18);
    out.xr_pos_m[25] = out.marker_pos_m[4]; out.xr_rot[25] = out.xr_rot[24];
}

void QuestEngine::build_hand_state(int hand_idx,
                                   bool tracked,
                                   const FkOutput& fk,
                                   const qmath::Mat4d& T_World_H,
                                   const qmath::Mat4d& T_Wxr_B,
                                   float dt,
                                   int64_t qtime_ns,
                                   int64_t out_ts_ns,
                                   HandState& st) {
    std::memset(&st, 0, sizeof(HandState));
    st.SampleTimeStamp = qtime_ns;
    st.OutputTimeStamp = out_ts_ns;
    st.PoseType = static_cast<int16_t>(HandPoseType::normal);
    st.HandType = (hand_idx == 0) ? SkeletonType::HandLeft : SkeletonType::HandRight;
    st.HandScale = hand_state_[hand_idx].skel_scale;
    st.ClickType = static_cast<int16_t>(HandClickType::null_click);

    // Reject non-finite FK joint poses before publishing any valid joint/gesture/action fields.
    bool fk_finite = tracked;
    for (int j = 0; j < 26 && fk_finite; ++j) {
        const auto& p = fk.xr_pos_m[j];
        const auto& q = fk.xr_rot[j];
        if (!qmath::is_finite(p) ||
            !std::isfinite(q.x) || !std::isfinite(q.y) ||
            !std::isfinite(q.z) || !std::isfinite(q.w)) {
            fk_finite = false;
        }
    }
    if (!fk_finite) {
        st.Status = 0;
        st.HandConfidence = pvrConfidence_LOW;
        st.ClickStrength = 0.0f;
        st.Pinches = 0;
        for (int i = 0; i < 5; ++i) {
            st.PinchStrength[i] = 0.0f;
        }
        st.AimActionReadyOpenxr = false;
        st.AimActionValueOpenxr = 0.0f;
        for (int f = 0; f < 4; ++f) {
            st.PinchActionReadyOpenxr[f] = false;
            st.PinchActionValueOpenxr[f] = 0.0f;
            hand_state_[hand_idx].finger_pinching[f] = false;
        }
        hand_state_[hand_idx].pinching = false;
        hand_state_[hand_idx].pinch_sm = PinchMachineState{};
        hand_state_[hand_idx].mg_det.reset_transient();
        hand_state_[hand_idx].gesture_state = PicoGestureState{};
        return;
    }

    // Fill 26 OpenXR joints + RootPose (wrist).
    for (int j = 0; j < 26; ++j) {
        st.BonePose[j].locationFlags = HandJointLocationBits::kAllValidTracked;
        st.BonePose[j].pose = make_posef(fk.xr_rot[j], fk.xr_pos_m[j]);
        st.BonePose[j].radius = kDefaultJointRadiusMeters;
    }
    // P1-3: Stock leaves RootPose.locationFlags = 0 (pico_abi_spec.md §5.2).
    st.RootPose.locationFlags = 0;
    st.RootPose.pose = st.BonePose[XR_HAND_JOINT_WRIST_EXT].pose;
    st.RootPose.radius = kDefaultJointRadiusMeters;

    // Pinch / Click detection: Quest 2 v2.10.0 MGV30MG neural PinchStart/PinchEnd fused with
    // scale-normalized geometric thumb_tip (5) <-> index_tip (10) failsafe.
    const qmath::Vec3f& thumb_tip = fk.xr_pos_m[XR_HAND_JOINT_THUMB_TIP_EXT];
    const qmath::Vec3f& index_tip = fk.xr_pos_m[XR_HAND_JOINT_INDEX_TIP_EXT];
    const qmath::Vec3f& middle_tip = fk.xr_pos_m[XR_HAND_JOINT_MIDDLE_TIP_EXT];
    const qmath::Vec3f& ring_tip = fk.xr_pos_m[XR_HAND_JOINT_RING_TIP_EXT];
    const qmath::Vec3f& pinky_tip = fk.xr_pos_m[XR_HAND_JOINT_LITTLE_TIP_EXT];

    const float sc = std::max(hand_state_[hand_idx].skel_scale, 0.5f);
    const float d_pinch = qmath::norm(thumb_tip - index_tip);
    const float d_pinch_norm = d_pinch / sc;

    const bool mg_ready = cfg_.enable_mg30_pinch &&
                          mg30_weights_.loaded &&
                          (hand_state_[hand_idx].mg_state.frames_seen >= 4);
    const bool thumb_idx_conf_ok = (hand_state_[hand_idx].last_finger_conf[0] >= 0.25f) &&
                                   (hand_state_[hand_idx].last_finger_conf[1] >= 0.25f);
    update_pinch_state(hand_state_[hand_idx].pinch_sm,
                       d_pinch_norm,
                       mg_ready,
                       hand_state_[hand_idx].last_mg_probs,
                       thumb_idx_conf_ok);
    const bool pinching = hand_state_[hand_idx].pinch_sm.pinching;
    hand_state_[hand_idx].pinching = pinching;

    // Keep continuous analog strength smooth and finite; classify active clicks with stock
    // 0x264D24-0x264E48 segment comparison (pinch_click=1 vs knock_click=0).
    const float click_strength = std::isfinite(d_pinch_norm)
                                     ? std::clamp((0.045f - d_pinch_norm) / 0.030f, 0.0f, 1.0f)
                                     : 0.0f;
    st.ClickStrength = click_strength;
    st.ClickType = pinching ? classify_click_type(fk.xr_pos_m)
                            : static_cast<int16_t>(HandClickType::null_click);

    // P0-1 & P1-3: Head center pose T_World_H and Body/IMU pose T_Wxr_B for stock HCI predicates.
    const qmath::Vec3f head_pos = T_World_H.trans().to_f();
    const qmath::Mat3f head_rot = T_World_H.rot().to_f();
    const qmath::Vec3d wrist_w_d(fk.xr_pos_m[XR_HAND_JOINT_WRIST_EXT]);
    const qmath::Vec3f wrist_in_body =
        qmath::transform_point(qmath::inv_ortho(T_Wxr_B), wrist_w_d).to_f();

    // PICO-exact system/fist/release/ray-valid evaluation (matches stock sub_262C68 / sub_25E25C /
    // sub_25E7F4 / sub_25DA6C / sub_25DEA8).
    auto& gs = hand_state_[hand_idx].gesture_state;
    eval_pico_gestures(gs, fk.xr_pos_m, fk.xr_rot[XR_HAND_JOINT_WRIST_EXT],
                       head_pos, head_rot, wrist_in_body);

    uint16_t status = HandStatusBits::kHandTracked;
    if (pinching)          status |= HandStatusBits::kInputStateValid;
    if (gs.ray_valid)      status |= HandStatusBits::kRayValid;
    if (gs.sys_gesture)    status |= HandStatusBits::kSystemGestureInProgress;
    if (gs.fist_active)    status |= HandStatusBits::kFistGesture;
    if (gs.release_active) status |= HandStatusBits::kReleaseGesture;

    st.Status = static_cast<int16_t>(status);
    st.HandConfidence = (hand_state_[hand_idx].last_local_conf >= 0.50f &&
                         hand_state_[hand_idx].last_palm_conf >= 0.30f)
                            ? pvrConfidence_HIGH
                            : pvrConfidence_LOW;

    // PICO-exact HCI interaction ray (reverse-engineered verbatim from stock sub_25EAE0 + sub_25E970):
    //   1. P_hand = wrist + R_wrist * ((L?+0.01:-0.01), -0.09, -0.30) m, 1-Euro(0.1, 8.0, 2.0).
    //   2. P_chest = head + R_head * (0.0, -0.07, +0.09) m, 1-Euro(0.1, 10.0, 0.5).
    //   3. Virtual shoulder pivot:
    //        d_xz = (P_chest.x - P_hand.x, P_chest.z - P_hand.z), r_xz = |d_xz|,
    //        offset = min(r_xz / 1.5, 0.15), angle = asin(offset / r_xz),
    //        dir_sh_xz = normalize(R_y((R?+1:-1) * angle) * d_xz),
    //        P_shoulder.xz = P_hand.xz + 0.6 * dir_sh_xz,
    //        P_shoulder.y  = (P_chest.y - 0.5) + 0.5 * ((P_chest.y + 0.3 - P_hand.y) / 0.9).
    //   4. ray_dir = normalize(P_hand - P_shoulder).
    //   5. aim_origin = p_base + ray_dir * (max(proj(index_tip), proj(middle_tip), 0.03) + 0.03),
    //        where p_base = 0.5 * (thumb_distal + 0.5 * (index_interm + index_distal)), 1-Euro(0.3, 8.0, 2.0).
    const qmath::Vec3f& p_wrist_xr = fk.xr_pos_m[XR_HAND_JOINT_WRIST_EXT];
    const qmath::Quatf& q_wrist_xr = fk.xr_rot[XR_HAND_JOINT_WRIST_EXT];
    const qmath::Vec3f hand_anchor_local{(hand_idx == 0) ? 0.010f : -0.010f, -0.090f, -0.300f};
    const qmath::Vec3f hand_anchor_raw = p_wrist_xr + qmath::rotate(q_wrist_xr, hand_anchor_local);

    const qmath::Vec3f chest_local{0.0f, -0.07f, 0.09f};
    const qmath::Vec3f chest_raw = head_pos + qmath::mul_vec(head_rot, chest_local);

    const qmath::Vec3f p_hand =
        cfg_.enable_filtering ? hand_state_[hand_idx].ray_hand_filter.filter(hand_anchor_raw, dt) : hand_anchor_raw;
    const qmath::Vec3f p_chest =
        cfg_.enable_filtering ? hand_state_[hand_idx].ray_chest_filter.filter(chest_raw, dt) : chest_raw;

    qmath::Vec3f ray_dir;
    const float dx_ch = p_chest.x - p_hand.x;
    const float dz_ch = p_chest.z - p_hand.z;
    const float r_xz = std::hypot(dx_ch, dz_ch);
    if (r_xz > 1e-4f) {
        const float offset_side = std::min(r_xz / 1.5f, 0.15f);
        const float sin_a = std::clamp(offset_side / r_xz, 0.0f, 0.999f);
        const float cos_a = std::sqrt(std::max(0.0f, 1.0f - sin_a * sin_a));
        const float sign_y = (hand_idx == 1) ? 1.0f : -1.0f;
        const float ux = dx_ch / r_xz;
        const float uz = dz_ch / r_xz;
        const float sh_dir_x = ux * cos_a + sign_y * uz * sin_a;
        const float sh_dir_z = -sign_y * ux * sin_a + uz * cos_a;
        const float sh_y = (p_chest.y - 0.5f) + 0.5f * ((p_chest.y + 0.3f - p_hand.y) / 0.9f);
        const qmath::Vec3f p_shoulder{p_hand.x + 0.6f * sh_dir_x, sh_y, p_hand.z + 0.6f * sh_dir_z};
        ray_dir = p_hand - p_shoulder;
    } else {
        ray_dir = qmath::rotate(fk.xr_rot[XR_HAND_JOINT_PALM_EXT], {0.0f, 0.0f, -1.0f});
    }
    if (qmath::norm(ray_dir) < 0.05f) {
        ray_dir = qmath::rotate(fk.xr_rot[XR_HAND_JOINT_PALM_EXT], {0.0f, 0.0f, -1.0f});
    }
    ray_dir = qmath::normalized(ray_dir, {0.0f, 0.0f, -1.0f});

    const qmath::Vec3f p_base =
        (fk.xr_pos_m[XR_HAND_JOINT_THUMB_DISTAL_EXT] +
         (fk.xr_pos_m[XR_HAND_JOINT_INDEX_INTERMEDIATE_EXT] + fk.xr_pos_m[XR_HAND_JOINT_INDEX_DISTAL_EXT]) * 0.5f) *
        0.5f;
    const float proj_idx = qmath::dot(index_tip - p_base, ray_dir);
    const float proj_mid = qmath::dot(middle_tip - p_base, ray_dir);
    const float d_push = std::max(std::max(proj_idx, proj_mid), 0.03f) + 0.03f;
    const qmath::Vec3f aim_origin_raw = p_base + ray_dir * d_push;
    const qmath::Vec3f aim_origin =
        cfg_.enable_filtering ? hand_state_[hand_idx].ray_origin_filter.filter(aim_origin_raw, dt) : aim_origin_raw;

    const qmath::Vec3f head_up = qmath::normalized(qmath::mul_vec(head_rot, {0.0f, 1.0f, 0.0f}), {0.0f, 1.0f, 0.0f});
    const qmath::Quatf aim_q = quat_from_forward_up(ray_dir, head_up);

    st.PointerPose = make_posef(aim_q, aim_origin);
    st.AimPoseOpenxr = st.PointerPose;
    st.AimActionReadyOpenxr = gs.ray_valid;
    st.AimActionValueOpenxr = gs.ray_valid ? click_strength : 0.0f;

    // 4 OpenXR pinch poses/values: [index, middle, ring, little].
    // Also populate HandState::Pinches (bits 1..4) and HandState::PinchStrength[1..4],
    // which libpxrinputmanager.so::VirtualHand::GetHandTrackingAimStateDataWithParam
    // maps directly into XrHandTrackingAimStateFB for XR_FB_hand_tracking_aim.
    // Intentionally shares the shoulder-ray orientation aim_q so pinch-click rays stay aligned with aim.
    const qmath::Vec3f tips[4] = {index_tip, middle_tip, ring_tip, pinky_tip};
    st.PinchStrength[0] = 0.0f;
    int16_t pinches_mask = 0;
    hand_state_[hand_idx].finger_pinching[0] = pinching;
    for (int f = 0; f < 4; ++f) {
        const float df_norm = qmath::norm(thumb_tip - tips[f]) / sc;
        const bool fin = std::isfinite(df_norm);
        st.PinchActionReadyOpenxr[f] = fin;
        const float strength =
            !fin ? 0.0f : ((f == 0) ? click_strength : std::clamp((0.045f - df_norm) / 0.030f, 0.0f, 1.0f));
        st.PinchActionValueOpenxr[f] = strength;
        st.PinchStrength[1 + f] = strength;
        st.PinchPoseOpenxr[f] = make_posef(aim_q, (thumb_tip + tips[f]) * 0.5f);

        if (f > 0) {
            const bool f_conf_ok = (hand_state_[hand_idx].last_finger_conf[0] >= 0.25f) &&
                                   (hand_state_[hand_idx].last_finger_conf[1 + f] >= 0.25f);
            bool& fp = hand_state_[hand_idx].finger_pinching[f];
            if (!fp && fin && f_conf_ok && df_norm < 0.020f) {
                fp = true;
            } else if (fp && (!fin || df_norm > 0.032f)) {
                fp = false;
            }
        }
        if (hand_state_[hand_idx].finger_pinching[f]) {
            pinches_mask |= static_cast<int16_t>(1 << (1 + f));
        }
    }
    st.Pinches = pinches_mask;

    // Poke / Grip / GripSurface poses.
    st.PokePoseOpenxr = st.BonePose[XR_HAND_JOINT_INDEX_TIP_EXT].pose;
    st.GripPoseOpenxr = st.BonePose[XR_HAND_JOINT_PALM_EXT].pose;
    st.GripSurfacePoseOpenxr = st.BonePose[XR_HAND_JOINT_PALM_EXT].pose;

    // Simple grip strength from mean curl distance of middle/ring/little tips to palm.
    const qmath::Vec3f& palm_pos = fk.xr_pos_m[XR_HAND_JOINT_PALM_EXT];
    const float d_grip = (qmath::norm(middle_tip - palm_pos) +
                          qmath::norm(ring_tip - palm_pos) +
                          qmath::norm(pinky_tip - palm_pos)) / 3.0f;
    const bool grip_fin = std::isfinite(d_grip);
    st.GripActionReadyOpenxr = grip_fin;
    st.GripAtionValueOpenxr = grip_fin ? std::clamp((0.11f - d_grip) / 0.06f, 0.0f, 1.0f) : 0.0f;
}

#ifndef QUEST_HOST_CPU_ONLY

bool QuestEngine::init(const QuestEngineConfig& cfg, std::string* err) {
    cfg_ = cfg;
    const std::string qbin_path = cfg.model_dir + "/quest_dpe30_cpu.qbin";
    if (!load_cpu_weights(qbin_path, err)) {
        return false;
    }

    if (!rig_.load(cfg.calib_dir_override, cfg.config_head_override, err)) {
        return false;
    }

    const std::string cdir = cfg.cache_dir.empty() ? cfg.model_dir : cfg.cache_dir;

    if (cache_dir_fd_ >= 0) {
        ::close(cache_dir_fd_);
        cache_dir_fd_ = -1;
    }
    if (cfg.cache_dir_fd >= 0) {
        cache_dir_fd_ = ::fcntl(cfg.cache_dir_fd, F_DUPFD_CLOEXEC, 0);
    }

    auto open_trusted_ro_dir = [](const std::string& p) -> int {
        if (p.empty()) return -1;
        const int fd = ::open(p.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (fd < 0) return -1;
        struct stat st {};
        const uid_t me = ::geteuid();
        if (::fstat(fd, &st) != 0 || !S_ISDIR(st.st_mode) || (st.st_uid != 0 && st.st_uid != me)) {
            ::close(fd);
            return -1;
        }
        return fd;
    };

    const int model_ro_fd = (cdir != cfg.model_dir) ? open_trusted_ro_dir(cfg.model_dir) : -1;
    const int legacy_ro_fd =
        (cdir != "/data/misc/pvr/quest_hand_cache") ? open_trusted_ro_dir("/data/misc/pvr/quest_hand_cache") : -1;

    auto has_readable_at = [](int dfd, const std::string& fname) -> bool {
        if (dfd < 0) return false;
        return ::faccessat(dfd, fname.c_str(), R_OK, AT_SYMLINK_NOFOLLOW) == 0;
    };

    auto load_hta = [&](HtaEngine& eng, const char* base_name) -> bool {
        HtaRuntimeConfig hcfg;
        hcfg.lib_path = cfg.hta_lib_path;
        const std::string fname = std::string(base_name) + ".htacache";
        if (cache_dir_fd_ >= 0) {
            hcfg.cache_dir_fd = cache_dir_fd_;
            hcfg.cache_filename = fname;
        } else {
            hcfg.cache_path = cdir + "/" + fname;
        }
        if (has_readable_at(model_ro_fd, fname)) {
            hcfg.fallback_cache_dir_fd = model_ro_fd;
            hcfg.fallback_cache_filename = fname;
        } else if (has_readable_at(legacy_ro_fd, fname)) {
            hcfg.fallback_cache_dir_fd = legacy_ro_fd;
            hcfg.fallback_cache_filename = fname;
        } else if (model_ro_fd >= 0) {
            hcfg.fallback_cache_dir_fd = model_ro_fd;
            hcfg.fallback_cache_filename = fname;
        }
        hcfg.power_level = cfg.hta_power_level;
        hcfg.prealloc_buf_groups = cfg.hta_prealloc_groups;
        hcfg.debug_level = 0;
        const std::string qhta_path = cfg.model_dir + "/" + base_name + ".qhta";
        return eng.load(qhta_path, hcfg, nullptr, err);
    };

    const bool hta_ok = load_hta(det_hta_, "detv62_hta") &&
                        load_hta(enc_hta_, "dpe30_image_encoder") &&
                        load_hta(fus_hta_, "dpe30_fusion");
    if (model_ro_fd >= 0) ::close(model_ro_fd);
    if (legacy_ro_fd >= 0) ::close(legacy_ro_fd);
    if (!hta_ok) {
        shutdown();
        return false;
    }

    auto verify_hta_contract = [&](const HtaEngine& eng,
                                   const char* name,
                                   const std::vector<uint32_t>& exp_in_bytes,
                                   const std::vector<uint32_t>& exp_out_bytes) -> bool {
        if (eng.num_inputs() != exp_in_bytes.size() || eng.num_outputs() != exp_out_bytes.size()) {
            if (err) *err = std::string(name) + " HTA I/O tensor count mismatch";
            return false;
        }
        for (size_t i = 0; i < exp_in_bytes.size(); ++i) {
            uint32_t bytes = 0;
            if (!HtaEngine::checked_tensor_byte_size(eng.input_descs()[i], 0, bytes) ||
                bytes != exp_in_bytes[i]) {
                if (err) *err = std::string(name) + " HTA input[" + std::to_string(i) + "] contract mismatch";
                return false;
            }
        }
        for (size_t i = 0; i < exp_out_bytes.size(); ++i) {
            uint32_t bytes = 0;
            if (!HtaEngine::checked_tensor_byte_size(eng.output_descs()[i], 0, bytes) ||
                bytes != exp_out_bytes[i]) {
                if (err) *err = std::string(name) + " HTA output[" + std::to_string(i) + "] contract mismatch";
                return false;
            }
        }
        return true;
    };

    if (!verify_hta_contract(det_hta_, "detv62_hta", {4u * 61u * 81u * 32u}, {16u, 8u, 8u}) ||
        !verify_hta_contract(enc_hta_, "dpe30_image_encoder", {4u * 96u * 96u}, {4u * 4u * 4u * 60u}) ||
        !verify_hta_contract(fus_hta_, "dpe30_fusion", {2u * 4u * 4u * 120u}, {2u * 4u * 4u * 60u})) {
        shutdown();
        return false;
    }

    det_interval_tracked_.store(std::clamp(cfg_.det_interval_tracked, 1, 6), std::memory_order_relaxed);
    hta_ready_ = true;
    reset_temporal_state(/*reset_scale=*/true);
    return true;
}

void QuestEngine::shutdown() {
    det_hta_.teardown();
    enc_hta_.teardown();
    fus_hta_.teardown();
    if (cache_dir_fd_ >= 0) {
        ::close(cache_dir_fd_);
        cache_dir_fd_ = -1;
    }
    hta_ready_ = false;
}

bool QuestEngine::process_frame(const uint8_t* const imgs[4],
                                const qmath::Mat4d& T_World_B,
                                int64_t qtime_ns,
                                HandState out_states[2],
                                pico_hand_shm::HandDetectToSlamPayload* out_shm,
                                FrameTimingStats* out_timing,
                                std::string* err) {
    if (!cpu_ready_ || !hta_ready_) {
        if (err) *err = "QuestEngine not initialized";
        return false;
    }
    for (int k = 0; k < 16; ++k) {
        if (!std::isfinite(T_World_B.m[k])) {
            if (err) *err = "Non-finite T_World_B pose";
            return false;
        }
    }

    if (reset_requested_.exchange(false, std::memory_order_acq_rel)) {
        const bool do_scale_reset = reset_scale_requested_.exchange(false, std::memory_order_acq_rel);
        reset_temporal_state(do_scale_reset);
    }

    FrameTimingStats timing{};
    const auto t_frame0 = SteadyClock::now();

    // Direct world-to-camera extrinsics in OpenXR world W_XR = R_z(+90) * W_B.
    std::array<qmath::Mat4f, 4> E_cam;
    rig_.compute_world_to_cam_extrinsics(T_World_B, E_cam);
    const qmath::Mat4d T_World_H = rig_.compute_head_pose(T_World_B);
    const qmath::Mat4d T_Wxr_B = rig_.compute_wxr_body_pose(T_World_B);

    const bool hf = high_freq_.load(std::memory_order_relaxed);
    float dt = 1.0f / (hf ? 60.0f : 30.0f);
    if (last_qtime_ns_ > 0) {
        const double raw_dt = static_cast<double>(qtime_ns - last_qtime_ns_) * 1e-9;
        if (raw_dt < 0.0 || raw_dt > 0.25) {
            // Backward timestamp jump or >250 ms tracking pause: break temporal RNN/TCN/filter state.
            reset_temporal_state();
            force_det_next_frame_ = true;
            timing.dt_reset = true;
        } else if (raw_dt == 0.0) {
            dt = 0.0f;
        } else {
            dt = static_cast<float>(raw_dt);
        }
    }
    timing.dt_ms = dt * 1000.0f;
    last_qtime_ns_ = qtime_ns;

    // Decide whether to run DETV62 or use Quest FastHands reprojection bboxes.
    struct ViewCandidate {
        int   cam = -1;
        float cx = 0.0f;
        float cy = 0.0f;
        float r = 0.0f;
        float score = 0.0f;
    };
    std::vector<ViewCandidate> reproj_cands[2];
    std::vector<ViewCandidate> det_cands[2];
    std::vector<ViewCandidate> active_cands[2];

    // Always reproject stably tracked hand(s) for smooth, rock-steady crops.
    // Keep DET candidates separate so a tracked hand keeps its smooth reprojected crop whenever
    // at least one projected crop succeeds, yet falls back immediately to DET if all projected
    // crops fail (and forces DET on the next frame if this was a reprojection-only frame).
    const int crop_mode = crop_mode_.load(std::memory_order_relaxed);
    const bool hand_reproj_ready[2] = {
        (crop_mode != 1) && hand_state_[0].tracked && hand_state_[0].has_last_joints,
        (crop_mode != 1) && hand_state_[1].tracked && hand_state_[1].has_last_joints,
    };
    const bool any_reproj_ready = hand_reproj_ready[0] || hand_reproj_ready[1];
    int det_interval = std::max(det_interval_tracked_.load(std::memory_order_relaxed), 1);
    if (dt > 0.025f && det_interval > 2) {
        // 30 Hz bright-frame cadence (controller multimodal / interleaved SLAM): keep DET responsive (~15 Hz).
        det_interval = 2;
    }

    for (int h = 0; h < 2; ++h) {
        if (!hand_reproj_ready[h]) continue;
        // Constant-velocity crop prediction & speed-adaptive margin:
        // Zero shift & 1.35x margin when static; tracks fast whips up to 12 cm/frame without clipping.
        qmath::Vec3f pred_shift{0.0f, 0.0f, 0.0f};
        float speed_mps = 0.0f;
        if (hand_state_[h].has_wrist_vel) {
            speed_mps = qmath::norm(hand_state_[h].wrist_vel_world);
            if (std::isfinite(speed_mps) && speed_mps > 0.05f) {
                const float dt_pred = std::clamp(dt, 0.0f, 0.050f) * 0.70f;
                pred_shift = hand_state_[h].wrist_vel_world * dt_pred;
                const float sh_n = qmath::norm(pred_shift);
                if (sh_n > 0.12f) {
                    pred_shift = pred_shift * (0.12f / sh_n);
                }
            } else {
                speed_mps = 0.0f;
            }
        }
        const float pad_scale = 1.35f + std::min(speed_mps * 0.22f, 0.35f);

        for (int c = 0; c < 4; ++c) {
            const auto& cam = rig_.cams[c];
            const float half_w = 0.5f * static_cast<float>(cam.width);
            const float half_h = 0.5f * static_cast<float>(cam.height);
            if (crop_mode == 2) {
                // 3D palm-centered sphere crop (R = 0.135m * scale): 100% decoupled from finger flexion!
                const qmath::Vec3f pc = qmath::transform_point(
                    E_cam[c], hand_state_[h].last_xr_pos_m[XR_HAND_JOINT_PALM_EXT] + pred_shift);
                if (pc.z <= 0.08f) continue;
                double cu = 0.0, cv = 0.0;
                if (!cam.project_cam(qmath::Vec3d(pc), cu, cv) ||
                    cu < 0.0 || cu >= cam.width || cv < 0.0 || cv >= cam.height) {
                    continue;
                }
                const float r3d = 0.135f * hand_state_[h].skel_scale;
                const qmath::Vec3d p_c(pc);
                const qmath::Vec3d p_u = qmath::normalized(p_c, {0.0, 0.0, 1.0});
                qmath::Vec3d ax1 = qmath::cross(p_u, {0.0, 1.0, 0.0});
                if (qmath::norm(ax1) < 1e-4) ax1 = qmath::cross(p_u, {1.0, 0.0, 0.0});
                ax1 = qmath::normalized(ax1, {1.0, 0.0, 0.0});
                const qmath::Vec3d ax2 = qmath::normalized(qmath::cross(p_u, ax1), {0.0, 1.0, 0.0});
                float r_px = 0.0f;
                int ok_pts = 0;
                const qmath::Vec3d dirs[4] = {ax1, -ax1, ax2, -ax2};
                for (int k = 0; k < 4; ++k) {
                    const qmath::Vec3d q3 = p_c + dirs[k] * static_cast<double>(r3d);
                    if (q3.z <= 0.05) continue;
                    double qu = 0.0, qv = 0.0;
                    if (cam.project_cam(q3, qu, qv)) {
                        const float d = std::hypot(static_cast<float>(qu - cu), static_cast<float>(qv - cv));
                        if (d > r_px) r_px = d;
                        ++ok_pts;
                    }
                }
                if (ok_pts >= 2 && r_px >= 16.0f) {
                    const float cx = static_cast<float>(cu);
                    const float cy = static_cast<float>(cv);
                    const float r = std::clamp(r_px, 24.0f, 240.0f);
                    const float dx = (cx - half_w) / std::max(half_w, 1.0f);
                    const float dy = (cy - half_h) / std::max(half_h, 1.0f);
                    float sc = std::clamp(0.95f - 0.25f * std::sqrt(dx * dx + dy * dy), 0.5f, 0.99f);
                    if (c == hand_state_[h].prev_cams[0] || c == hand_state_[h].prev_cams[1]) {
                        sc += 0.12f;
                    }
                    reproj_cands[h].push_back({c, cx, cy, r, sc});
                }
                continue;
            }
            float u_min = 1e9f, v_min = 1e9f, u_max = -1e9f, v_max = -1e9f;
            int visible = 0;
            for (int j = 0; j < 26; ++j) {
                const qmath::Vec3f pc = qmath::transform_point(E_cam[c], hand_state_[h].last_xr_pos_m[j] + pred_shift);
                if (pc.z <= 0.05f) continue;
                double u = 0.0, v = 0.0;
                if (cam.project_cam(qmath::Vec3d(pc), u, v) &&
                    u >= 0.0 && u < cam.width && v >= 0.0 && v < cam.height) {
                    u_min = std::min(u_min, static_cast<float>(u));
                    v_min = std::min(v_min, static_cast<float>(v));
                    u_max = std::max(u_max, static_cast<float>(u));
                    v_max = std::max(v_max, static_cast<float>(v));
                    ++visible;
                }
            }
            if (visible >= 10) {
                const float cx = 0.5f * (u_min + u_max);
                const float cy = 0.5f * (v_min + v_max);
                const float r = std::clamp(0.5f * std::max(u_max - u_min, v_max - v_min) * pad_scale, 24.0f, 240.0f);
                const float dx = (cx - half_w) / std::max(half_w, 1.0f);
                const float dy = (cy - half_h) / std::max(half_h, 1.0f);
                float sc = std::clamp(0.95f - 0.25f * std::sqrt(dx * dx + dy * dy), 0.5f, 0.99f);
                // Camera-selection hysteresis: favor previously active cameras to stop view ping-pong.
                if (c == hand_state_[h].prev_cams[0] || c == hand_state_[h].prev_cams[1]) {
                    sc += 0.12f;
                }
                reproj_cands[h].push_back({c, cx, cy, r, sc});
            }
        }
    }

    const bool need_det_for_h0 = reproj_cands[0].empty();
    const bool need_det_for_h1 = reproj_cands[1].empty();
    const bool need_det =
        force_det_next_frame_ ||
        !any_reproj_ready ||
        ((need_det_for_h0 || need_det_for_h1) && ((frame_counter_ % static_cast<uint64_t>(det_interval)) == 0)) ||
        (hand_reproj_ready[0] && need_det_for_h0) ||
        (hand_reproj_ready[1] && need_det_for_h1);

    uint32_t det_flip180_mask = 0u;
    if (cfg_.align_upright_crop) {
        for (int c = 0; c < 4; ++c) {
            if (rig_.head_down_in_cam[c].y < -0.3) {
                det_flip180_mask |= (1u << c);
            }
        }
    }

    DetResult det_res{};
    if (need_det) {
        force_det_next_frame_ = false;
        timing.ran_det = true;

        const auto td0 = SteadyClock::now();
        det_preprocess(imgs, det_input_nhwc_.data(), det_flip180_mask);
        const auto td1 = SteadyClock::now();
        timing.det_pre_ms = ms_between(td0, td1);

        std::vector<const uint8_t*> det_in_ptrs = {det_input_nhwc_.data()};
        std::vector<uint32_t> det_in_sz = {static_cast<uint32_t>(det_input_nhwc_.size())};
        if (!det_hta_.execute(det_in_ptrs, det_in_sz, det_hta_outs_, 0, err)) {
            return false;
        }
        const auto td2 = SteadyClock::now();
        timing.det_hta_ms = ms_between(td1, td2);

        det_decode(det_hta_outs_[0].data(), det_hta_outs_[1].data(), det_hta_outs_[2].data(),
                   640, 480, det_res, det_flip180_mask);

        for (int h = 0; h < 2; ++h) {
            for (int c = 0; c < 4; ++c) {
                float sc = det_res.score[c][h];
                const float r = det_res.radius[c][h];
                if (sc >= cfg_.det_thresh && r >= 8.0f && r <= 320.0f) {
                    if (c == hand_state_[h].prev_cams[0] || c == hand_state_[h].prev_cams[1]) {
                        sc += 0.08f;
                    }
                    det_cands[h].push_back({c, det_res.center[c][h][0], det_res.center[c][h][1], r, sc});
                }
            }
        }
    }

    // Sort candidates descending by score and select up to 2 usable views per hand.
    const auto tc0 = SteadyClock::now();
    uint8_t crops_4_96_96[4 * 96 * 96];
    std::memset(crops_4_96_96, 0, sizeof(crops_4_96_96));
    float fx_arr[4] = {200.0f, 200.0f, 200.0f, 200.0f};
    qmath::Mat4f E_eff[4] = {
        qmath::Mat4f::identity(), qmath::Mat4f::identity(),
        qmath::Mat4f::identity(), qmath::Mat4f::identity()
    };
    float valid_mv[2] = {0.0f, 0.0f};
    bool hand_has_crop[2] = {false, false};

    auto try_extract_crops = [&](int h, std::vector<ViewCandidate>& list, int chosen_cams[2]) -> int {
        std::sort(list.begin(), list.end(),
                  [](const ViewCandidate& a, const ViewCandidate& b) { return a.score > b.score; });
        int kept = 0;
        for (const auto& vc : list) {
            if (kept >= 2) break;
            VirtualCropResult cr = rig_.crop_virtual_pinhole_96(
                vc.cam, imgs[vc.cam], vc.cx, vc.cy, vc.r, E_cam[vc.cam], h == 1, cfg_.align_upright_crop);
            if (!cr.valid) continue;

            const int slot = h * 2 + kept;
            std::memcpy(crops_4_96_96 + slot * 96 * 96, cr.pixels, 96 * 96);
            fx_arr[slot] = cr.fx;
            E_eff[slot] = cr.E_eff;
            chosen_cams[kept] = vc.cam;
            ++kept;
        }
        return kept;
    };

    for (int h = 0; h < 2; ++h) {
        int chosen_cams[2] = {-1, -1};
        int kept = 0;
        // If hand is in brief low-ex grace and DET ran, prefer DET to re-center slipped fast-motion crop.
        const bool prefer_det_recenter = (hand_state_[h].ex_grace_frames > 0) && !det_cands[h].empty();
        if (prefer_det_recenter) {
            kept = try_extract_crops(h, det_cands[h], chosen_cams);
            if (kept > 0) {
                active_cands[h] = det_cands[h];
            }
        }
        if (kept == 0 && !reproj_cands[h].empty()) {
            kept = try_extract_crops(h, reproj_cands[h], chosen_cams);
            if (kept > 0) {
                active_cands[h] = reproj_cands[h];
            }
        }
        if (kept == 0 && !det_cands[h].empty()) {
            kept = try_extract_crops(h, det_cands[h], chosen_cams);
            if (kept > 0) {
                active_cands[h] = det_cands[h];
            }
        }
        if (kept == 0 && hand_reproj_ready[h] && !timing.ran_det) {
            force_det_next_frame_ = true;
        }
        hand_state_[h].prev_cams[0] = chosen_cams[0];
        hand_state_[h].prev_cams[1] = chosen_cams[1];

        if (kept >= 1) {
            hand_has_crop[h] = true;
            if (kept == 2) {
                valid_mv[h] = 1.0f;
            } else {
                // Duplicate primary view into slot 1; valid_mv[h] == 0 selects single-view branch.
                std::memcpy(crops_4_96_96 + (h * 2 + 1) * 96 * 96,
                            crops_4_96_96 + (h * 2 + 0) * 96 * 96, 96 * 96);
                fx_arr[h * 2 + 1] = fx_arr[h * 2 + 0];
                E_eff[h * 2 + 1] = E_eff[h * 2 + 0];
                valid_mv[h] = 0.0f;
            }
        }
    }
    const auto tc1 = SteadyClock::now();
    timing.crop_ms = ms_between(tc0, tc1);

    // Optional one-shot dump of the 4x 96x96 crops as a 384x96 PGM for visual inspection.
    // Uses retained validated cache_dir_fd_ (no pathname re-resolution) + O_EXCL temp + renameat.
    if (dump_crop_req_.exchange(false, std::memory_order_acq_rel)) {
#ifndef _WIN32
        const int dfd = cache_dir_fd_;
        if (dfd >= 0) {
            struct stat dst {};
            if (::fstat(dfd, &dst) == 0 && S_ISDIR(dst.st_mode) && dst.st_uid == ::geteuid()) {
                static std::atomic<uint64_t> dump_seq{0};
                const std::string tmp = ".crops_4x96.pgm.tmp." + std::to_string(static_cast<long>(::getpid())) +
                                        "." + std::to_string(dump_seq.fetch_add(1, std::memory_order_relaxed));
                const int fd = ::openat(dfd, tmp.c_str(),
                                        O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644);
                if (fd >= 0) {
                    std::string pgm;
                    pgm.reserve(32 + 384 * 96);
                    pgm += "P5\n384 96\n255\n";
                    for (int r = 0; r < 96; ++r) {
                        for (int slot = 0; slot < 4; ++slot) {
                            pgm.append(reinterpret_cast<const char*>(crops_4_96_96 + slot * 96 * 96 + r * 96), 96);
                        }
                    }
                    size_t off = 0;
                    bool ok = true;
                    while (off < pgm.size()) {
                        const ssize_t n = ::write(fd, pgm.data() + off, pgm.size() - off);
                        if (n < 0) {
                            if (errno == EINTR) continue;
                            ok = false;
                            break;
                        }
                        off += static_cast<size_t>(n);
                    }
                    const bool closed_ok = (::close(fd) == 0);
                    if (!ok || !closed_ok || ::renameat(dfd, tmp.c_str(), dfd, "crops_4x96.pgm") != 0) {
                        (void)::unlinkat(dfd, tmp.c_str(), 0);
                    }
                }
            }
        }
#endif
    }

    // Run DPEV30MG only if at least one hand has a valid crop.
    DpeCpuOutputs dpe_out{};
    if (hand_has_crop[0] || hand_has_crop[1]) {
        // 1. HTA Image Encoder: [4, 96, 96, 1] u8 -> [4, 4, 4, 60] u8
        const auto te0 = SteadyClock::now();
        std::vector<const uint8_t*> enc_in_ptrs = {crops_4_96_96};
        std::vector<uint32_t> enc_in_sz = {sizeof(crops_4_96_96)};
        if (!enc_hta_.execute(enc_in_ptrs, enc_in_sz, enc_hta_outs_, 0, err)) {
            return false;
        }
        const auto te1 = SteadyClock::now();
        timing.enc_hta_ms = ms_between(te0, te1);

        // Dequantize & transpose NHWC (4, 4, 4, 60) -> NCHW (4, 60, 4, 4) float32.
        // P1-6: Fallback when has_outer_quant == 0 includes + qmin via zp = -qmin / sc.
        const auto& enc_od = enc_hta_.output_descs()[0];
        const float enc_sc = enc_od.has_outer_quant ? enc_od.scale : ((enc_od.qmax - enc_od.qmin) / 255.0f);
        const float enc_zp = enc_od.has_outer_quant
                                 ? static_cast<float>(enc_od.zero_point)
                                 : (enc_sc > 1e-12f ? (-enc_od.qmin / enc_sc) : 0.0f);
        const uint8_t* enc_raw = enc_hta_outs_[0].data();
        float per_view_nchw[4 * 60 * 16];
        for (int n = 0; n < 4; ++n) {
            const uint8_t* src_n = enc_raw + n * 16 * 60;
            float* dst_n = per_view_nchw + n * 60 * 16;
            for (int p = 0; p < 16; ++p) {
                const uint8_t* sp = src_n + p * 60;
                for (int c = 0; c < 60; ++c) {
                    dst_n[c * 16 + p] = (static_cast<float>(sp[c]) - enc_zp) * enc_sc;
                }
            }
        }

        // 2. Spatial FTL pre-fusion
        const auto tfx0 = SteadyClock::now();
        qmath::Mat4f T_cam_img[4], T_canon_img[4], T_cam0_canon[2];
        compute_view_xfs(fx_arr, E_eff, T_cam_img, T_canon_img, T_cam0_canon);

        float sv_feats[2 * 60 * 16];
        dpe_cpu_pre_fusion(per_view_nchw, T_cam_img, T_canon_img, sv_feats, dpe_out.mv_canon);

        // Quantize & transpose NCHW (2, 120, 4, 4) -> NHWC (2, 4, 4, 120) uint8 for fusion HTA.
        // P1-6: Fallback when has_outer_quant == 0 includes + qmin via zp = -qmin / sc.
        const auto& fus_id = fus_hta_.input_descs()[0];
        const float fus_in_sc = fus_id.has_outer_quant ? fus_id.scale : ((fus_id.qmax - fus_id.qmin) / 255.0f);
        const float fus_in_inv_sc = fus_in_sc > 1e-12f ? (1.0f / fus_in_sc) : 1.0f;
        const float fus_in_zp = fus_id.has_outer_quant
                                    ? static_cast<float>(fus_id.zero_point)
                                    : (-fus_id.qmin * fus_in_inv_sc);
        uint8_t fus_in_nhwc[2 * 16 * 120];
        for (int h = 0; h < 2; ++h) {
            const float* src_h = dpe_out.mv_canon + h * 120 * 16;
            uint8_t* dst_h = fus_in_nhwc + h * 16 * 120;
            for (int p = 0; p < 16; ++p) {
                uint8_t* dp = dst_h + p * 120;
                for (int c = 0; c < 120; ++c) {
                    const float fv = src_h[c * 16 + p] * fus_in_inv_sc + fus_in_zp;
                    if (!std::isfinite(fv)) {
                        if (err) *err = "Non-finite pre-fusion feature before quantization";
                        return false;
                    }
                    const float clamped = std::clamp(fv, 0.0f, 255.0f);
                    dp[c] = static_cast<uint8_t>(std::nearbyintf(clamped));
                }
            }
        }
        const auto tf0 = SteadyClock::now();

        // 3. HTA Fusion: [2, 4, 4, 120] u8 -> [2, 4, 4, 60] u8
        std::vector<const uint8_t*> fus_in_ptrs = {fus_in_nhwc};
        std::vector<uint32_t> fus_in_sz = {sizeof(fus_in_nhwc)};
        if (!fus_hta_.execute(fus_in_ptrs, fus_in_sz, fus_hta_outs_, 0, err)) {
            return false;
        }
        const auto tf1 = SteadyClock::now();
        timing.fus_hta_ms = ms_between(tf0, tf1);

        // Dequantize & transpose NHWC (2, 4, 4, 60) -> NCHW (2, 60, 4, 4) float32.
        // P1-6: Fallback when has_outer_quant == 0 includes + qmin via zp = -qmin / sc.
        const auto& fus_od = fus_hta_.output_descs()[0];
        const float fus_out_sc =
            fus_od.has_outer_quant ? fus_od.scale : ((fus_od.qmax - fus_od.qmin) / 255.0f);
        const float fus_out_zp = fus_od.has_outer_quant
                                     ? static_cast<float>(fus_od.zero_point)
                                     : (fus_out_sc > 1e-12f ? (-fus_od.qmin / fus_out_sc) : 0.0f);
        const uint8_t* fus_raw = fus_hta_outs_[0].data();
        float fused_nchw[2 * 60 * 16];
        for (int h = 0; h < 2; ++h) {
            const uint8_t* src_h = fus_raw + h * 16 * 60;
            float* dst_h = fused_nchw + h * 60 * 16;
            for (int p = 0; p < 16; ++p) {
                const uint8_t* sp = src_h + p * 60;
                for (int c = 0; c < 60; ++c) {
                    dst_h[c * 16 + p] = (static_cast<float>(sp[c]) - fus_out_zp) * fus_out_sc;
                }
            }
        }

        // 4. Temporal memory transforms & CPU FX tail
        qmath::Mat4f E_cam0[2] = {E_eff[0], E_eff[2]};
        qmath::Mat4f T_cur_prev[2];
        float cur_scales[2] = {hand_state_[0].skel_scale, hand_state_[1].skel_scale};

        const bool no_rnn = disable_rnn_.load(std::memory_order_relaxed);
        for (int h = 0; h < 2; ++h) {
            if (!no_rnn && hand_has_crop[h] && hand_state_[h].has_mem) {
                T_cur_prev[h] = qmath::mul(E_cam0[h], qmath::inv_ortho(hand_state_[h].prev_E0));
            } else {
                T_cur_prev[h] = qmath::Mat4f::identity();
                std::memset(rnn_mem_ + h * 18 * 16, 0, 18 * 16 * sizeof(float));
            }
        }

        // Per-hand lifetime-calibrated scale predictor schedule:
        //   - Initial calibration (<15 stereo samples): every frame
        //   - Fine refinement (15..59 samples): every 5 frames
        //   - Converged user hand (>=60 samples): 1 Hz (every 30 frames)
        // Persists across brief tracking drops so fast whipping/re-entry never re-triggers warm-up drift.
        bool do_scale_h[2] = {false, false};
        for (int h = 0; h < 2; ++h) {
            const int ss = hand_state_[h].scale_samples;
            const bool sched_ok = (ss < 15) ||
                                  (ss < 60 && (frame_counter_ % 5 == 0)) ||
                                  (frame_counter_ % 30 == 0);
            do_scale_h[h] = cfg_.enable_scale_update &&
                            hand_has_crop[h] &&
                            (valid_mv[h] > 0.5f) &&
                            sched_ok;
        }
        const bool do_scale_any = do_scale_h[0] || do_scale_h[1];

        const bool run_mg30 = cfg_.enable_mg30_pinch && mg30_weights_.loaded;
        dpe_cpu_post_fusion(sv_feats, fused_nchw, valid_mv, T_cam0_canon, T_cur_prev,
                            rnn_mem_, cur_scales, E_cam0, do_scale_any, dpe_out,
                            /*strict_mv_scale_gate=*/true, do_scale_h, run_mg30);

        const auto tfx1 = SteadyClock::now();
        timing.cpu_fx_ms = ms_between(tfx0, tf0) + ms_between(tf1, tfx1);

        auto hand_outputs_finite = [&](int h) -> bool {
            if (!std::isfinite(dpe_out.hand_existence[h]) ||
                !std::isfinite(dpe_out.local_confidence[h]) ||
                !std::isfinite(dpe_out.palm_confidence[h])) {
                return false;
            }
            for (int f = 0; f < 5; ++f) {
                if (!std::isfinite(dpe_out.finger_confidence[h][f])) return false;
            }
            for (int k = 0; k < 21; ++k) {
                if (!std::isfinite(dpe_out.unc_sigma[h][k])) return false;
            }
            for (int k = 0; k < 16; ++k) {
                if (!std::isfinite(dpe_out.wrist_T_world[h].m[k])) return false;
            }
            for (int u = 0; u < 20; ++u) {
                if (!std::isfinite(dpe_out.joint_angles[h][u])) return false;
            }
            const float* mem = dpe_out.rnn_mem_out + h * 18 * 16;
            for (int i = 0; i < 18 * 16; ++i) {
                if (!std::isfinite(mem[i])) return false;
            }
            return true;
        };

        auto clear_mg_probs = [&](int h) {
            hand_state_[h].last_mg_probs[0] = 1.0f;
            for (int c = 1; c < qmg30::kNumClasses; ++c) hand_state_[h].last_mg_probs[c] = 0.0f;
        };

        // Update temporal memory, MGV30MG streaming TCN, & scale EMA per hand
        // (admit only when outputs are finite AND Quest unc_sigma confidence passes).
        const auto tmg0 = SteadyClock::now();
        for (int h = 0; h < 2; ++h) {
            const float exist_thresh =
                hand_state_[h].tracked ? cfg_.exist_exit_thresh : cfg_.exist_enter_thresh;
            const bool finite_ok = hand_outputs_finite(h);
            const bool conf_ok = finite_ok &&
                                 (hand_state_[h].tracked
                                      ? (dpe_out.local_confidence[h] >= 0.05f || dpe_out.palm_confidence[h] >= 0.10f)
                                      : (dpe_out.local_confidence[h] >= 0.15f));
            const bool normal_exist_ok = (dpe_out.hand_existence[h] >= exist_thresh);
            // High-confidence brief-dip grace (up to 2 frames) for fast whipping/motion blur
            // where DPE pose uncertainty stays ultra-confident (lc>=0.85, pc>=0.50) while crop ex dips.
            const bool grace_ok = !normal_exist_ok &&
                                  hand_state_[h].tracked &&
                                  (hand_state_[h].tracked_frames >= 5) &&
                                  (hand_state_[h].ex_grace_frames < 2) &&
                                  (dpe_out.hand_existence[h] >= 0.06f) &&
                                  (dpe_out.local_confidence[h] >= 0.85f) &&
                                  (dpe_out.palm_confidence[h] >= 0.50f);
            const bool is_valid = hand_has_crop[h] &&
                                  finite_ok &&
                                  (normal_exist_ok || grace_ok) &&
                                  conf_ok;
            if (is_valid) {
                if (normal_exist_ok) {
                    hand_state_[h].ex_grace_frames = 0;
                } else {
                    hand_state_[h].ex_grace_frames++;
                    force_det_next_frame_ = true;
                }
                std::memcpy(rnn_mem_ + h * 18 * 16, dpe_out.rnn_mem_out + h * 18 * 16, 18 * 16 * sizeof(float));
                hand_state_[h].prev_E0 = E_cam0[h];
                hand_state_[h].has_mem = true;
                hand_state_[h].tracked = true;
                hand_state_[h].missed_frames = 0;
                hand_state_[h].tracked_frames++;
                hand_state_[h].last_local_conf = dpe_out.local_confidence[h];
                hand_state_[h].last_palm_conf = dpe_out.palm_confidence[h];
                std::memcpy(hand_state_[h].last_finger_conf, dpe_out.finger_confidence[h], 5 * sizeof(float));
                timing.tracked_hands++;

                // Step streaming MGV30MG causal 1D TCN (Thumb 0..3 + Index 4..7 angles + c16_mg_proj 128-dim).
                // On non-finite MG features or step failure, keep skeleton alive but clear neural event probs.
                if (run_mg30) {
                    const bool stepped = qmg30::step(mg30_weights_,
                                                     hand_state_[h].mg_state,
                                                     dpe_out.joint_angles[h],
                                                     dpe_out.mg_img_features[h],
                                                     nullptr,
                                                     hand_state_[h].last_mg_probs);
                    if (stepped) {
                        hand_state_[h].mg_dirty = true;
                        timing.mg30_steps++;
                        const bool mg_warm = (hand_state_[h].mg_state.frames_seen >= 4);
                        update_microgesture_state(hand_state_[h].mg_det,
                                                  mg_warm,
                                                  hand_state_[h].last_mg_probs,
                                                  hand_state_[h].last_local_conf,
                                                  monotonic_now_ms());
                    } else {
                        clear_mg_probs(h);
                        hand_state_[h].mg_det.reset_transient();
                    }
                } else {
                    clear_mg_probs(h);
                    hand_state_[h].mg_det.reset_transient();
                }

                // Scale estimation strictly gated on sharp, slow, high-confidence stereo frames.
                // Uses current-frame raw wrist speed when available; detects sustained >12% scale
                // residual (e.g. headset handed to another user) to trigger smooth re-convergence.
                float cur_speed_mps = 0.0f;
                bool has_speed = false;
                if (hand_state_[h].has_last_joints && dt > 0.004f && dt < 0.15f) {
                    const qmath::Vec3f raw_w = dpe_out.wrist_T_world[h].trans();
                    const float sp = qmath::norm(raw_w - hand_state_[h].last_wrist_world) / dt;
                    if (std::isfinite(sp)) {
                        cur_speed_mps = sp;
                        has_speed = true;
                    }
                }
                const bool slow_enough = (hand_state_[h].scale_samples < 5)
                                             ? (!has_speed || cur_speed_mps < 0.50f)
                                             : (has_speed && cur_speed_mps < 0.35f);
                if (do_scale_h[h] &&
                    valid_mv[h] > 0.5f &&
                    hand_state_[h].tracked_frames >= 3 &&
                    slow_enough &&
                    dpe_out.hand_existence[h] > 0.80f &&
                    dpe_out.palm_confidence[h] >= 0.75f &&
                    dpe_out.local_confidence[h] >= 0.80f &&
                    std::isfinite(dpe_out.pred_skel_scale[h])) {
                    const float target = std::clamp(dpe_out.pred_skel_scale[h], 0.75f, 1.30f);
                    if (hand_state_[h].scale_samples >= 15 &&
                        std::fabs(target - hand_state_[h].skel_scale) > 0.12f) {
                        if (++hand_state_[h].scale_mismatch_frames >= 10) {
                            hand_state_[h].scale_samples = 5;
                            hand_state_[h].scale_mismatch_frames = 0;
                        }
                    } else {
                        hand_state_[h].scale_mismatch_frames = 0;
                    }
                    const int ss = hand_state_[h].scale_samples;
                    const float alpha = (ss < 15) ? 0.08f : ((ss < 60) ? 0.02f : 0.005f);
                    const float max_step = (ss < 15) ? 0.008f : 0.003f;
                    const float raw_delta = (target - hand_state_[h].skel_scale) * alpha;
                    const float clamped_delta = std::clamp(raw_delta, -max_step, max_step);
                    hand_state_[h].skel_scale =
                        std::clamp(hand_state_[h].skel_scale + clamped_delta, 0.75f, 1.30f);
                    if (hand_state_[h].scale_samples < 1000000) {
                        hand_state_[h].scale_samples++;
                    }
                }
            } else {
                if (hand_state_[h].tracked) {
                    force_det_next_frame_ = true;
                }
                hand_state_[h].tracked = false;
                hand_state_[h].ex_grace_frames = 0;
                hand_state_[h].has_mem = false;
                hand_state_[h].has_last_joints = false;
                hand_state_[h].tracked_frames = 0;
                hand_state_[h].missed_frames++;
                hand_state_[h].pinch_sm = PinchMachineState{};
                for (int f = 0; f < 4; ++f) hand_state_[h].finger_pinching[f] = false;
                hand_state_[h].mg_det.reset_transient();
                hand_state_[h].reset_filters();
                if (hand_state_[h].mg_dirty) {
                    hand_state_[h].mg_state.reset(mg30_weights_);
                    hand_state_[h].mg_dirty = false;
                }
                clear_mg_probs(h);
                std::memset(rnn_mem_ + h * 18 * 16, 0, 18 * 16 * sizeof(float));
            }
        }
        const auto tmg1 = SteadyClock::now();
        timing.mg30_ms = ms_between(tmg0, tmg1);
    } else {
        for (int h = 0; h < 2; ++h) {
            hand_state_[h].tracked = false;
            hand_state_[h].has_mem = false;
            hand_state_[h].has_last_joints = false;
            hand_state_[h].tracked_frames = 0;
            hand_state_[h].missed_frames++;
            hand_state_[h].pinch_sm = PinchMachineState{};
            hand_state_[h].reset_filters();
            if (hand_state_[h].mg_dirty) {
                hand_state_[h].mg_state.reset(mg30_weights_);
                hand_state_[h].mg_dirty = false;
            }
            hand_state_[h].last_mg_probs[0] = 1.0f;
            for (int c = 1; c < qmg30::kNumClasses; ++c) hand_state_[h].last_mg_probs[c] = 0.0f;
        }
        std::memset(rnn_mem_, 0, sizeof(rnn_mem_));
    }

    // 5. Filtering + 22-DoF FK -> OpenXR 26-joint HandState + optional Tianti SHM payload.
    const auto tfk0 = SteadyClock::now();
    const int64_t out_ts_ns = qtimer_now_ns();

    if (out_shm) {
        std::memset(out_shm, 0, sizeof(pico_hand_shm::HandDetectToSlamPayload));
        // P2-3: Gate HandDetectToSlam 2D bbox publication strictly on hand_state_[h].tracked
        // (hand_existence >= exist_thresh) so DET false positives never corrupt HandExposurePredict AE.
        for (int h = 0; h < 2; ++h) {
            if (!hand_state_[h].tracked) continue;
            for (const auto& vc : active_cands[h]) {
                if (vc.cam < 0 || vc.cam >= 4 || vc.score < 0.25f) continue;
                int16_t* bb = out_shm->bboxes[vc.cam][h];
                bb[0] = static_cast<int16_t>(std::clamp(std::lrintf(vc.cx - vc.r), 0L, 639L));
                bb[1] = static_cast<int16_t>(std::clamp(std::lrintf(vc.cy - vc.r), 0L, 479L));
                bb[2] = static_cast<int16_t>(std::clamp(std::lrintf(vc.cx + vc.r), 0L, 639L));
                bb[3] = static_cast<int16_t>(std::clamp(std::lrintf(vc.cy + vc.r), 0L, 479L));
                bb[4] = static_cast<int16_t>(std::clamp(std::lrintf(vc.score * 100.0f), 0L, 100L));
            }
        }
    }

    static constexpr int kXr21Map[21] = {
        XR_HAND_JOINT_WRIST_EXT,
        XR_HAND_JOINT_THUMB_METACARPAL_EXT, XR_HAND_JOINT_THUMB_PROXIMAL_EXT,
        XR_HAND_JOINT_THUMB_DISTAL_EXT, XR_HAND_JOINT_THUMB_TIP_EXT,
        XR_HAND_JOINT_INDEX_PROXIMAL_EXT, XR_HAND_JOINT_INDEX_INTERMEDIATE_EXT,
        XR_HAND_JOINT_INDEX_DISTAL_EXT, XR_HAND_JOINT_INDEX_TIP_EXT,
        XR_HAND_JOINT_MIDDLE_PROXIMAL_EXT, XR_HAND_JOINT_MIDDLE_INTERMEDIATE_EXT,
        XR_HAND_JOINT_MIDDLE_DISTAL_EXT, XR_HAND_JOINT_MIDDLE_TIP_EXT,
        XR_HAND_JOINT_RING_PROXIMAL_EXT, XR_HAND_JOINT_RING_INTERMEDIATE_EXT,
        XR_HAND_JOINT_RING_DISTAL_EXT, XR_HAND_JOINT_RING_TIP_EXT,
        XR_HAND_JOINT_LITTLE_PROXIMAL_EXT, XR_HAND_JOINT_LITTLE_INTERMEDIATE_EXT,
        XR_HAND_JOINT_LITTLE_DISTAL_EXT, XR_HAND_JOINT_LITTLE_TIP_EXT,
    };

    for (int h = 0; h < 2; ++h) {
        FkOutput fk{};
        if (hand_state_[h].tracked) {
            qmath::Mat4f W_filt = dpe_out.wrist_T_world[h];
            float ja_filt[20];
            if (cfg_.enable_filtering) {
                // Quest unc_sigma anti-jitter damping under partial occlusion / FOV-edge uncertainty
                const float wrist_conf_scale =
                    std::clamp(0.35f + 0.65f * dpe_out.palm_confidence[h], 0.35f, 1.0f);
                const qmath::Vec3f wp =
                    hand_state_[h].wrist_pos_filter.filter(W_filt.trans(), dt, wrist_conf_scale);
                const qmath::Quatf wq =
                    hand_state_[h].wrist_rot_filter.filter(qmath::mat3_to_quat(W_filt.rot()), dt, wrist_conf_scale);
                W_filt = qmath::Mat4f::from_rt(qmath::quat_to_mat3(wq), wp);
                for (int u = 0; u < 20; ++u) {
                    const float finger_conf_scale =
                        std::clamp(0.35f + 0.65f * dpe_out.finger_confidence[h][u / 4], 0.35f, 1.0f);
                    ja_filt[u] = hand_state_[h].angle_filters[u].filter(
                        dpe_out.joint_angles[h][u], dt, finger_conf_scale);
                }
            } else {
                std::memcpy(ja_filt, dpe_out.joint_angles[h], sizeof(ja_filt));
            }

            compute_fk(h, W_filt, ja_filt, hand_state_[h].skel_scale, true, fk);
            // Update smoothed world wrist velocity for fast-motion crop prediction.
            const qmath::Vec3f cur_w = W_filt.trans();
            if (hand_state_[h].has_last_joints && dt > 0.004f && dt < 0.15f) {
                qmath::Vec3f v_inst = (cur_w - hand_state_[h].last_wrist_world) * (1.0f / dt);
                const float vn = qmath::norm(v_inst);
                if (std::isfinite(vn)) {
                    if (vn > 4.0f) v_inst = v_inst * (4.0f / vn);
                    hand_state_[h].wrist_vel_world = hand_state_[h].has_wrist_vel
                        ? (hand_state_[h].wrist_vel_world * 0.45f + v_inst * 0.55f)
                        : v_inst;
                    hand_state_[h].has_wrist_vel = true;
                }
            } else {
                hand_state_[h].wrist_vel_world = {0.0f, 0.0f, 0.0f};
                hand_state_[h].has_wrist_vel = false;
            }
            hand_state_[h].last_wrist_world = cur_w;
            for (int j = 0; j < 26; ++j) {
                hand_state_[h].last_xr_pos_m[j] = fk.xr_pos_m[j];
            }
            hand_state_[h].has_last_joints = true;

            if (out_timing) {
                auto& d = timing.dbg[h];
                d.tracked = true;
                d.tracked_frames = hand_state_[h].tracked_frames;
                d.cam0 = hand_state_[h].prev_cams[0];
                d.cam1 = hand_state_[h].prev_cams[1];
                d.valid_mv = valid_mv[h];
                d.crop_r0 = active_cands[h].empty() ? 0.0f : active_cands[h][0].r;
                uint32_t luma_sum = 0;
                const uint8_t* c0p = crops_4_96_96 + (h * 2) * 96 * 96;
                for (int px = 0; px < 96 * 96; px += 4) luma_sum += c0p[px];
                d.crop_luma0 = static_cast<float>(luma_sum) / (96.0f * 24.0f);
                d.hand_exist = dpe_out.hand_existence[h];
                d.local_conf = dpe_out.local_confidence[h];
                d.palm_conf = dpe_out.palm_confidence[h];
                std::memcpy(d.finger_conf, dpe_out.finger_confidence[h], sizeof(d.finger_conf));
                d.skel_scale = hand_state_[h].skel_scale;
                static constexpr int kFeIdx[5] = {5, 6, 10, 14, 18};
                for (int k = 0; k < 5; ++k) {
                    d.raw_fe[k] = dpe_out.joint_angles[h][kFeIdx[k]];
                    d.flt_fe[k] = ja_filt[kFeIdx[k]];
                }
                d.mg_p6 = hand_state_[h].last_mg_probs[qmg30::kPinchStart];
                d.mg_p7 = hand_state_[h].last_mg_probs[qmg30::kPinchEnd];
                d.mg_event_cls = hand_state_[h].mg_det.last_event.mg_class;
                d.mg_event_seq = hand_state_[h].mg_det.last_event.seq;
            }

            if (out_shm) {
                const int16_t kp_score = static_cast<int16_t>(
                    std::clamp(std::lrintf(dpe_out.hand_existence[h] * 100.0f), 0L, 100L));
                for (int c = 0; c < 4; ++c) {
                    const auto& cam = rig_.cams[c];
                    for (int kp = 0; kp < 21; ++kp) {
                        const qmath::Vec3f pc = qmath::transform_point(E_cam[c], fk.xr_pos_m[kXr21Map[kp]]);
                        if (pc.z <= 0.05f) continue;
                        double u = 0.0, v = 0.0;
                        if (cam.project_cam(qmath::Vec3d(pc), u, v) &&
                            u >= 0.0 && u < cam.width && v >= 0.0 && v < cam.height) {
                            int16_t* dst_kp = out_shm->keypoints[c][h][kp];
                            dst_kp[0] = static_cast<int16_t>(std::lrintf(u));
                            dst_kp[1] = static_cast<int16_t>(std::lrintf(v));
                            dst_kp[2] = kp_score;
                        }
                    }
                }
            }
        }
        build_hand_state(h, hand_state_[h].tracked, fk, T_World_H, T_Wxr_B, dt, qtime_ns, out_ts_ns, out_states[h]);
        if (out_timing) {
            timing.dbg[h].pinching = hand_state_[h].pinching;
            if (!hand_state_[h].tracked && hand_has_crop[h]) {
                auto& d = timing.dbg[h];
                d.cam0 = hand_state_[h].prev_cams[0];
                d.cam1 = hand_state_[h].prev_cams[1];
                d.valid_mv = valid_mv[h];
                d.hand_exist = dpe_out.hand_existence[h];
                d.local_conf = dpe_out.local_confidence[h];
                d.palm_conf = dpe_out.palm_confidence[h];
            }
        }
    }

    const auto t_frame1 = SteadyClock::now();
    timing.fk_filter_ms = ms_between(tfk0, t_frame1);
    timing.total_ms = ms_between(t_frame0, t_frame1);
    if (out_timing) *out_timing = timing;

    ++frame_counter_;
    return true;
}

#endif // !QUEST_HOST_CPU_ONLY
