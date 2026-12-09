#pragma once

// Complete Meta Quest 2 v2.10.0 hand tracking engine (DETV62 + DPEV30MG + FK + Filters)
// targeting PICO 4 Pro native Hexagon HTA via libhta_hexagon_runtime.so.

#include <array>
#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

#include "math3d.h"
#include "pico_camera_native.h"
#include "pico_handtracking_abi.h"
#include "qbin_loader.h"
#include "quest_filters.h"
#include "quest_mg30.h"

#ifndef QUEST_HOST_CPU_ONLY
#include "hta_engine.h"
#endif

struct QuestEngineConfig {
    std::string model_dir;            // directory containing *.qhta and quest_dpe30_cpu.qbin
    std::string cache_dir;            // optional directory for *.htacache (defaults to model_dir)
    int         cache_dir_fd = -1;    // optional pre-validated directory fd (retained via dup for engine lifetime)
    std::string hta_lib_path = "/vendor/lib64/libhta_hexagon_runtime.so";
    std::string calib_dir_override;   // optional override for cam0..cam3/sensor.yaml
    std::string config_head_override; // optional override for config_head.txt
    int32_t     hta_power_level = 0;  // 0 = HTA_NN_POWER_TURBO_PLUS
    int32_t     hta_prealloc_groups = 4;
    float       det_thresh = 0.45f;
    float       exist_enter_thresh = 0.55f;
    float       exist_exit_thresh = 0.35f;
    // Quest 2 v2.10.0 DPEConfig defaults (libtrackingengines.so 0x145c158):
    float       palm_sigma_thresh = 0.035f;
    float       fingertip_sigma_thresh = 0.035f;
    float       local_sigma_thresh = -0.29f;
    int         det_interval_tracked = 3; // FastHands steady-state DETV62 throttle
    bool        enable_filtering = true;
    bool        enable_scale_update = true;
    bool        enable_mg30_pinch = true;
    bool        align_upright_crop = true; // Head-Down virtual pinhole & upright upper-cam DET for PICO 4 Pro
};

struct DetResult {
    float center[4][2][2] = {}; // [cam][hand][cx, cy] in 640x480 px
    float radius[4][2] = {};    // [cam][hand] in px
    float score[4][2] = {};     // [cam][hand] in [0, 1]
};

struct DpeCpuOutputs {
    float mv_canon[2 * 120 * 4 * 4] = {};   // pre-fusion canonical features (for verification / HTA input)
    float img_features[2 * 60 * 4 * 4] = {};
    float rnn_mem_out[2 * 18 * 4 * 4] = {};
    float temporal_feat[2 * 60 * 4 * 4] = {};
    float joint_angles[2][20] = {};
    float wrist_xfs[2][21] = {};
    float unc_raw[2][21] = {};
    float unc_sigma[2][21] = {};
    float local_confidence[2] = {1.0f, 1.0f};
    float palm_confidence[2] = {1.0f, 1.0f};
    float finger_confidence[2][5] = {{1.0f, 1.0f, 1.0f, 1.0f, 1.0f}, {1.0f, 1.0f, 1.0f, 1.0f, 1.0f}};
    float mg_img_features[2][128] = {};
    float hand_existence[2] = {};
    float pred_skel_scale[2] = {1.0f, 1.0f};
    qmath::Mat4f wrist_T_cam0[2] = {qmath::Mat4f::identity(), qmath::Mat4f::identity()};
    qmath::Mat4f wrist_T_world[2] = {qmath::Mat4f::identity(), qmath::Mat4f::identity()};
};

struct FkOutput {
    qmath::Vec3f bone_pos_m[19] = {};
    qmath::Mat3f bone_rot[19] = {};
    qmath::Vec3f marker_pos_m[6] = {}; // [thumb, index, middle, ring, pinky]_tip, palm_center
    qmath::Vec3f xr_pos_m[26] = {};
    qmath::Quatf xr_rot[26] = {};
};

struct MicrogestureEvent {
    uint64_t seq = 0;          // Monotonic per-hand event counter (0 = none yet)
    int      mg_class = 0;     // 1..5 (qmg30::kSwipeTip..kThumbTap)
    int64_t  timestamp_ms = 0; // CLOCK_MONOTONIC ms when detected
};

