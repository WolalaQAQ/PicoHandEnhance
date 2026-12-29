#pragma once

// Exact Quest 2 v2.10.0 MGV30MG streaming causal dilated 1D TCN (CPU int8/int32).
//
// Topology verified bit-exact against MGV30MG.ptl (HEXAGON-0.1 HVX graph + 8x64 Linear decoder):
//   - Input per hand per frame: mv_img_features[128] (from DPEV30MG c16_mg_proj) +
//                               joint_angles[8] (Thumb 0..3 + Index 4..7)
//     -> quantized with (zp=195, scale=0.044266801327466965) and concatenated as [mv_0..127, ja_0..7] (136 ch)
//   - 10 causal residual blocks, kW=3, dilations [1, 2, 4, 6, 8, 1, 2, 4, 6, 8], channels 136->32x3->64x7
//     Each block: Conv1(k=3, d) -> Conv2(k=3, d) + Skip(optional 1x1 Conv) via QuantizedAdd.
//   - On load_from_qbin(), all topology/channel/scale/zero-point invariants are strictly validated and
//     a 169-frame all-zero steady-state snapshot is precomputed so Mg30HandState::reset() restores the
//     exact 169-frame zero-input history in O(1) memcpy (~1 us).
//   - Dequantize (zp=0, scale=0.00882802065461874) -> Linear(64->8) -> Softmax over 8 classes:
//     [0:NoGesture, 1:SwipeTip, 2:SwipeKnuckle, 3:SwipeForward, 4:SwipeBackward,
//      5:ThumbTap, 6:PinchStart, 7:PinchEnd]

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "qbin_loader.h"

namespace qmg30 {

static constexpr int kNumBlocks = 10;
static constexpr int kNumClasses = 8;
static constexpr int kInputCh = 136;
static constexpr int kOutputCh = 64;
static constexpr int kMaxCh = 136;
static constexpr int kMaxDil = 8;
static constexpr int kReceptiveField = 169;
static constexpr size_t kArenaBytes = 12288; // Exact usage for MGV30MG is 10,840 B (fits in L1 cache)

enum MgClass : int {
    kNoGesture     = 0,
    kSwipeTip      = 1,
    kSwipeKnuckle  = 2,
    kSwipeForward  = 3,
    kSwipeBackward = 4,
    kThumbTap      = 5,
    kPinchStart    = 6,
    kPinchEnd      = 7,
};

struct Mg30Conv {
    int kw = 3;
    int cin = 0;
    int cout = 0;
    int dil = 1;
    int in_zp = 0;
    int out_zp = 0;
    double mult = 0.0;
    std::vector<int8_t> w;  // [cout, kw * cin] (already subtracted w_zp)
    std::vector<int32_t> b; // [cout]
};

struct Mg30Block {
    Mg30Conv c1;
    Mg30Conv c2;
    bool has_skip = false;
    Mg30Conv skip;
    int zp_a = 0;
    float sc_a = 1.0f;
    int zp_b = 0;
    float sc_b = 1.0f;
    int zp_o = 0;
    float sc_o = 1.0f;
};

struct Mg30Weights;

struct Mg30HandState {
    std::array<uint8_t, kArenaBytes> arena{};
    int ptr_in[kNumBlocks] = {};
    int ptr_mid[kNumBlocks] = {};
    size_t off_in[kNumBlocks] = {};
    size_t off_mid[kNumBlocks] = {};
    bool initialized = false;
    int frames_seen = 0;

