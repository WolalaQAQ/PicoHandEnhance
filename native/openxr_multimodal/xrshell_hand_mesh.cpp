#include "xrshell_hand_mesh.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <mutex>
#include <unordered_map>

#if defined(__ANDROID__) || defined(PHE_USE_ZLIB)
#include <zlib.h>
#define PHE_HAVE_ZLIB 1
#else
#define PHE_HAVE_ZLIB 0
#endif

#ifdef __ANDROID__
#include <android/log.h>
#define MESH_LOGI(...) __android_log_print(ANDROID_LOG_INFO,  "PicoMMXR", __VA_ARGS__)
#define MESH_LOGW(...) __android_log_print(ANDROID_LOG_WARN,  "PicoMMXR", __VA_ARGS__)
#else
#define MESH_LOGI(...) ((void)0)
#define MESH_LOGW(...) ((void)0)
#endif

namespace pico_mm_xr {
namespace {

constexpr uint32_t kMaxMeshEntryBytes = 4u * 1024u * 1024u;

constexpr const char* kXrJointNames[XR_HAND_JOINT_COUNT_EXT] = {
    "palm",
    "wrist",
    "thumb_metacarpal", "thumb_proximal", "thumb_distal", "thumb_tip",
    "index_metacarpal", "index_proximal", "index_intermediate", "index_distal", "index_tip",
    "middle_metacarpal", "middle_proximal", "middle_intermediate", "middle_distal", "middle_tip",
    "ring_metacarpal", "ring_proximal", "ring_intermediate", "ring_distal", "ring_tip",
    "little_metacarpal", "little_proximal", "little_intermediate", "little_distal", "little_tip",
};

uint16_t rd_u16(const uint8_t* p) {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

uint32_t rd_u32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

int32_t rd_i32(const uint8_t* p) {
    uint32_t u = rd_u32(p);
    int32_t v = 0;
    std::memcpy(&v, &u, sizeof(v));
    return v;
}

float rd_f32(const uint8_t* p) {
    uint32_t u = rd_u32(p);
    float v = 0.0f;
    std::memcpy(&v, &u, sizeof(v));
    return v;
}

bool read_file_slice(std::FILE* f, uint64_t offset, uint32_t size, std::vector<uint8_t>& out) {
    out.resize(size);
    if (size == 0) return true;
#if defined(_WIN32)
    if (_fseeki64(f, static_cast<__int64>(offset), SEEK_SET) != 0) return false;
#else
    if (fseeko(f, static_cast<off_t>(offset), SEEK_SET) != 0) return false;
#endif
    return std::fread(out.data(), 1, size, f) == size;
}

bool inflate_raw_deflate(const uint8_t* src, uint32_t src_len, uint32_t expected_out, std::vector<uint8_t>& dst) {
#if PHE_HAVE_ZLIB
    dst.resize(expected_out);
    if (expected_out == 0) return true;

    z_stream zs{};
    zs.next_in = const_cast<Bytef*>(reinterpret_cast<const Bytef*>(src));
    zs.avail_in = static_cast<uInt>(src_len);
    zs.next_out = reinterpret_cast<Bytef*>(dst.data());
    zs.avail_out = static_cast<uInt>(expected_out);

    if (inflateInit2(&zs, -MAX_WBITS) != Z_OK) {
        return false;
    }
    const int ret = inflate(&zs, Z_FINISH);
    const uLong total_out = zs.total_out;
    inflateEnd(&zs);
    return (ret == Z_STREAM_END && total_out == expected_out);
#else
    (void)src;
    (void)src_len;
    (void)expected_out;
    (void)dst;
    return false;
#endif
}

struct ZipEntryLoc {
    uint16_t method = 0;
    uint32_t comp_size = 0;
    uint32_t uncomp_size = 0;
    uint32_t local_hdr_off = 0;
};

bool extract_zip_entries(const std::string& apk_path,
                         const std::vector<std::string>& wanted_names,
                         std::unordered_map<std::string, std::vector<uint8_t>>& out_files) {
    out_files.clear();
    if (apk_path.empty()) return false;

    std::FILE* f = std::fopen(apk_path.c_str(), "rb");
    if (!f) return false;

    struct FileCloser {
        std::FILE* fp;
        ~FileCloser() {
            if (fp) std::fclose(fp);
        }
    } closer{f};

#if defined(_WIN32)
    if (_fseeki64(f, 0, SEEK_END) != 0) return false;
    const __int64 raw_size = _ftelli64(f);
#else
    if (fseeko(f, 0, SEEK_END) != 0) return false;
    const off_t raw_size = ftello(f);
#endif
    if (raw_size < 22) return false;
    const uint64_t file_size = static_cast<uint64_t>(raw_size);

    // Locate End of Central Directory (EOCD) in the last <= 65557 bytes.
    const uint32_t tail_len = static_cast<uint32_t>(std::min<uint64_t>(file_size, 65557ULL));
    const uint64_t tail_off = file_size - tail_len;
    std::vector<uint8_t> tail;
    if (!read_file_slice(f, tail_off, tail_len, tail)) return false;

    int64_t eocd_pos = -1;
    for (int64_t i = static_cast<int64_t>(tail_len) - 22; i >= 0; --i) {
        const size_t idx = static_cast<size_t>(i);
        if (tail[idx] == 0x50 && tail[idx + 1] == 0x4B &&
            tail[idx + 2] == 0x05 && tail[idx + 3] == 0x06) {
            const uint16_t comment_len = rd_u16(tail.data() + idx + 20);
            if (idx + 22u + comment_len == tail_len) {
                eocd_pos = i;
                break;
            }
        }
    }
    if (eocd_pos < 0) return false;

    const uint8_t* eocd = tail.data() + static_cast<size_t>(eocd_pos);
    const uint32_t cd_size = rd_u32(eocd + 12);
    const uint32_t cd_offset = rd_u32(eocd + 16);
    if (cd_size == 0 || static_cast<uint64_t>(cd_offset) + cd_size > file_size || cd_size > 32u * 1024u * 1024u) {
        return false;
    }

    std::vector<uint8_t> cd;
    if (!read_file_slice(f, cd_offset, cd_size, cd)) return false;

    std::unordered_map<std::string, ZipEntryLoc> wanted;
    wanted.reserve(wanted_names.size() * 2);
    for (const auto& name : wanted_names) {
        wanted.emplace(name, ZipEntryLoc{});
    }
    size_t found_count = 0;

    size_t pos = 0;
    while (pos + 46 <= cd.size()) {
        if (rd_u32(cd.data() + pos) != 0x02014B50u) {
            return false;
        }
        const uint16_t method = rd_u16(cd.data() + pos + 10);
        const uint32_t comp_size = rd_u32(cd.data() + pos + 20);
        const uint32_t uncomp_size = rd_u32(cd.data() + pos + 24);
        const uint16_t name_len = rd_u16(cd.data() + pos + 28);
        const uint16_t extra_len = rd_u16(cd.data() + pos + 30);
        const uint16_t comment_len = rd_u16(cd.data() + pos + 32);
        const uint32_t local_off = rd_u32(cd.data() + pos + 42);

        const size_t next_pos = pos + 46u + name_len + extra_len + comment_len;
        if (next_pos > cd.size()) return false;

        std::string entry_name(reinterpret_cast<const char*>(cd.data() + pos + 46), name_len);
        auto it = wanted.find(entry_name);
        if (it != wanted.end() && it->second.uncomp_size == 0 && uncomp_size > 0) {
            it->second = {method, comp_size, uncomp_size, local_off};
            ++found_count;
            if (found_count == wanted_names.size()) break;
        }
        pos = next_pos;
    }

    if (found_count != wanted_names.size()) {
        return false;
    }

    for (const auto& name : wanted_names) {
        const ZipEntryLoc& loc = wanted[name];
        if (loc.uncomp_size == 0 || loc.uncomp_size > kMaxMeshEntryBytes || loc.comp_size > kMaxMeshEntryBytes) {
            return false;
        }
        if (static_cast<uint64_t>(loc.local_hdr_off) + 30ULL > file_size) {
            return false;
        }
        std::vector<uint8_t> lhdr;
        if (!read_file_slice(f, loc.local_hdr_off, 30, lhdr)) return false;
        if (rd_u32(lhdr.data()) != 0x04034B50u) return false;
        const uint16_t l_name_len = rd_u16(lhdr.data() + 26);
        const uint16_t l_extra_len = rd_u16(lhdr.data() + 28);
        const uint64_t data_off = static_cast<uint64_t>(loc.local_hdr_off) + 30ULL + l_name_len + l_extra_len;
        if (data_off + loc.comp_size > file_size) return false;

        std::vector<uint8_t> raw;
        if (!read_file_slice(f, data_off, loc.comp_size, raw)) return false;

        if (loc.method == 0) {
            if (loc.comp_size != loc.uncomp_size) return false;
            out_files.emplace(name, std::move(raw));
        } else if (loc.method == 8) {
            std::vector<uint8_t> inflated;
            if (!inflate_raw_deflate(raw.data(), loc.comp_size, loc.uncomp_size, inflated)) {
                return false;
            }
            out_files.emplace(name, std::move(inflated));
        } else {
            return false;
        }
    }
    return true;
}

XrQuaternionf mat3_to_quat(const double m[3][3]) {
    double qx = 0.0, qy = 0.0, qz = 0.0, qw = 1.0;
    const double trace = m[0][0] + m[1][1] + m[2][2];
    if (trace > 0.0) {
        const double s = std::sqrt(trace + 1.0) * 2.0;
        qx = (m[2][1] - m[1][2]) / s;
        qy = (m[0][2] - m[2][0]) / s;
        qz = (m[1][0] - m[0][1]) / s;
        qw = 0.25 * s;
    } else if (m[0][0] > m[1][1] && m[0][0] > m[2][2]) {
        const double s = std::sqrt(1.0 + m[0][0] - m[1][1] - m[2][2]) * 2.0;
        qx = 0.25 * s;
        qy = (m[0][1] + m[1][0]) / s;
        qz = (m[0][2] + m[2][0]) / s;
        qw = (m[2][1] - m[1][2]) / s;
    } else if (m[1][1] > m[2][2]) {
        const double s = std::sqrt(1.0 + m[1][1] - m[0][0] - m[2][2]) * 2.0;
        qx = (m[0][1] + m[1][0]) / s;
        qy = 0.25 * s;
        qz = (m[1][2] + m[2][1]) / s;
        qw = (m[0][2] - m[2][0]) / s;
    } else {
        const double s = std::sqrt(1.0 + m[2][2] - m[0][0] - m[1][1]) * 2.0;
        qx = (m[0][2] + m[2][0]) / s;
        qy = (m[1][2] + m[2][1]) / s;
        qz = 0.25 * s;
        qw = (m[1][0] - m[0][1]) / s;
    }
    const double norm = std::sqrt(qx * qx + qy * qy + qz * qz + qw * qw);
    if (norm > 1e-12) {
        qx /= norm;
        qy /= norm;
        qz /= norm;
        qw /= norm;
    } else {
        qx = qy = qz = 0.0;
        qw = 1.0;
    }
    if (qw < 0.0) {
        qx = -qx;
        qy = -qy;
        qz = -qz;
        qw = -qw;
    }
    return {
        static_cast<float>(qx),
        static_cast<float>(qy),
        static_cast<float>(qz),
        static_cast<float>(qw)
    };
}

struct DedupVertexKey {
    uint32_t bits[17]; // p(3), nrm(3), uv(2), n(1), b_idx(4), b_w(4)

    bool operator==(const DedupVertexKey& o) const {
        return std::memcmp(bits, o.bits, sizeof(bits)) == 0;
    }
};

struct DedupVertexHash {
    size_t operator()(const DedupVertexKey& k) const {
        uint64_t h = 14695981039346656037ULL;
        for (uint32_t v : k.bits) {
            h ^= static_cast<uint64_t>(v);
            h *= 1099511628211ULL;
        }
        return static_cast<size_t>(h);
    }
};

uint32_t float_bits(float v) {
    if (v == 0.0f) v = 0.0f; // canonicalize -0.0f -> +0.0f
    uint32_t b = 0;
    std::memcpy(&b, &v, sizeof(b));
    return b;
}

bool is_tip_joint(uint32_t j) {
    return j == XR_HAND_JOINT_THUMB_TIP_EXT ||
           j == XR_HAND_JOINT_INDEX_TIP_EXT ||
           j == XR_HAND_JOINT_MIDDLE_TIP_EXT ||
           j == XR_HAND_JOINT_RING_TIP_EXT ||
           j == XR_HAND_JOINT_LITTLE_TIP_EXT;
}

bool parse_single_hand(int side,
                       const std::vector<uint8_t>& face_buf,
                       const std::vector<uint8_t>& normal_buf,
                       const std::vector<uint8_t>& uv_buf,
                       const std::vector<uint8_t>& weight_buf,
                       const std::vector<uint8_t>& skel_buf,
                       HandMeshData& out) {
    out = HandMeshData{};

    // 1. Validate buffer headers & exact lengths.
    if (face_buf.size() < 8 || normal_buf.size() < 4 || uv_buf.size() < 4 || weight_buf.size() < 4) {
        return false;
    }
    const uint32_t ntri = rd_u32(face_buf.data());
    const uint32_t face_zero = rd_u32(face_buf.data() + 4);
    const uint32_t nidx = ntri * 3u;
    if (ntri == 0 || face_zero != 0 || face_buf.size() != 8u + static_cast<size_t>(nidx) * 4u) {
        return false;
    }

    const uint32_t nv = rd_u32(normal_buf.data());
    if (nv == 0 ||
        normal_buf.size() != 4u + static_cast<size_t>(nv) * 12u ||
        rd_u32(uv_buf.data()) != nv || uv_buf.size() != 4u + static_cast<size_t>(nv) * 8u ||
        rd_u32(weight_buf.data()) != nv || weight_buf.size() != 4u + static_cast<size_t>(nv) * 37u) {
        return false;
    }

    // 2. Parse skeleton (26 bones, each 204 bytes starting at offset 13).
    constexpr size_t kSkelHeader = 13;
    constexpr size_t kBoneStride = 204;
    if (skel_buf.size() < kSkelHeader + XR_HAND_JOINT_COUNT_EXT * kBoneStride) {
        return false;
    }
    const uint32_t bone_count = rd_u32(skel_buf.data());
    if (bone_count != XR_HAND_JOINT_COUNT_EXT) {
        return false;
    }

    struct RawBone {
        int32_t parent = -1;
        double  bind[16] = {};
    };
    std::array<RawBone, XR_HAND_JOINT_COUNT_EXT> bones{};
    std::array<int, XR_HAND_JOINT_COUNT_EXT> file_to_xr{};
    std::array<int, XR_HAND_JOINT_COUNT_EXT> xr_to_file{};
    file_to_xr.fill(-1);
    xr_to_file.fill(-1);

    const char* prefix = (side == 0) ? "left_" : "right_";
    const size_t prefix_len = std::strlen(prefix);

    for (uint32_t k = 0; k < XR_HAND_JOINT_COUNT_EXT; ++k) {
        const uint8_t* rec = skel_buf.data() + kSkelHeader + static_cast<size_t>(k) * kBoneStride;
        std::string name;
        name.reserve(32);
        for (size_t c = 0; c < 32; ++c) {
            const uint16_t ch = rd_u16(rec + c * 2);
            if (ch == 0) break;
            if (ch >= 128) return false;
            name.push_back(static_cast<char>(ch));
        }
        if (name.size() <= prefix_len || name.compare(0, prefix_len, prefix) != 0) {
            return false;
        }
        const std::string suffix = name.substr(prefix_len);
        int matched_xr = -1;
        for (uint32_t j = 0; j < XR_HAND_JOINT_COUNT_EXT; ++j) {
            if (suffix == kXrJointNames[j]) {
                matched_xr = static_cast<int>(j);
                break;
            }
        }
        if (matched_xr < 0 || xr_to_file[static_cast<size_t>(matched_xr)] >= 0) {
            return false;
        }
        file_to_xr[k] = matched_xr;
        xr_to_file[static_cast<size_t>(matched_xr)] = static_cast<int>(k);

        bones[k].parent = rd_i32(rec + 64);
        if (bones[k].parent < -1 || bones[k].parent >= static_cast<int32_t>(XR_HAND_JOINT_COUNT_EXT)) {
            return false;
        }
        for (size_t m = 0; m < 16; ++m) {
            const float val = rd_f32(rec + 76 + m * 4);
            if (!std::isfinite(val)) return false;
            bones[k].bind[m] = static_cast<double>(val);
        }
    }

    // 3. Deduplicate source vertices (preserving first-occurrence order) & transform into OpenXR space.
    // Global rotation G: (x, y, z) -> (-x, z, y) aligns wrist bind pose to identity (-Z fingers, +Y back of hand).
    std::unordered_map<DedupVertexKey, int16_t, DedupVertexHash> dedup_map;
    dedup_map.reserve(nv / 2 + 16);
    std::vector<int16_t> src_to_dst(nv, -1);

    out.vertex_positions.reserve(nv / 4 + 16);
    out.vertex_normals.reserve(nv / 4 + 16);
    out.vertex_uvs.reserve(nv / 4 + 16);
    out.vertex_blend_indices.reserve(nv / 4 + 16);
    out.vertex_blend_weights.reserve(nv / 4 + 16);

    for (uint32_t v = 0; v < nv; ++v) {
        const uint8_t* wrec = weight_buf.data() + 4u + static_cast<size_t>(v) * 37u;
        const uint8_t* nrec = normal_buf.data() + 4u + static_cast<size_t>(v) * 12u;
        const uint8_t* urec = uv_buf.data() + 4u + static_cast<size_t>(v) * 8u;

        const float px = rd_f32(wrec + 0);
        const float py = rd_f32(wrec + 4);
        const float pz = rd_f32(wrec + 8);
        const uint8_t n_inf = wrec[12];
        const float nx = rd_f32(nrec + 0);
        const float ny = rd_f32(nrec + 4);
        const float nz = rd_f32(nrec + 8);
        const float u  = rd_f32(urec + 0);
        const float vv = rd_f32(urec + 4);

        if (!std::isfinite(px) || !std::isfinite(py) || !std::isfinite(pz) ||
            !std::isfinite(nx) || !std::isfinite(ny) || !std::isfinite(nz) ||
            !std::isfinite(u)  || !std::isfinite(vv) ||
            n_inf < 1 || n_inf > 4) {
            return false;
        }

        uint16_t bi[4] = {0, 0, 0, 0};
        float bw[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        for (uint8_t s = 0; s < n_inf; ++s) {
            bi[s] = rd_u16(wrec + 13u + s * 6u);
            bw[s] = rd_f32(wrec + 15u + s * 6u);
            if (bi[s] >= XR_HAND_JOINT_COUNT_EXT || !std::isfinite(bw[s]) || bw[s] < 0.0f) {
                return false;
            }
        }

        DedupVertexKey key{};
        key.bits[0] = float_bits(px);
        key.bits[1] = float_bits(py);
        key.bits[2] = float_bits(pz);
        key.bits[3] = float_bits(nx);
        key.bits[4] = float_bits(ny);
        key.bits[5] = float_bits(nz);
        key.bits[6] = float_bits(u);
        key.bits[7] = float_bits(vv);
        key.bits[8] = static_cast<uint32_t>(n_inf);
        for (int s = 0; s < 4; ++s) {
            key.bits[9 + s] = static_cast<uint32_t>(bi[s]);
            key.bits[13 + s] = float_bits(bw[s]);
        }

        auto it = dedup_map.find(key);
        if (it != dedup_map.end()) {
            src_to_dst[v] = it->second;
            continue;
        }
        if (out.vertex_positions.size() >= 32767u) {
            return false; // XrHandTrackingMeshFB uses signed int16_t indices
        }
        const int16_t dst_idx = static_cast<int16_t>(out.vertex_positions.size());
        dedup_map.emplace(key, dst_idx);
        src_to_dst[v] = dst_idx;

        // Apply G: (x, y, z) -> (-x, z, y)
        out.vertex_positions.push_back({-px, pz, py});

        float gnx = -nx, gny = nz, gnz = ny;
        const float nlen = std::sqrt(gnx * gnx + gny * gny + gnz * gnz);
        if (nlen > 1e-6f) {
            gnx /= nlen;
            gny /= nlen;
            gnz /= nlen;
        } else {
            gnx = 0.0f;
            gny = 1.0f;
            gnz = 0.0f;
        }
        out.vertex_normals.push_back({gnx, gny, gnz});
        out.vertex_uvs.push_back({u, vv});

        // Sort valid influences descending by weight, map file bone -> XR joint, and normalize to sum 1.
        struct Inf {
            int16_t xr_j;
            float   w;
        };
        Inf infs[4];
        int inf_count = 0;
        for (uint8_t s = 0; s < n_inf; ++s) {
            if (bw[s] <= 0.0f) continue;
            const int16_t xrj = static_cast<int16_t>(file_to_xr[bi[s]]);
            bool merged = false;
            for (int m = 0; m < inf_count; ++m) {
                if (infs[m].xr_j == xrj) {
                    infs[m].w += bw[s];
                    merged = true;
                    break;
                }
            }
            if (!merged && inf_count < 4) {
                infs[inf_count++] = {xrj, bw[s]};
            }
        }
        if (inf_count == 0) {
            return false;
        }
        std::stable_sort(infs, infs + inf_count,
                         [](const Inf& a, const Inf& b) { return a.w > b.w; });
        double wsum = 0.0;
        for (int m = 0; m < inf_count; ++m) wsum += infs[m].w;
        if (wsum <= 1e-9) return false;

        int16_t out_bi[4] = {0, 0, 0, 0};
        float out_bw[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        for (int m = 0; m < inf_count; ++m) {
            out_bi[m] = infs[m].xr_j;
            out_bw[m] = static_cast<float>(infs[m].w / wsum);
        }
        out.vertex_blend_indices.push_back({out_bi[0], out_bi[1], out_bi[2], out_bi[3]});
        out.vertex_blend_weights.push_back({out_bw[0], out_bw[1], out_bw[2], out_bw[3]});
    }

    // 4. Remap triangle indices (CCW winding matching FB/Quest & OpenGL).
    out.indices.resize(nidx);
    for (uint32_t i = 0; i < nidx; ++i) {
        const uint32_t src_v = rd_u32(face_buf.data() + 8u + static_cast<size_t>(i) * 4u);
        if (src_v >= nv) return false;
        out.indices[i] = src_to_dst[src_v];
    }

    // 5. Convert 26 joint bind poses & parents in XrHandJointEXT order.
    out.joint_bind_poses.resize(XR_HAND_JOINT_COUNT_EXT);
    out.joint_radii.resize(XR_HAND_JOINT_COUNT_EXT);
    out.joint_parents.resize(XR_HAND_JOINT_COUNT_EXT);

    double joint_rot[XR_HAND_JOINT_COUNT_EXT][3][3];
    double joint_tr[XR_HAND_JOINT_COUNT_EXT][3];

    for (uint32_t j = 0; j < XR_HAND_JOINT_COUNT_EXT; ++j) {
        const RawBone& b = bones[static_cast<size_t>(xr_to_file[j])];

        // rows 0..2 of bind are local x/y/z axes * 0.01; apply LOCAL_TO_JOINT = diag(-1, +1, -1),
        // transpose to columns = joint axes in model space, then left-multiply by G: (x, y, z) -> (-x, z, y).
        double cols[3][3];
        for (int r = 0; r < 3; ++r) {
            const double sign = (r == 1) ? 1.0 : -1.0;
            for (int c = 0; c < 3; ++c) {
                cols[c][r] = sign * (b.bind[r * 4 + c] * 100.0);
            }
        }
        for (int c = 0; c < 3; ++c) {
            joint_rot[j][0][c] = -cols[0][c];
            joint_rot[j][1][c] =  cols[2][c];
            joint_rot[j][2][c] =  cols[1][c];
        }
        joint_tr[j][0] = -b.bind[12];
        joint_tr[j][1] =  b.bind[14];
        joint_tr[j][2] =  b.bind[13];

        out.joint_bind_poses[j].orientation = mat3_to_quat(joint_rot[j]);
        out.joint_bind_poses[j].position = {
            static_cast<float>(joint_tr[j][0]),
            static_cast<float>(joint_tr[j][1]),
            static_cast<float>(joint_tr[j][2])
        };
        out.joint_parents[j] = (b.parent < 0)
            ? XR_HAND_JOINT_MAX_ENUM_EXT
            : static_cast<XrHandJointEXT>(file_to_xr[static_cast<size_t>(b.parent)]);
    }

    // 6. Estimate per-joint radii (half palm<->back thickness along joint +Y in local neighbourhood).
    static constexpr double kWindows[3] = {0.004, 0.008, 0.012};
    for (uint32_t j = 0; j < XR_HAND_JOINT_COUNT_EXT; ++j) {
        double cx = joint_tr[j][0];
        double cy = joint_tr[j][1];
        double cz = joint_tr[j][2];
        if (is_tip_joint(j)) {
            cx += joint_rot[j][0][2] * 0.004;
            cy += joint_rot[j][1][2] * 0.004;
            cz += joint_rot[j][2][2] * 0.004;
        }

        double best_min_y = 0.0, best_max_y = 0.0;
        size_t best_count = 0;
        for (double win : kWindows) {
            double min_y = std::numeric_limits<double>::infinity();
            double max_y = -std::numeric_limits<double>::infinity();
            size_t count = 0;
            for (const auto& p : out.vertex_positions) {
                const double dx = static_cast<double>(p.x) - cx;
                const double dy = static_cast<double>(p.y) - cy;
                const double dz = static_cast<double>(p.z) - cz;
                const double lx = dx * joint_rot[j][0][0] + dy * joint_rot[j][1][0] + dz * joint_rot[j][2][0];
                const double lz = dx * joint_rot[j][0][2] + dy * joint_rot[j][1][2] + dz * joint_rot[j][2][2];
                if (std::fabs(lx) < win && std::fabs(lz) < win) {
                    const double ly = dx * joint_rot[j][0][1] + dy * joint_rot[j][1][1] + dz * joint_rot[j][2][1];
                    if (ly < min_y) min_y = ly;
                    if (ly > max_y) max_y = ly;
                    ++count;
                }
            }
            best_min_y = min_y;
            best_max_y = max_y;
            best_count = count;
            if (count >= 6) break;
        }
        if (best_count >= 2 && std::isfinite(best_min_y) && std::isfinite(best_max_y) && best_max_y > best_min_y) {
            out.joint_radii[j] = static_cast<float>(0.5 * (best_max_y - best_min_y));
        } else {
            out.joint_radii[j] = 0.010f;
        }
    }

    return out.valid();
}

struct MeshCache {
    std::mutex                         mu;
    bool                               attempted = false;
    std::string                        cached_path;
    std::shared_ptr<const HandMeshSet> meshes;
};

MeshCache& cache() {
    static MeshCache c;
    return c;
}

void ensure_loaded_locked(MeshCache& c, const std::string& apk_path) {
    if (c.attempted && c.cached_path == apk_path) {
        return;
    }
    c.attempted = true;
    c.cached_path = apk_path;
    c.meshes.reset();
    if (apk_path.empty()) {
        return;
    }
    auto loaded = std::make_shared<HandMeshSet>();
    if (load_xrshell_hand_meshes_from_apk(apk_path, *loaded)) {
        MESH_LOGI("xrshell_hand_mesh: loaded %s (L=%zu v/%zu idx, R=%zu v/%zu idx)",
                  apk_path.c_str(),
                  loaded->hand[0].vertex_positions.size(),
                  loaded->hand[0].indices.size(),
                  loaded->hand[1].vertex_positions.size(),
                  loaded->hand[1].indices.size());
        c.meshes = std::move(loaded);
    } else {
        MESH_LOGW("xrshell_hand_mesh: unavailable from %s", apk_path.c_str());
    }
}

} // namespace

bool load_xrshell_hand_meshes_from_apk(const std::string& apk_path, HandMeshSet& out) {
    out = HandMeshSet{};

    static const std::vector<std::string> kWanted = {
        "assets/mesh/HAND_L_OpenXR.MESH/face",
        "assets/mesh/HAND_L_OpenXR.MESH/normal",
        "assets/mesh/HAND_L_OpenXR.MESH/uv_0",
        "assets/mesh/HAND_L_OpenXR.MESH/weight",
        "assets/mesh/HAND_L_OpenXR.MESH/skeleton/skeleton",
        "assets/mesh/HAND_R_OpenXR.MESH/face",
        "assets/mesh/HAND_R_OpenXR.MESH/normal",
        "assets/mesh/HAND_R_OpenXR.MESH/uv_0",
        "assets/mesh/HAND_R_OpenXR.MESH/weight",
        "assets/mesh/HAND_R_OpenXR.MESH/skeleton/skeleton",
    };

    std::unordered_map<std::string, std::vector<uint8_t>> files;
    if (!extract_zip_entries(apk_path, kWanted, files)) {
        return false;
    }

    for (int side = 0; side < 2; ++side) {
        const std::string base = (side == 0)
            ? "assets/mesh/HAND_L_OpenXR.MESH/"
            : "assets/mesh/HAND_R_OpenXR.MESH/";
        if (!parse_single_hand(
                side,
                files[base + "face"],
                files[base + "normal"],
                files[base + "uv_0"],
                files[base + "weight"],
                files[base + "skeleton/skeleton"],
                out.hand[side])) {
            out = HandMeshSet{};
            return false;
        }
    }

    out.loaded = true;
    return true;
}

bool is_cached_hand_mesh_available(const std::string& apk_path) {
    MeshCache& c = cache();
    std::lock_guard<std::mutex> lk(c.mu);
    ensure_loaded_locked(c, apk_path);
    return c.meshes != nullptr && c.meshes->loaded;
}

std::shared_ptr<const HandMeshSet> get_cached_hand_mesh_set(const std::string& apk_path) {
    MeshCache& c = cache();
    std::lock_guard<std::mutex> lk(c.mu);
    ensure_loaded_locked(c, apk_path);
    return c.meshes;
}

void reset_cached_hand_meshes_for_test() {
    MeshCache& c = cache();
    std::lock_guard<std::mutex> lk(c.mu);
    c.attempted = false;
    c.cached_path.clear();
    c.meshes.reset();
}

} // namespace pico_mm_xr