struct HandDebugStats {
    bool  tracked = false;
    int   tracked_frames = 0;
    int   cam0 = -1;
    int   cam1 = -1;
    float valid_mv = 0.0f;
    float crop_r0 = 0.0f;
    float crop_luma0 = 0.0f;
    float hand_exist = 0.0f;
    float local_conf = 0.0f;
    float palm_conf = 0.0f;
    float finger_conf[5] = {};
    float skel_scale = 1.0f;
    float raw_fe[5] = {};  // [idx_mcp_fe(5), idx_pip(6), mid_pip(10), ring_pip(14), pnk_pip(18)]
    float flt_fe[5] = {};
    float mg_p6 = 0.0f;
    float mg_p7 = 0.0f;
    bool  pinching = false;
    int   mg_event_cls = 0;
    uint64_t mg_event_seq = 0;
};

struct FrameTimingStats {
    bool   ran_det = false;
    bool   dt_reset = false;
    float  dt_ms = 0.0f;
    double det_pre_ms = 0.0;
    double det_hta_ms = 0.0;
    double crop_ms = 0.0;
    double enc_hta_ms = 0.0;
    double fus_hta_ms = 0.0;
    double cpu_fx_ms = 0.0;
    double mg30_ms = 0.0;
    double fk_filter_ms = 0.0;
    double total_ms = 0.0;
    int    tracked_hands = 0;
    int    mg30_steps = 0;
    HandDebugStats dbg[2] = {};
};

class QuestEngine {
public:
    QuestEngine() = default;
    ~QuestEngine();

    // Load CPU weights (.qbin) only (used for offline/host numerical verification).
    bool load_cpu_weights(const std::string& qbin_path, std::string* err = nullptr);

#ifndef QUEST_HOST_CPU_ONLY
    // Full initialization: loads .qbin, PICO calibration, and all 3 HTA subgraphs.
    bool init(const QuestEngineConfig& cfg, std::string* err = nullptr);
    void shutdown();

    // Process one synchronized 4-camera 640x480 grayscale frame bundle.
    // T_World_B is the SLAM Body/IMU pose T_{OutWorld <- B} from algo_result_t.
    bool process_frame(const uint8_t* const imgs[4],
                       const qmath::Mat4d& T_World_B,
                       int64_t qtime_ns,
                       HandState out_states[2],
                       pico_hand_shm::HandDetectToSlamPayload* out_shm = nullptr,
                       FrameTimingStats* out_timing = nullptr,
                       std::string* err = nullptr);
#endif

    void reset_temporal_state(bool reset_scale = false);
    void request_reset(bool reset_scale = false);
    void set_high_frequency(bool enabled);
    void set_det_interval(int interval);
    void set_debug_overrides(int crop_mode, bool disable_rnn, bool request_dump_crop);

    // Build a clean untracked left/right HandState pair (used to unlatch tracked hands/pinch on error).
    void build_untracked_pair(int64_t qtime_ns, HandState out_states[2]);

    // ---- Low-level verified building blocks (also called directly by numerical tests) ----

    // DETV62 outer Node 13 (4x4 AvgPool s4 p2) + Node 14 (3x3 Conv2d s2 p1, 1->32 NHWC u8).
    // Optional flip180_mask bit c rotates camera c by 180 deg before Conv2d (exact symmetry on 121x161 pool).
    void det_preprocess(const uint8_t* const imgs[4],
                        uint8_t* out_nhwc_4_61_81_32,
                        uint32_t flip180_mask = 0u) const;

    // DETV62 post-HTA decode: raw uint8 outputs -> center/radius/score.
    void det_decode(const uint8_t* out0_16,
                    const uint8_t* out1_8,
                    const uint8_t* out2_8,
                    int img_w,
                    int img_h,
                    DetResult& res,
                    uint32_t flip180_mask = 0u) const;

    // Exact channel-grouped Feature Transform Layer (quest_runtime_spec.md §4.1).
    static void apply_ftl(const qmath::Mat4f* xfs,
                          const float* in_nchw,
                          float* out_nchw,
                          int N,
                          int C,
                          int H,
                          int W,
                          float ftl_ratio);

    // Exact ops.nimble.compute_singlev_xfs & compute_multiv_xfs (use_unscaled_as_canonical=false).
    static void compute_view_xfs(const float fx[4],
                                 const qmath::Mat4f E[4],
                                 qmath::Mat4f T_camera_image[4],
                                 qmath::Mat4f T_canonical_image[4],
                                 qmath::Mat4f T_camera0_canonical[2]);