    void reset(const Mg30Weights& w);
};

// Deterministic IEEE round-half-to-even into uint8 [0, 255] with explicit NaN/Inf safety
// (completely independent of thread floating-point rounding mode).
inline uint8_t round_u8_even(double x) {
    if (!std::isfinite(x) || x <= 0.0) return 0u;
    if (x >= 255.0) return 255u;
    const double fl = std::floor(x);
    const double frac = x - fl;
    int r = static_cast<int>(fl);
    if (frac > 0.5 || (frac == 0.5 && (r & 1))) {
        ++r;
    }
    return static_cast<uint8_t>(std::clamp(r, 0, 255));
}

inline void run_conv1d_3tap(const Mg30Conv& c,
                            const uint8_t* t0,
                            const uint8_t* t1,
                            const uint8_t* t2,
                            uint8_t* out) {
    const int cin = c.cin;
    const int cout = c.cout;
    const double mult = c.mult;
    const double out_zp = static_cast<double>(c.out_zp);

    // BoltNN / Hexagon OP_Caffe2_QuantizedConv2d_8x8to8 pre-bakes -in_zp * sum(w - w_zp)
    // directly into the int32 bias (for HVX vrmpy(uint8 x, int8 w_sub)), so input activations
    // must be multiplied as raw uint8 values without subtracting in_zp a second time.
    int16_t x_raw[3 * kMaxCh];
    for (int ci = 0; ci < cin; ++ci) {
        x_raw[ci]           = static_cast<int16_t>(t0[ci]);
        x_raw[cin + ci]     = static_cast<int16_t>(t1[ci]);
        x_raw[2 * cin + ci] = static_cast<int16_t>(t2[ci]);
    }

    const int klen = 3 * cin;
    const int8_t* w_base = c.w.data();
    const int32_t* b_base = c.b.data();
    for (int co = 0; co < cout; ++co) {
        const int8_t* w_row = w_base + co * klen;
        int32_t acc = b_base[co];
        for (int j = 0; j < klen; ++j) {
            acc += static_cast<int32_t>(x_raw[j]) * static_cast<int32_t>(w_row[j]);
        }
        out[co] = round_u8_even(static_cast<double>(acc) * mult + out_zp);
    }
}

inline void run_conv1d_1tap(const Mg30Conv& c, const uint8_t* x, uint8_t* out) {
    const int cin = c.cin;
    const int cout = c.cout;
    const double mult = c.mult;
    const double out_zp = static_cast<double>(c.out_zp);

    // Pre-baked bias already absorbs -in_zp * sum(w - w_zp); multiply raw uint8 activations.
    const int8_t* w_base = c.w.data();
    const int32_t* b_base = c.b.data();
    for (int co = 0; co < cout; ++co) {
        const int8_t* w_row = w_base + co * cin;
        int32_t acc = b_base[co];
        for (int ci = 0; ci < cin; ++ci) {
            acc += static_cast<int32_t>(x[ci]) * static_cast<int32_t>(w_row[ci]);
        }
        out[co] = round_u8_even(static_cast<double>(acc) * mult + out_zp);
    }
}

inline bool step(const Mg30Weights& w,
                 Mg30HandState& st,
                 const float ja_8[8],
                 const float mv_128[128],
                 float out_logits[kNumClasses],
                 float out_probs[kNumClasses],
                 float* out_feat64 = nullptr);

struct Mg30Weights {
    bool loaded = false;
    int in_zp = 195;
    float in_scale = 0.044266801327466965f;
    int out_zp = 0;
    float out_scale = 0.00882802065461874f;
    std::array<Mg30Block, kNumBlocks> blocks{};
    float dec_w[kNumClasses * kOutputCh] = {};
    float dec_b[kNumClasses] = {};

    // Precomputed arena layout and 169-frame all-zero steady-state snapshot for O(1) exact reset().
    size_t off_in[kNumBlocks] = {};
    size_t off_mid[kNumBlocks] = {};
    size_t total_arena_bytes = 0;
    std::array<uint8_t, kArenaBytes> zero_init_arena{};
    int zero_init_ptr_in[kNumBlocks] = {};
    int zero_init_ptr_mid[kNumBlocks] = {};
    bool has_zero_snapshot = false;

    static bool is_valid_zp(float v, int& out) {
        if (!std::isfinite(v)) return false;
        const float r = std::nearbyint(v);
        if (std::fabs(v - r) > 1e-4f || r < 0.0f || r > 255.0f) return false;
        out = static_cast<int>(r);
        return true;
    }

