#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "openxr_min.h"

namespace pico_mm_xr {

constexpr const char* kDefaultXrshellApkPath = "/system/priv-app/XRShell/XRShell.apk";

struct HandMeshData {
    std::vector<XrPosef>        joint_bind_poses;
    std::vector<float>          joint_radii;
    std::vector<XrHandJointEXT> joint_parents;

    std::vector<XrVector3f>     vertex_positions;
    std::vector<XrVector3f>     vertex_normals;
    std::vector<XrVector2f>     vertex_uvs;
    std::vector<XrVector4sFB>   vertex_blend_indices;
    std::vector<XrVector4f>     vertex_blend_weights;

    std::vector<int16_t>        indices;

    bool valid() const {
        return joint_bind_poses.size() == XR_HAND_JOINT_COUNT_EXT &&
               joint_radii.size() == XR_HAND_JOINT_COUNT_EXT &&
               joint_parents.size() == XR_HAND_JOINT_COUNT_EXT &&
               !vertex_positions.empty() &&
               vertex_normals.size() == vertex_positions.size() &&
               vertex_uvs.size() == vertex_positions.size() &&
               vertex_blend_indices.size() == vertex_positions.size() &&
               vertex_blend_weights.size() == vertex_positions.size() &&
               !indices.empty() &&
               (indices.size() % 3) == 0;
    }
};

struct HandMeshSet {
    bool         loaded = false;
    HandMeshData hand[2]; // 0 = left, 1 = right
};

// Parse both left & right OpenXR hand meshes directly from a PICO XRShell APK on disk.
// Supports both STORED (method 0) and DEFLATED (method 8, when zlib is available) ZIP entries.
bool load_xrshell_hand_meshes_from_apk(const std::string& apk_path, HandMeshSet& out);

// Cached accessors used by mm_layer.cpp. Lazy-loaded once per apk_path and thread-safe.
bool is_cached_hand_mesh_available(const std::string& apk_path);
std::shared_ptr<const HandMeshSet> get_cached_hand_mesh_set(const std::string& apk_path);
void reset_cached_hand_meshes_for_test();

} // namespace pico_mm_xr