    // Pre-fusion CPU FTL step: computes sv_feats (2,60,4,4) and mv_canon (2,120,4,4).
    void dpe_cpu_pre_fusion(const float* per_view_feats_4_60_4_4,
                            const qmath::Mat4f T_camera_image[4],
                            const qmath::Mat4f T_canonical_image[4],
                            float* sv_feats_2_60_4_4,
                            float* mv_canon_2_120_4_4) const;

    // Post-fusion CPU FX pipeline: FTL back to cam0, blend, hand_existence, ConvRNN,
    // skel_proj, skel_pose_regressor, optional preds_pose_regressor, and 7-pt Procrustes SVD.
    void dpe_cpu_post_fusion(const float* sv_feats_2_60_4_4,
                             const float* fused_2_60_4_4,
                             const float valid_multi_view[2],
                             const qmath::Mat4f T_camera0_canonical[2],
                             const qmath::Mat4f T_cur_prev[2],
                             const float* rnn_mem_in_2_18_4_4,
                             const float skel_scale[2],
                             const qmath::Mat4f E_cam0[2],
                             bool do_shape_prediction,
                             DpeCpuOutputs& out,
                             bool strict_mv_scale_gate = false,
                             const bool* per_hand_shape_pred = nullptr,
                             bool compute_mg_features = true) const;

    // Exact 22-DoF 19-bone FK + 6 markers + OpenXR 26-joint conversion (R_L_q2xr / R_R_q2xr).
    void compute_fk(int hand_idx,
                    const qmath::Mat4f& W_world,
                    const float joint_angles_20[20],
                    float skel_scale,
                    bool clamp_limits,
                    FkOutput& out) const;

    // Exact Quest 2 v2.10.0 unc_sigma -> confidence mapping (libtrackingengines.so 0x179e5b0..0x179e890).
    static void compute_unc_confidences(const float unc_sigma[21],
                                        float palm_sigma_thresh,
                                        float fingertip_sigma_thresh,
                                        float local_sigma_thresh,
                                        float& out_local_conf,
                                        float& out_palm_conf,
                                        float out_finger_conf[5]);

    // Unified Quest MGV30MG neural pinch + geometric failsafe state transition (single decision/frame).
    struct PinchMachineState {
        bool pinching = false;
        int  mg_start_holdoff = 0;
        int  mg_end_holdoff = 0;
    };

    static void update_pinch_state(PinchMachineState& st,
                                   float d_pinch_norm,
                                   bool mg_ready,
                                   const float mg_probs[qmg30::kNumClasses],
                                   bool thumb_idx_conf_ok);

    // Discrete MGV30MG microgesture detector (classes 1..5: SwipeTip/Knuckle/Forward/Backward/ThumbTap).
    struct MicrogestureDetectorState {
        int      cand_cls = 0;
        int      cand_frames = 0;
        int      latched_cls = 0;
        int64_t  last_fire_ms = 0;
        uint64_t seq = 0;
        MicrogestureEvent last_event{};

        void reset_transient() {
            cand_cls = 0;
            cand_frames = 0;
            latched_cls = 0;
        }
    };

    static bool update_microgesture_state(MicrogestureDetectorState& st,
                                          bool mg_ready,
                                          const float mg_probs[qmg30::kNumClasses],
                                          float local_conf,
                                          int64_t now_mono_ms);

    MicrogestureEvent latest_microgesture_event(int hand_idx) const {
        if (hand_idx < 0 || hand_idx > 1) return {};
        return hand_state_[hand_idx].mg_det.last_event;
    }

    const float* latest_mg_probs(int hand_idx) const {
        if (hand_idx < 0 || hand_idx > 1) return nullptr;
        return hand_state_[hand_idx].last_mg_probs;
    }

    // PICO-exact HCI system/fist/release/ray-valid gesture state (reverse-engineered verbatim from stock
    // libHandTracking.so sub_262C68 / sub_25E25C / sub_25E7F4 / sub_25DA6C / sub_25DEA8 + release.json).
    struct PicoGestureState {
        bool  sys_gesture = false;
        bool  fist_active = false;
        bool  release_active = false;
        bool  ray_valid = false;
        float prev_hand_angle_rad = 0.0f;
    };

    static void eval_pico_gestures(PicoGestureState& gs,
                                   const qmath::Vec3f xr_pos[26],
                                   const qmath::Quatf& q_wrist,
                                   const qmath::Vec3f& head_pos,
                                   const qmath::Mat3f& head_rot,
                                   const qmath::Vec3f& wrist_in_body);