    static bool is_valid_pos_scale(float v) {
        return std::isfinite(v) && v > 0.0f;
    }

    static bool load_conv(const QbinArchive& qbin,
                          const std::string& prefix,
                          int required_kw,
                          Mg30Conv& dst,
                          std::string* err) {
        const auto* vq = qbin.require(prefix + "_q", 8, err);
        if (!vq) return false;
        for (int i = 0; i < 8; ++i) {
            if (!std::isfinite(vq->data[i])) {
                if (err) *err = "Non-finite MG30 conv meta for " + prefix;
                return false;
            }
        }
        dst.kw   = static_cast<int>(std::lrintf(vq->data[0]));
        dst.cin  = static_cast<int>(std::lrintf(vq->data[1]));
        dst.cout = static_cast<int>(std::lrintf(vq->data[2]));
        dst.dil  = static_cast<int>(std::lrintf(vq->data[3]));
        if (!is_valid_zp(vq->data[4], dst.in_zp) || !is_valid_zp(vq->data[5], dst.out_zp)) {
            if (err) *err = "Invalid MG30 zero-point for " + prefix;
            return false;
        }
        dst.mult = static_cast<double>(vq->data[6]) + static_cast<double>(vq->data[7]);
        if (!std::isfinite(dst.mult) || dst.mult <= 0.0) {
            if (err) *err = "Invalid MG30 multiplier for " + prefix;
            return false;
        }
        if (dst.kw != required_kw || dst.cin <= 0 || dst.cin > kMaxCh ||
            dst.cout <= 0 || dst.cout > kMaxCh || dst.dil <= 0 || dst.dil > kMaxDil) {
            if (err) *err = "Invalid MG30 conv dimensions for " + prefix;
            return false;
        }

        const size_t w_numel = static_cast<size_t>(dst.cout) * static_cast<size_t>(dst.kw) * static_cast<size_t>(dst.cin);
        const auto* vw = qbin.require(prefix + "_w", w_numel, err);
        const auto* vb = qbin.require(prefix + "_b", static_cast<size_t>(dst.cout), err);
        if (!vw || !vb) return false;

        dst.w.resize(w_numel);
        for (size_t i = 0; i < w_numel; ++i) {
            const float f = vw->data[i];
            if (!std::isfinite(f) || f < -128.0f || f > 127.0f) {
                if (err) *err = "Out-of-range int8 MG30 weight in " + prefix;
                return false;
            }
            const long v = std::lrintf(f);
            if (std::fabs(f - static_cast<float>(v)) > 1e-4f || v < -128L || v > 127L) {
                if (err) *err = "Non-integer int8 MG30 weight in " + prefix;
                return false;
            }
            dst.w[i] = static_cast<int8_t>(v);
        }
        dst.b.resize(static_cast<size_t>(dst.cout));
        for (int co = 0; co < dst.cout; ++co) {
            const float bf = vb->data[co];
            if (!std::isfinite(bf) || std::fabs(bf) > 1.0e9f) {
                if (err) *err = "Out-of-range MG30 bias in " + prefix;
                return false;
            }
            dst.b[static_cast<size_t>(co)] = static_cast<int32_t>(std::lrintf(bf));
        }
        return true;
    }