    // Stock 0x264D24-0x264E48 / sub_25F59C click classifier: compares thumb(4->5) segment distance
    // against index(8->9) vs index(9->10); returns pinch_click (1) if d(8->9) > d(9->10), else knock_click (0).
    static int16_t classify_click_type(const qmath::Vec3f xr_pos[26]);

    void build_hand_state(int hand_idx,
                          bool tracked,
                          const FkOutput& fk,
                          const qmath::Mat4d& T_World_H,
                          const qmath::Mat4d& T_Wxr_B,
                          float dt,
                          int64_t qtime_ns,
                          int64_t out_ts_ns,
                          HandState& st);

    const PicoCameraRigNative& rig() const { return rig_; }
    const qmg30::Mg30Weights& mg30_weights() const { return mg30_weights_; }
    bool is_cpu_ready() const { return cpu_ready_; }

private:
    struct ConvWeights {
        const float* w = nullptr;
        const float* b = nullptr;
        int cout = 0;
        int cin = 0;
        int kh = 0;
        int kw = 0;
        int pad = 0;
        float clamp_min = -1e30f;
        float clamp_max = 1e30f;
    };

    struct LinearWeights {
        const float* w = nullptr;
        const float* b = nullptr;
        int out_dim = 0;
        int in_dim = 0;
        float clamp_min = -1e30f;
        float clamp_max = 1e30f;
    };

    struct HandTrackState {
        bool tracked = false;
        bool has_mem = false;
        bool pinching = false;
        PicoGestureState gesture_state{};
        int  tracked_frames = 0;
        int  missed_frames = 0;
        float skel_scale = 1.0f;
        int   scale_samples = 0;         // Lifetime converged stereo scale updates (persists across brief drops)
        int   scale_mismatch_frames = 0; // Consecutive high-conf slow frames with >12% scale residual (user switch)
        qmath::Mat4f prev_E0 = qmath::Mat4f::identity();
        qmath::Vec3f last_xr_pos_m[26] = {};
        bool has_last_joints = false;
        int  prev_cams[2] = {-1, -1};

        // Quest 2 v2.10.0 unc_sigma confidences & MGV30MG streaming pinch state
        float last_local_conf = 1.0f;
        float last_palm_conf = 1.0f;
        float last_finger_conf[5] = {1.0f, 1.0f, 1.0f, 1.0f, 1.0f};
        float last_mg_probs[qmg30::kNumClasses] = {1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
        PinchMachineState pinch_sm{};
        bool finger_pinching[4] = {}; // [index, middle, ring, little] for HandState::Pinches bits 1..4
        MicrogestureDetectorState mg_det{};
        bool mg_dirty = false;
        qmg30::Mg30HandState mg_state{};

        // Constant-velocity crop prediction & high-confidence brief-dip grace
        qmath::Vec3f last_wrist_world{0.0f, 0.0f, 0.0f};
        qmath::Vec3f wrist_vel_world{0.0f, 0.0f, 0.0f};
        bool has_wrist_vel = false;
        int  ex_grace_frames = 0;

        qfilter::PoweredOneEuroVec3 wrist_pos_filter;
        qfilter::PoweredOneEuroQuat wrist_rot_filter;
        std::array<qfilter::OneEuroScalar, 20> angle_filters;

        // Dedicated PICO HCI ray 1-Euro filters (exact parameters from stock sub_25EAE0 / sub_25F3A0):
        //   hand anchor (0.1, 8.0, 2.0), chest anchor (0.1, 10.0, 0.5), ray origin (0.3, 8.0, 2.0).
        qfilter::OneEuroVec3 ray_hand_filter{0.1f, 8.0f, 2.0f};
        qfilter::OneEuroVec3 ray_chest_filter{0.1f, 10.0f, 0.5f};
        qfilter::OneEuroVec3 ray_origin_filter{0.3f, 8.0f, 2.0f};

        void reset_filters() {
            wrist_pos_filter.reset();
            wrist_rot_filter.reset();
            for (auto& f : angle_filters) f.reset();
            ray_hand_filter.reset();
            ray_chest_filter.reset();
            ray_origin_filter.reset();
            prev_cams[0] = -1;
            prev_cams[1] = -1;
            last_wrist_world = {0.0f, 0.0f, 0.0f};
            wrist_vel_world = {0.0f, 0.0f, 0.0f};
            has_wrist_vel = false;
            ex_grace_frames = 0;
        }
    };