    bool load_from_qbin(const QbinArchive& qbin, std::string* err = nullptr) {
        loaded = false;
        has_zero_snapshot = false;

        const auto* vin = qbin.find("mg_in_quant");
        if (!vin) {
            return false;
        }
        const auto* vout = qbin.require("mg_out_dequant", 2, err);
        const auto* vdw  = qbin.require("mg_dec_w", kNumClasses * kOutputCh, err);
        const auto* vdb  = qbin.require("mg_dec_b", kNumClasses, err);
        if (!vout || !vdw || !vdb || vin->numel != 2) {
            if (err && err->empty()) *err = "Invalid mg_in_quant shape";
            return false;
        }

        if (!is_valid_zp(vin->data[0], in_zp) || !is_valid_pos_scale(vin->data[1]) ||
            !is_valid_zp(vout->data[0], out_zp) || !is_valid_pos_scale(vout->data[1])) {
            if (err) *err = "Invalid MG30 input/output quant params";
            return false;
        }
        in_scale  = vin->data[1];
        out_scale = vout->data[1];

        for (size_t i = 0; i < kNumClasses * kOutputCh; ++i) {
            if (!std::isfinite(vdw->data[i])) {
                if (err) *err = "Non-finite mg_dec_w";
                return false;
            }
        }
        for (size_t i = 0; i < kNumClasses; ++i) {
            if (!std::isfinite(vdb->data[i])) {
                if (err) *err = "Non-finite mg_dec_b";
                return false;
            }
        }
        std::memcpy(dec_w, vdw->data, sizeof(dec_w));
        std::memcpy(dec_b, vdb->data, sizeof(dec_b));

        int expected_cin = kInputCh;
        size_t off = 0;
        for (int bi = 0; bi < kNumBlocks; ++bi) {
            char pfx[32];
            std::snprintf(pfx, sizeof(pfx), "mg_b%d", bi);
            const std::string base(pfx);
            auto& blk = blocks[static_cast<size_t>(bi)];

            if (!load_conv(qbin, base + "_c1", 3, blk.c1, err)) return false;
            if (!load_conv(qbin, base + "_c2", 3, blk.c2, err)) return false;

            if (blk.c1.cin != expected_cin || blk.c1.cout != blk.c2.cin || blk.c1.dil != blk.c2.dil) {
                if (err) *err = "MG30 block topology mismatch in " + base;
                return false;
            }

            const auto* vadd = qbin.require(base + "_add_q", 7, err);
            if (!vadd) return false;
            for (int i = 0; i < 7; ++i) {
                if (!std::isfinite(vadd->data[i])) {
                    if (err) *err = "Non-finite MG30 add_q in " + base;
                    return false;
                }
            }
            blk.has_skip = (vadd->data[0] > 0.5f);
            if (!is_valid_zp(vadd->data[1], blk.zp_a) || !is_valid_pos_scale(vadd->data[2]) ||
                !is_valid_zp(vadd->data[3], blk.zp_b) || !is_valid_pos_scale(vadd->data[4]) ||
                !is_valid_zp(vadd->data[5], blk.zp_o) || !is_valid_pos_scale(vadd->data[6])) {
                if (err) *err = "Invalid MG30 add quant params in " + base;
                return false;
            }
            blk.sc_a = vadd->data[2];
            blk.sc_b = vadd->data[4];
            blk.sc_o = vadd->data[6];

            if (blk.has_skip) {
                if (!load_conv(qbin, base + "_sk", 1, blk.skip, err)) return false;
                if (blk.skip.dil != 1 || blk.skip.cin != blk.c1.cin || blk.skip.cout != blk.c2.cout) {
                    if (err) *err = "MG30 skip conv topology mismatch in " + base;
                    return false;
                }
            } else {
                if (blk.c1.cin != blk.c2.cout) {
                    if (err) *err = "MG30 identity residual channel mismatch in " + base;
                    return false;
                }
            }

            const size_t ring_len = static_cast<size_t>(2 * blk.c1.dil + 1);
            const size_t sz_in = ring_len * static_cast<size_t>(blk.c1.cin);
            const size_t sz_mid = ring_len * static_cast<size_t>(blk.c2.cin);
            if (off + sz_in + sz_mid > kArenaBytes) {
                if (err) *err = "MG30 ring buffer exceeds kArenaBytes";
                return false;
            }
            off_in[bi] = off;
            off += sz_in;
            off_mid[bi] = off;
            off += sz_mid;
            expected_cin = blk.c2.cout;
        }

        if (expected_cin != kOutputCh) {
            if (err) *err = "MG30 final block output channels != 64";
            return false;
        }
        total_arena_bytes = off;
        loaded = true;

        // Precompute exact 169-frame all-zero steady-state snapshot once at load time (~1.5 ms)
        // so cold-start & post-reset frame 1 matches a full 169-frame zero window bit-exactly.
        Mg30HandState warmup{};
        warmup.reset(*this); // uses in_zp fill while has_zero_snapshot == false
        const float zero_ja[8] = {};
        const float zero_mv[128] = {};
        for (int t = 0; t < kReceptiveField; ++t) {
            if (!step(*this, warmup, zero_ja, zero_mv, nullptr, nullptr, nullptr)) {
                loaded = false;
                if (err) *err = "MG30 zero-state warmup failed";
                return false;
            }
        }
        zero_init_arena = warmup.arena;
        std::memcpy(zero_init_ptr_in, warmup.ptr_in, sizeof(zero_init_ptr_in));
        std::memcpy(zero_init_ptr_mid, warmup.ptr_mid, sizeof(zero_init_ptr_mid));
        has_zero_snapshot = true;
        return true;
    }
};

inline void Mg30HandState::reset(const Mg30Weights& w) {
    frames_seen = 0;
    if (!w.loaded) {
        initialized = false;
        return;
    }
    std::memcpy(off_in, w.off_in, sizeof(off_in));
    std::memcpy(off_mid, w.off_mid, sizeof(off_mid));

    if (w.has_zero_snapshot) {
        std::memcpy(arena.data(), w.zero_init_arena.data(), w.total_arena_bytes);
        std::memcpy(ptr_in, w.zero_init_ptr_in, sizeof(ptr_in));
        std::memcpy(ptr_mid, w.zero_init_ptr_mid, sizeof(ptr_mid));
    } else {
        for (int bi = 0; bi < kNumBlocks; ++bi) {
            const auto& blk = w.blocks[static_cast<size_t>(bi)];
            const size_t ring_len = static_cast<size_t>(2 * blk.c1.dil + 1);
            const size_t sz_in = ring_len * static_cast<size_t>(blk.c1.cin);
            const size_t sz_mid = ring_len * static_cast<size_t>(blk.c2.cin);
            std::memset(arena.data() + off_in[bi], static_cast<uint8_t>(blk.c1.in_zp), sz_in);
            std::memset(arena.data() + off_mid[bi], static_cast<uint8_t>(blk.c2.in_zp), sz_mid);
            ptr_in[bi] = 0;
            ptr_mid[bi] = 0;
        }
    }
    initialized = true;
}

// Run one causal timestep for a single hand.
// Returns false (without mutating state) if weights are unloaded or any input is non-finite.
inline bool step(const Mg30Weights& w,
                 Mg30HandState& st,
                 const float ja_8[8],
                 const float mv_128[128],
                 float out_logits[kNumClasses],
                 float out_probs[kNumClasses],
                 float* out_feat64) {
    if (!w.loaded || !ja_8 || !mv_128) return false;
    for (int i = 0; i < 8; ++i) {
        if (!std::isfinite(ja_8[i])) return false;
    }
    for (int i = 0; i < 128; ++i) {
        if (!std::isfinite(mv_128[i])) return false;
    }

    if (!st.initialized) st.reset(w);
    if (!st.initialized) return false;

    uint8_t cur[kMaxCh];
    // Match Caffe2/PyTorch float32 OP_Caffe2_Quantize: round_even(x / scale + zp).
    const float sc_f = w.in_scale;
    const float zp_f = static_cast<float>(w.in_zp);
    for (int i = 0; i < 128; ++i) {
        cur[i] = round_u8_even(static_cast<double>(mv_128[i] / sc_f + zp_f));
    }
    for (int i = 0; i < 8; ++i) {
        cur[128 + i] = round_u8_even(static_cast<double>(ja_8[i] / sc_f + zp_f));
    }

    uint8_t mid[kMaxCh];
    uint8_t y_main[kMaxCh];
    uint8_t y_skip[kMaxCh];
    uint8_t y_next[kMaxCh];

    for (int bi = 0; bi < kNumBlocks; ++bi) {
        const auto& blk = w.blocks[static_cast<size_t>(bi)];
        const int d = blk.c1.dil;
        const int L = 2 * d + 1;
        const int cin = blk.c1.cin;
        const int mid_ch = blk.c2.cin;  // guaranteed == blk.c1.cout by load_from_qbin
        const int cout = blk.c2.cout;

        uint8_t* ring_in = st.arena.data() + st.off_in[bi];
        uint8_t* ring_mid = st.arena.data() + st.off_mid[bi];

        const int p_in = st.ptr_in[bi];
        std::memcpy(ring_in + static_cast<size_t>(p_in * cin), cur, static_cast<size_t>(cin));

        const int t0 = (p_in + 1) % L;
        const int t1 = (p_in + d + 1) % L;
        const int t2 = p_in;

        run_conv1d_3tap(blk.c1,
                        ring_in + static_cast<size_t>(t0 * cin),
                        ring_in + static_cast<size_t>(t1 * cin),
                        ring_in + static_cast<size_t>(t2 * cin),
                        mid);

        const int p_mid = st.ptr_mid[bi];
        std::memcpy(ring_mid + static_cast<size_t>(p_mid * mid_ch), mid, static_cast<size_t>(mid_ch));

        const int m0 = (p_mid + 1) % L;
        const int m1 = (p_mid + d + 1) % L;
        const int m2 = p_mid;

        run_conv1d_3tap(blk.c2,
                        ring_mid + static_cast<size_t>(m0 * mid_ch),
                        ring_mid + static_cast<size_t>(m1 * mid_ch),
                        ring_mid + static_cast<size_t>(m2 * mid_ch),
                        y_main);

        const uint8_t* skip_ptr = cur;
        if (blk.has_skip) {
            run_conv1d_1tap(blk.skip, cur, y_skip);
            skip_ptr = y_skip;
        }

        const double za = static_cast<double>(blk.zp_a);
        const double sa = static_cast<double>(blk.sc_a);
        const double zb = static_cast<double>(blk.zp_b);
        const double sb = static_cast<double>(blk.sc_b);
        const double zo = static_cast<double>(blk.zp_o);
        const double inv_so = 1.0 / static_cast<double>(blk.sc_o);
        for (int co = 0; co < cout; ++co) {
            const double val =
                ((static_cast<double>(y_main[co]) - za) * sa +
                 (static_cast<double>(skip_ptr[co]) - zb) * sb) * inv_so + zo;
            y_next[co] = round_u8_even(val);
        }

        st.ptr_in[bi]  = (p_in + 1) % L;
        st.ptr_mid[bi] = (p_mid + 1) % L;
        std::memcpy(cur, y_next, static_cast<size_t>(cout));
    }

    float feat64[kOutputCh];
    for (int i = 0; i < kOutputCh; ++i) {
        feat64[i] = static_cast<float>(static_cast<int>(cur[i]) - w.out_zp) * w.out_scale;
    }
    if (out_feat64) {
        std::memcpy(out_feat64, feat64, sizeof(feat64));
    }

    float logits[kNumClasses];
    float max_l = -1e30f;
    for (int c = 0; c < kNumClasses; ++c) {
        float s = w.dec_b[c];
        const float* wr = w.dec_w + c * kOutputCh;
        for (int i = 0; i < kOutputCh; ++i) {
            s += wr[i] * feat64[i];
        }
        logits[c] = s;
        if (s > max_l) max_l = s;
    }
    if (out_logits) {
        std::memcpy(out_logits, logits, sizeof(logits));
    }

    if (out_probs) {
        float sum_e = 0.0f;
        for (int c = 0; c < kNumClasses; ++c) {
            out_probs[c] = std::exp(logits[c] - max_l);
            sum_e += out_probs[c];
        }
        const float inv_sum = (sum_e > 0.0f && std::isfinite(sum_e)) ? (1.0f / sum_e) : 0.0f;
        for (int c = 0; c < kNumClasses; ++c) {
            out_probs[c] *= inv_sum;
        }
    }

    ++st.frames_seen;
    return true;
}

} // namespace qmg30