    bool bind_qbin_weights(std::string* err);
    bool load_conv(const char* name, int cout, int cin, int k, ConvWeights& dst, std::string* err);
    bool load_linear(const char* name, int out_d, int in_d, LinearWeights& dst, std::string* err);

    QuestEngineConfig cfg_;
    QbinArchive qbin_;
    PicoCameraRigNative rig_;
    bool cpu_ready_ = false;
#ifndef QUEST_HOST_CPU_ONLY
    bool hta_ready_ = false;
    int  cache_dir_fd_ = -1;
#endif
    std::atomic<bool> high_freq_{true};
    std::atomic<int>  det_interval_tracked_{3};
    std::atomic<bool> reset_requested_{false};
    std::atomic<bool> reset_scale_requested_{false};
    std::atomic<int>  crop_mode_{0};          // 0=26-joint reproj, 1=DET-only, 2=3D palm-sphere reproj
    std::atomic<bool> disable_rnn_{false};    // true=zero rnn_mem each frame (A/B test)
    std::atomic<bool> dump_crop_req_{false};  // one-shot dump of 4x96x96 crops to PGM

#ifndef QUEST_HOST_CPU_ONLY
    HtaEngine det_hta_;
    HtaEngine enc_hta_;
    HtaEngine fus_hta_;
#endif

    // DETV62 outer constants
    const float* det_conv_w_ = nullptr;      // (32, 9)
    const float* det_conv_b_ = nullptr;      // (32,)
    const float* det_conv_params_ = nullptr; // [in_zp, out_zp, mult]
    const float* det_post_params_ = nullptr; // [hc_zp, hc_sc, hc_mul, hr_zp, hr_sc, hr_mul]
    const float* det_hd_lut_ = nullptr;      // (256,)

    // DPEV30MG CPU FX weights
    LinearWeights c1_skel_lin_;
    const float* c2_bn_w_ = nullptr;
    const float* c3_bn_b_ = nullptr;
    const float* c4_bn_mean_ = nullptr;
    const float* c5_bn_var_ = nullptr;

    ConvWeights c6_rnn0_, c7_rnn1_, c8_rnn2_;
    ConvWeights c9_pose_r0c0_, c10_pose_r0c1_, c11_pose_r1c0_, c12_pose_r1c1_, c13_pose_out_;
    ConvWeights c14_exist0_, c15_exist1_;
    ConvWeights c16_mg_proj_;
    ConvWeights c17_scale_r0c0_, c18_scale_r0c1_, c19_scale_r1c0_, c20_scale_r1c1_, c21_scale_out_;
    qmg30::Mg30Weights mg30_weights_;

    // Skeleton & calibration tables
    const float* wrist_sample_pts_ = nullptr;  // (7, 3) meters
    const float* dpe_rest_axes_ = nullptr;     // (22, 3)
    const float* dpe_rest_pos_m_ = nullptr;    // (22, 3) meters
    const float* skel_bone_parent_ = nullptr;  // (19,)
    int          skel_bone_parent_idx_[19] = {}; // validated topological parent indices (-1 for root, 0<=p<b)
    const float* skel_bone_t_mm_ = nullptr;    // (2, 19, 3) mm
    const float* skel_bone_q_xyzw_ = nullptr;  // (2, 19, 4)
    const float* skel_joint_axes_ = nullptr;   // (2, 22, 3)
    const float* skel_joint_limits_ = nullptr; // (2, 22, 2)
    const float* skel_markers_mm_ = nullptr;   // (2, 6, 3) mm
    const float* sigma_mv_ = nullptr;          // (21,)
    const float* sigma_sv_ = nullptr;          // (21,)

    // Temporal runtime state
    std::array<HandTrackState, 2> hand_state_{};
    float rnn_mem_[2 * 18 * 4 * 4] = {};
    int64_t last_qtime_ns_ = 0;
    uint64_t frame_counter_ = 0;
    bool force_det_next_frame_ = false;

    // Reusable scratch buffers (zero per-frame heap alloc)
    mutable std::vector<uint8_t> det_input_nhwc_;
    mutable std::vector<std::vector<uint8_t>> det_hta_outs_;
    mutable std::vector<std::vector<uint8_t>> enc_hta_outs_;
    mutable std::vector<std::vector<uint8_t>> fus_hta_outs_;
};
