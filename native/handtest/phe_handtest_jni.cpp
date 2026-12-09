// Native OpenXR VR live diagnostic & verification engine for PicoHandEnhance companion APK.
// Runs inside HandTestActivity (dedicated :xrtest VR process) as a standard untrusted_app,
// consuming all 5 OpenXR extensions through /system/lib64/libopenxr_forwardloader.so:
//   - XR_FB_hand_tracking_aim (v2)
//   - XR_FB_hand_tracking_mesh (v3)
//   - XR_EXT_hand_tracking_data_source (v1)
//   - XR_META_hand_tracking_microgestures (v1)
//   - XR_META_simultaneous_hands_and_controllers (v1)
//
// Performance & Visual Architecture:
//   - 90 Hz stereo GLES 3.0 Projection Layer renders GPU-skinned real PICO 3D hands from
//     XR_FB_hand_tracking_mesh (with automatic 26-joint skeleton fallback if mesh ext is off),
//     pinch glow, microgesture pulse, 3D Aim ray beams, 3D controller markers, and spatial floor grid.
//   - Asynchronous background HUD worker thread renders the 2D diagnostic Canvas into a double-buffered
//     RGBA buffer and uploads to the OpenXR Quad layer without ever stalling the 90 Hz VR render loop.

#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <android/bitmap.h>
#include <android/log.h>
#include <dlfcn.h>
#include <jni.h>
#include <sys/system_properties.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "openxr_min.h"

#define HTV_LOGI(...) __android_log_print(ANDROID_LOG_INFO, "PHE_HandTest", __VA_ARGS__)
#define HTV_LOGW(...) __android_log_print(ANDROID_LOG_WARN, "PHE_HandTest", __VA_ARGS__)
#define HTV_LOGE(...) __android_log_print(ANDROID_LOG_ERROR, "PHE_HandTest", __VA_ARGS__)

namespace {

constexpr XrStructureType XR_TYPE_SYSTEM_GET_INFO                        = 4;
constexpr XrStructureType XR_TYPE_VIEW_LOCATE_INFO                       = 6;
constexpr XrStructureType XR_TYPE_VIEW                                   = 7;
constexpr XrStructureType XR_TYPE_SESSION_CREATE_INFO                    = 8;
constexpr XrStructureType XR_TYPE_SWAPCHAIN_CREATE_INFO                  = 9;
constexpr XrStructureType XR_TYPE_SESSION_BEGIN_INFO                     = 10;
constexpr XrStructureType XR_TYPE_VIEW_STATE                             = 11;
constexpr XrStructureType XR_TYPE_FRAME_END_INFO                         = 12;
constexpr XrStructureType XR_TYPE_EVENT_DATA_BUFFER                      = 16;
constexpr XrStructureType XR_TYPE_FRAME_WAIT_INFO                        = 33;
constexpr XrStructureType XR_TYPE_COMPOSITION_LAYER_PROJECTION           = 35;
constexpr XrStructureType XR_TYPE_COMPOSITION_LAYER_QUAD                 = 36;
constexpr XrStructureType XR_TYPE_REFERENCE_SPACE_CREATE_INFO            = 37;
constexpr XrStructureType XR_TYPE_FRAME_STATE                            = 44;
constexpr XrStructureType XR_TYPE_FRAME_BEGIN_INFO                       = 46;
constexpr XrStructureType XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW      = 48;
constexpr XrStructureType XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO           = 55;
constexpr XrStructureType XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO              = 56;
constexpr XrStructureType XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO           = 57;
constexpr XrStructureType XR_TYPE_INSTANCE_CREATE_INFO_ANDROID_KHR       = 1000008000;
constexpr XrStructureType XR_TYPE_GRAPHICS_BINDING_OPENGL_ES_ANDROID_KHR = 1000024001;
constexpr XrStructureType XR_TYPE_SWAPCHAIN_IMAGE_OPENGL_ES_KHR          = 1000024002;
constexpr XrStructureType XR_TYPE_GRAPHICS_REQUIREMENTS_OPENGL_ES_KHR    = 1000024003;

constexpr uint32_t XR_LOADER_INTERFACE_STRUCT_LOADER_INFO     = 1;
constexpr uint32_t XR_LOADER_INFO_STRUCT_VERSION              = 1;
constexpr uint32_t XR_LOADER_INTERFACE_STRUCT_RUNTIME_REQUEST = 3;
constexpr uint32_t XR_RUNTIME_INFO_STRUCT_VERSION             = 1;

typedef int64_t  XrDuration;
typedef uint64_t XrSwapchain;

constexpr int32_t XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY = 1;
constexpr int32_t XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO = 2;
constexpr int32_t XR_REFERENCE_SPACE_TYPE_VIEW = 1;
constexpr int32_t XR_REFERENCE_SPACE_TYPE_LOCAL = 2;
constexpr int32_t XR_ENVIRONMENT_BLEND_MODE_OPAQUE = 1;
constexpr int32_t XR_EYE_VISIBILITY_BOTH = 0;

constexpr int32_t XR_SESSION_STATE_IDLE = 1;
constexpr int32_t XR_SESSION_STATE_READY = 2;
constexpr int32_t XR_SESSION_STATE_STOPPING = 6;
constexpr int32_t XR_SESSION_STATE_LOSS_PENDING = 7;
constexpr int32_t XR_SESSION_STATE_EXITING = 8;

constexpr XrFlags64 XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT = 0x00000001ULL;
constexpr XrFlags64 XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT     = 0x00000010ULL;
constexpr XrFlags64 XR_SWAPCHAIN_USAGE_SAMPLED_BIT          = 0x00000020ULL;
constexpr XrFlags64 XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT = 0x00000002ULL;
constexpr XrDuration XR_INFINITE_DURATION = 0x7fffffffffffffffLL;

struct XrInstanceCreateInfoAndroidKHR {
    XrStructureType type;
    const void*     next;
    void*           applicationVM;
    void*           applicationActivity;
};

struct XrOffset2Di { int32_t x; int32_t y; };
struct XrExtent2Di { int32_t width; int32_t height; };
struct XrRect2Di   { XrOffset2Di offset; XrExtent2Di extent; };
struct XrExtent2Df { float width; float height; };
struct XrFovf      { float angleLeft; float angleRight; float angleUp; float angleDown; };

struct XrSystemGetInfo { XrStructureType type; const void* next; int32_t formFactor; };
struct XrSystemHandTrackingPropertiesEXT { XrStructureType type; void* next; XrBool32 supportsHandTracking; };
struct XrGraphicsRequirementsOpenGLESKHR { XrStructureType type; void* next; XrVersion minApiVersionSupported; XrVersion maxApiVersionSupported; };
struct XrGraphicsBindingOpenGLESAndroidKHR { XrStructureType type; const void* next; EGLDisplay display; EGLConfig config; EGLContext context; };
struct XrSessionCreateInfo { XrStructureType type; const void* next; XrFlags64 createFlags; XrSystemId systemId; };
struct XrSessionBeginInfo { XrStructureType type; const void* next; int32_t primaryViewConfigurationType; };
struct XrReferenceSpaceCreateInfo { XrStructureType type; const void* next; int32_t referenceSpaceType; XrPosef poseInReferenceSpace; };
struct XrViewConfigurationView {
    XrStructureType type; void* next;
    uint32_t recommendedImageRectWidth; uint32_t maxImageRectWidth;
    uint32_t recommendedImageRectHeight; uint32_t maxImageRectHeight;
    uint32_t recommendedSwapchainSampleCount; uint32_t maxSwapchainSampleCount;
};
struct XrSwapchainCreateInfo {
    XrStructureType type; const void* next;
    XrFlags64 createFlags; XrFlags64 usageFlags;
    int64_t format; uint32_t sampleCount; uint32_t width; uint32_t height;
    uint32_t faceCount; uint32_t arraySize; uint32_t mipCount;
};
struct XrSwapchainImageBaseHeader { XrStructureType type; void* next; };
struct XrSwapchainImageOpenGLESKHR { XrStructureType type; void* next; uint32_t image; };
struct XrSwapchainImageAcquireInfo { XrStructureType type; const void* next; };
struct XrSwapchainImageWaitInfo { XrStructureType type; const void* next; XrDuration timeout; };
struct XrSwapchainImageReleaseInfo { XrStructureType type; const void* next; };
struct XrSwapchainSubImage { XrSwapchain swapchain; XrRect2Di imageRect; uint32_t imageArrayIndex; };
struct XrFrameWaitInfo { XrStructureType type; const void* next; };
struct XrFrameState { XrStructureType type; void* next; XrTime predictedDisplayTime; XrDuration predictedDisplayPeriod; XrBool32 shouldRender; };
struct XrFrameBeginInfo { XrStructureType type; const void* next; };
struct XrCompositionLayerBaseHeader { XrStructureType type; const void* next; XrFlags64 layerFlags; XrSpace space; };
struct XrFrameEndInfo {
    XrStructureType type; const void* next;
    XrTime displayTime; int32_t environmentBlendMode;
    uint32_t layerCount; const XrCompositionLayerBaseHeader* const* layers;
};
struct XrViewLocateInfo { XrStructureType type; const void* next; int32_t viewConfigurationType; XrTime displayTime; XrSpace space; };
struct XrViewState { XrStructureType type; void* next; XrFlags64 viewStateFlags; };
struct XrView { XrStructureType type; void* next; XrPosef pose; XrFovf fov; };
struct XrCompositionLayerProjectionView { XrStructureType type; const void* next; XrPosef pose; XrFovf fov; XrSwapchainSubImage subImage; };
struct XrCompositionLayerProjection { XrStructureType type; const void* next; XrFlags64 layerFlags; XrSpace space; uint32_t viewCount; const XrCompositionLayerProjectionView* views; };
struct XrCompositionLayerQuad { XrStructureType type; const void* next; XrFlags64 layerFlags; XrSpace space; int32_t eyeVisibility; XrSwapchainSubImage subImage; XrPosef pose; XrExtent2Df size; };

typedef XrResult (XRAPI_PTR *PFN_xrGetSystem)(XrInstance, const XrSystemGetInfo*, XrSystemId*);
typedef XrResult (XRAPI_PTR *PFN_xrGetOpenGLESGraphicsRequirementsKHR)(XrInstance, XrSystemId, XrGraphicsRequirementsOpenGLESKHR*);
typedef XrResult (XRAPI_PTR *PFN_xrBeginSession)(XrSession, const XrSessionBeginInfo*);
typedef XrResult (XRAPI_PTR *PFN_xrEndSession)(XrSession);
typedef XrResult (XRAPI_PTR *PFN_xrEnumerateViewConfigurationViews)(XrInstance, XrSystemId, int32_t, uint32_t, uint32_t*, XrViewConfigurationView*);
typedef XrResult (XRAPI_PTR *PFN_xrEnumerateSwapchainFormats)(XrSession, uint32_t, uint32_t*, int64_t*);
typedef XrResult (XRAPI_PTR *PFN_xrCreateSwapchain)(XrSession, const XrSwapchainCreateInfo*, XrSwapchain*);
typedef XrResult (XRAPI_PTR *PFN_xrDestroySwapchain)(XrSwapchain);
typedef XrResult (XRAPI_PTR *PFN_xrEnumerateSwapchainImages)(XrSwapchain, uint32_t, uint32_t*, XrSwapchainImageBaseHeader*);
typedef XrResult (XRAPI_PTR *PFN_xrAcquireSwapchainImage)(XrSwapchain, const XrSwapchainImageAcquireInfo*, uint32_t*);
typedef XrResult (XRAPI_PTR *PFN_xrWaitSwapchainImage)(XrSwapchain, const XrSwapchainImageWaitInfo*);
typedef XrResult (XRAPI_PTR *PFN_xrReleaseSwapchainImage)(XrSwapchain, const XrSwapchainImageReleaseInfo*);
typedef XrResult (XRAPI_PTR *PFN_xrWaitFrame)(XrSession, const XrFrameWaitInfo*, XrFrameState*);
typedef XrResult (XRAPI_PTR *PFN_xrBeginFrame)(XrSession, const XrFrameBeginInfo*);
typedef XrResult (XRAPI_PTR *PFN_xrEndFrame)(XrSession, const XrFrameEndInfo*);
typedef XrResult (XRAPI_PTR *PFN_xrLocateViews)(XrSession, const XrViewLocateInfo*, XrViewState*, uint32_t, uint32_t*, XrView*);

std::atomic<bool> g_stop_requested{false};
std::atomic<bool> g_recenter_requested{false};

int64_t mono_ms() {
    struct timespec ts {};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000LL + static_cast<int64_t>(ts.tv_nsec) / 1000000LL;
}

template <typename Fn>
Fn gp(PFN_xrGetInstanceProcAddr gipa, XrInstance inst, const char* name) {
    PFN_xrVoidFunction fn = nullptr;
    if (!gipa || gipa(inst, name, &fn) != XR_SUCCESS) return nullptr;
    return reinterpret_cast<Fn>(fn);
}

// ============================================================================
// Compact 3D Math Helpers (column-major 4x4 matrices for GLES 3.0)
// ============================================================================
XrVector3f v_add(const XrVector3f& a, const XrVector3f& b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
XrVector3f v_sub(const XrVector3f& a, const XrVector3f& b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
XrVector3f v_mul(const XrVector3f& a, float s) { return {a.x * s, a.y * s, a.z * s}; }
float      v_dot(const XrVector3f& a, const XrVector3f& b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
float      v_len(const XrVector3f& a) { return std::sqrt(v_dot(a, a)); }
XrVector3f v_cross(const XrVector3f& a, const XrVector3f& b) {
    return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
}
XrVector3f v_norm(const XrVector3f& a) {
    const float l = v_len(a);
    return (l > 1e-6f) ? v_mul(a, 1.0f / l) : XrVector3f{0.0f, 1.0f, 0.0f};
}

XrVector3f quat_rotate(const XrQuaternionf& q, const XrVector3f& v) {
    const float tx = 2.0f * (q.y * v.z - q.z * v.y);
    const float ty = 2.0f * (q.z * v.x - q.x * v.z);
    const float tz = 2.0f * (q.x * v.y - q.y * v.x);
    return {
        v.x + q.w * tx + (q.y * tz - q.z * ty),
        v.y + q.w * ty + (q.z * tx - q.x * tz),
        v.z + q.w * tz + (q.x * ty - q.y * tx),
    };
}

struct Mat4 { float m[16]; };

Mat4 mat4_mul(const Mat4& a, const Mat4& b) {
    Mat4 r{};
    for (int col = 0; col < 4; ++col) {
        for (int row = 0; row < 4; ++row) {
            r.m[col * 4 + row] =
                a.m[0 * 4 + row] * b.m[col * 4 + 0] +
                a.m[1 * 4 + row] * b.m[col * 4 + 1] +
                a.m[2 * 4 + row] * b.m[col * 4 + 2] +
                a.m[3 * 4 + row] * b.m[col * 4 + 3];
        }
    }
    return r;
}

Mat4 mat4_proj(const XrFovf& fov, float zn, float zf) {
    const float l = std::tan(fov.angleLeft);
    const float r = std::tan(fov.angleRight);
    const float d = std::tan(fov.angleDown);
    const float u = std::tan(fov.angleUp);
    const float w = std::max(1e-4f, r - l);
    const float h = std::max(1e-4f, u - d);
    Mat4 out{};
    out.m[0]  = 2.0f / w;
    out.m[5]  = 2.0f / h;
    out.m[8]  = (r + l) / w;
    out.m[9]  = (u + d) / h;
    out.m[10] = -(zf + zn) / (zf - zn);
    out.m[11] = -1.0f;
    out.m[14] = -(2.0f * zf * zn) / (zf - zn);
    return out;
}

Mat4 mat4_view_from_pose(const XrPosef& p) {
    const XrVector3f rx = quat_rotate(p.orientation, {1.0f, 0.0f, 0.0f});
    const XrVector3f ry = quat_rotate(p.orientation, {0.0f, 1.0f, 0.0f});
    const XrVector3f rz = quat_rotate(p.orientation, {0.0f, 0.0f, 1.0f});
    Mat4 out{};
    out.m[0] = rx.x; out.m[1] = ry.x; out.m[2]  = rz.x; out.m[3]  = 0.0f;
    out.m[4] = rx.y; out.m[5] = ry.y; out.m[6]  = rz.y; out.m[7]  = 0.0f;
    out.m[8] = rx.z; out.m[9] = ry.z; out.m[10] = rz.z; out.m[11] = 0.0f;
    out.m[12] = -v_dot(rx, p.position);
    out.m[13] = -v_dot(ry, p.position);
    out.m[14] = -v_dot(rz, p.position);
    out.m[15] = 1.0f;
    return out;
}

Mat4 mat4_sphere(const XrVector3f& pos, float rad) {
    Mat4 out{};
    out.m[0] = rad; out.m[5] = rad; out.m[10] = rad; out.m[15] = 1.0f;
    out.m[12] = pos.x; out.m[13] = pos.y; out.m[14] = pos.z;
    return out;
}

// Build model matrix orienting a unit +Y cylinder (y in [0, 1], radius 1) from a to b.
Mat4 mat4_bone(const XrVector3f& a, const XrVector3f& b, float rad) {
    const XrVector3f d = v_sub(b, a);
    const float len = v_len(d);
    if (len < 1e-5f) return mat4_sphere(a, 0.0f);
    const XrVector3f y = v_mul(d, 1.0f / len);
    const XrVector3f ref = (std::fabs(y.y) < 0.9f) ? XrVector3f{0.0f, 1.0f, 0.0f} : XrVector3f{1.0f, 0.0f, 0.0f};
    const XrVector3f x = v_norm(v_cross(ref, y));
    const XrVector3f z = v_cross(x, y);
    Mat4 out{};
    out.m[0]  = x.x * rad; out.m[1]  = x.y * rad; out.m[2]  = x.z * rad; out.m[3]  = 0.0f;
    out.m[4]  = y.x * len; out.m[5]  = y.y * len; out.m[6]  = y.z * len; out.m[7]  = 0.0f;
    out.m[8]  = z.x * rad; out.m[9]  = z.y * rad; out.m[10] = z.z * rad; out.m[11] = 0.0f;
    out.m[12] = a.x;       out.m[13] = a.y;       out.m[14] = a.z;       out.m[15] = 1.0f;
    return out;
}

Mat4 mat4_pose_scale(const XrPosef& p, float sx, float sy, float sz) {
    const XrVector3f rx = quat_rotate(p.orientation, {sx, 0.0f, 0.0f});
    const XrVector3f ry = quat_rotate(p.orientation, {0.0f, sy, 0.0f});
    const XrVector3f rz = quat_rotate(p.orientation, {0.0f, 0.0f, sz});
    Mat4 out{};
    out.m[0]  = rx.x; out.m[1]  = rx.y; out.m[2]  = rx.z; out.m[3]  = 0.0f;
    out.m[4]  = ry.x; out.m[5]  = ry.y; out.m[6]  = ry.z; out.m[7]  = 0.0f;
    out.m[8]  = rz.x; out.m[9]  = rz.y; out.m[10] = rz.z; out.m[11] = 0.0f;
    out.m[12] = p.position.x; out.m[13] = p.position.y; out.m[14] = p.position.z; out.m[15] = 1.0f;
    return out;
}

Mat4 mat4_from_pose(const XrPosef& p) {
    return mat4_pose_scale(p, 1.0f, 1.0f, 1.0f);
}

bool intersect_ray_quad(
    const XrPosef& aim_pose,
    const XrPosef& quad_pose,
    const XrExtent2Df& quad_size,
    float& out_u,
    float& out_v,
    XrVector3f& out_hit) {
    const XrVector3f ray_dir = quat_rotate(aim_pose.orientation, {0.0f, 0.0f, -1.0f});
    const XrVector3f quad_normal = quat_rotate(quad_pose.orientation, {0.0f, 0.0f, 1.0f});
    const float denom = v_dot(ray_dir, quad_normal);
    if (std::fabs(denom) < 1e-4f) return false;
    const XrVector3f diff = v_sub(quad_pose.position, aim_pose.position);
    const float t = v_dot(diff, quad_normal) / denom;
    if (t <= 0.05f || t > 6.0f) return false;
    const XrVector3f hit = v_add(aim_pose.position, v_mul(ray_dir, t));
    const XrVector3f rel = v_sub(hit, quad_pose.position);
    const XrVector3f q_right = quat_rotate(quad_pose.orientation, {1.0f, 0.0f, 0.0f});
    const XrVector3f q_up    = quat_rotate(quad_pose.orientation, {0.0f, 1.0f, 0.0f});
    const float u = 0.5f + v_dot(rel, q_right) / quad_size.width;
    const float v = 0.5f - v_dot(rel, q_up) / quad_size.height;
    if (u < -0.05f || u > 1.05f || v < -0.05f || v > 1.05f) return false;
    out_u = std::clamp(u, 0.0f, 1.0f);
    out_v = std::clamp(v, 0.0f, 1.0f);
    out_hit = hit;
    return true;
}

std::string short_profile_name(const std::string& full) {
    if (full.empty()) return "NONE";
    const size_t pos = full.rfind('/');
    return (pos == std::string::npos) ? full : full.substr(pos + 1);
}

int hit_test_button(float u, float v) {
    if (v >= 0.895f && v <= 0.965f) {
        if (u >= 0.58f && u <= 0.77f) return 1; // Recenter
        if (u >= 0.79f && u <= 0.97f) return 2; // Exit
    }
    return 0;
}

// ============================================================================
// Lightweight 90 FPS GLES 3.0 3D Hand + Ray + Controller + Grid Renderer
// ============================================================================
struct VertexPN { float px, py, pz, nx, ny, nz; };
struct SkinVertex {
    float px, py, pz;
    float nx, ny, nz;
    float j0, j1, j2, j3;
    float w0, w1, w2, w3;
};

struct HandVisualFrame {
    bool joints_active = false;
    XrHandJointLocationEXT joints[XR_HAND_JOINT_COUNT_EXT]{};
    bool aim_valid = false;
    XrPosef aim_pose{};
    bool aim_hit_valid = false;
    XrVector3f aim_hit{};
    uint64_t aim_status = 0;
    float pinch[4] = {};
    float mg_pulse = 0.0f;
    bool ctrl_tracked = false;
    XrPosef ctrl_pose{};
};

// Anatomical OpenXR 26-joint skeleton bone segments
constexpr std::pair<int, int> kHandBones[] = {
    // Wrist -> Palm + Metacarpals
    {1, 0}, {1, 2}, {1, 6}, {1, 11}, {1, 16}, {1, 21},
    // Thumb
    {2, 3}, {3, 4}, {4, 5},
    // Index
    {6, 7}, {7, 8}, {8, 9}, {9, 10},
    // Middle
    {11, 12}, {12, 13}, {13, 14}, {14, 15},
    // Ring
    {16, 17}, {17, 18}, {18, 19}, {19, 20},
    // Little
    {21, 22}, {22, 23}, {23, 24}, {24, 25},
    // Palm knuckle bridge for solid silhouette
    {7, 12}, {12, 17}, {17, 22},
};

class StereoRenderer3D {
public:
    bool init(uint32_t eye_w, uint32_t eye_h) {
        eye_w_ = eye_w;
        eye_h_ = eye_h;
        static const char* kVS =
            "#version 300 es\n"
            "layout(location=0) in vec3 aPos;\n"
            "layout(location=1) in vec3 aNorm;\n"
            "uniform mat4 uVP;\n"
            "uniform mat4 uModel;\n"
            "out vec3 vNorm;\n"
            "void main() {\n"
            "  vec4 wp = uModel * vec4(aPos, 1.0);\n"
            "  vNorm = mat3(uModel) * aNorm;\n"
            "  gl_Position = uVP * wp;\n"
            "}\n";
        static const char* kFS =
            "#version 300 es\n"
            "precision mediump float;\n"
            "in vec3 vNorm;\n"
            "uniform vec4 uColor;\n"
            "uniform float uUnlit;\n"
            "out vec4 oCol;\n"
            "void main() {\n"
            "  vec3 n = normalize(vNorm);\n"
            "  vec3 l1 = normalize(vec3(0.35, 0.85, 0.45));\n"
            "  vec3 l2 = normalize(vec3(-0.5, -0.3, 0.8));\n"
            "  float diff = max(dot(n, l1), 0.0) * 0.78 + max(dot(n, l2), 0.0) * 0.22 + 0.28;\n"
            "  vec3 lit = uColor.rgb * min(diff, 1.25);\n"
            "  oCol = vec4(mix(lit, uColor.rgb, uUnlit), uColor.a);\n"
            "}\n";

        GLuint vs = compile(GL_VERTEX_SHADER, kVS);
        GLuint fs = compile(GL_FRAGMENT_SHADER, kFS);
        if (!vs || !fs) return false;
        prog_ = glCreateProgram();
        glAttachShader(prog_, vs);
        glAttachShader(prog_, fs);
        glLinkProgram(prog_);
        glDeleteShader(vs);
        glDeleteShader(fs);
        GLint linked = 0;
        glGetProgramiv(prog_, GL_LINK_STATUS, &linked);
        if (!linked) return false;

        u_vp_    = glGetUniformLocation(prog_, "uVP");
        u_model_ = glGetUniformLocation(prog_, "uModel");
        u_color_ = glGetUniformLocation(prog_, "uColor");
        u_unlit_ = glGetUniformLocation(prog_, "uUnlit");

        // GPU Linear-Blend Skinning program for XR_FB_hand_tracking_mesh (26 joints)
        static const char* kSkinVS =
            "#version 300 es\n"
            "layout(location=0) in vec3 aPos;\n"
            "layout(location=1) in vec3 aNorm;\n"
            "layout(location=2) in vec4 aJoints;\n"
            "layout(location=3) in vec4 aWeights;\n"
            "uniform mat4 uVP;\n"
            "uniform mat4 uSkin[26];\n"
            "out vec3 vWorldPos;\n"
            "out vec3 vNorm;\n"
            "void main() {\n"
            "  mat4 sm =\n"
            "    uSkin[int(aJoints.x + 0.5)] * aWeights.x +\n"
            "    uSkin[int(aJoints.y + 0.5)] * aWeights.y +\n"
            "    uSkin[int(aJoints.z + 0.5)] * aWeights.z +\n"
            "    uSkin[int(aJoints.w + 0.5)] * aWeights.w;\n"
            "  vec4 wp = sm * vec4(aPos, 1.0);\n"
            "  vWorldPos = wp.xyz;\n"
            "  vNorm = mat3(sm) * aNorm;\n"
            "  gl_Position = uVP * wp;\n"
            "}\n";
        static const char* kSkinFS =
            "#version 300 es\n"
            "precision mediump float;\n"
            "in vec3 vWorldPos;\n"
            "in vec3 vNorm;\n"
            "uniform vec3 uEyePos;\n"
            "uniform vec4 uColor;\n"
            "uniform vec4 uRimColor;\n"
            "out vec4 oCol;\n"
            "void main() {\n"
            "  vec3 n = normalize(vNorm);\n"
            "  vec3 v = normalize(uEyePos - vWorldPos);\n"
            "  vec3 l1 = normalize(vec3(0.35, 0.85, 0.45));\n"
            "  vec3 l2 = normalize(vec3(-0.55, -0.25, 0.78));\n"
            "  float diff = max(dot(n, l1), 0.0) * 0.72 + max(dot(n, l2), 0.0) * 0.24 + 0.24;\n"
            "  float fres = pow(1.0 - clamp(abs(dot(n, v)), 0.0, 1.0), 2.3);\n"
            "  vec3 col = uColor.rgb * min(diff, 1.18) + uRimColor.rgb * (fres * 0.78);\n"
            "  oCol = vec4(col, uColor.a);\n"
            "}\n";

        GLuint svs = compile(GL_VERTEX_SHADER, kSkinVS);
        GLuint sfs = compile(GL_FRAGMENT_SHADER, kSkinFS);
        if (svs && sfs) {
            skin_prog_ = glCreateProgram();
            glAttachShader(skin_prog_, svs);
            glAttachShader(skin_prog_, sfs);
            glLinkProgram(skin_prog_);
            glDeleteShader(svs);
            glDeleteShader(sfs);
            GLint slinked = 0;
            glGetProgramiv(skin_prog_, GL_LINK_STATUS, &slinked);
            if (slinked) {
                su_vp_     = glGetUniformLocation(skin_prog_, "uVP");
                su_skin_   = glGetUniformLocation(skin_prog_, "uSkin");
                su_eyepos_ = glGetUniformLocation(skin_prog_, "uEyePos");
                su_color_  = glGetUniformLocation(skin_prog_, "uColor");
                su_rim_    = glGetUniformLocation(skin_prog_, "uRimColor");
            } else {
                glDeleteProgram(skin_prog_);
                skin_prog_ = 0;
            }
        } else {
            if (svs) glDeleteShader(svs);
            if (sfs) glDeleteShader(sfs);
        }

        build_sphere_mesh();
        build_cylinder_mesh();
        build_grid_mesh();

        glGenFramebuffers(1, &fbo_);
        glGenRenderbuffers(1, &depth_rb_);
        glBindRenderbuffer(GL_RENDERBUFFER, depth_rb_);
        glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT24,
                              static_cast<GLsizei>(eye_w_), static_cast<GLsizei>(eye_h_));
        glBindRenderbuffer(GL_RENDERBUFFER, 0);
        return true;
    }

    bool upload_hand_mesh(int side,
                          const XrPosef* bind_poses,
                          uint32_t joint_count,
                          const XrVector3f* positions,
                          const XrVector3f* normals,
                          const XrVector4sFB* blend_indices,
                          const XrVector4f* blend_weights,
                          uint32_t vertex_count,
                          const int16_t* indices,
                          uint32_t index_count) {
        if ((side != 0 && side != 1) || !skin_prog_ ||
            joint_count != XR_HAND_JOINT_COUNT_EXT || vertex_count == 0 || index_count == 0) {
            return false;
        }
        auto& hm = hand_mesh_[side];
        if (hm.vao) { glDeleteVertexArrays(1, &hm.vao); hm.vao = 0; }
        if (hm.vbo) { glDeleteBuffers(1, &hm.vbo); hm.vbo = 0; }
        if (hm.ebo) { glDeleteBuffers(1, &hm.ebo); hm.ebo = 0; }

        for (uint32_t j = 0; j < XR_HAND_JOINT_COUNT_EXT; ++j) {
            hm.inv_bind[j] = mat4_view_from_pose(bind_poses[j]);
        }

        std::vector<SkinVertex> verts(vertex_count);
        for (uint32_t v = 0; v < vertex_count; ++v) {
            verts[v] = {
                positions[v].x, positions[v].y, positions[v].z,
                normals[v].x,   normals[v].y,   normals[v].z,
                static_cast<float>(std::clamp<int>(blend_indices[v].x, 0, 25)),
                static_cast<float>(std::clamp<int>(blend_indices[v].y, 0, 25)),
                static_cast<float>(std::clamp<int>(blend_indices[v].z, 0, 25)),
                static_cast<float>(std::clamp<int>(blend_indices[v].w, 0, 25)),
                blend_weights[v].x, blend_weights[v].y, blend_weights[v].z, blend_weights[v].w,
            };
        }
        std::vector<uint16_t> idx16(index_count);
        for (uint32_t i = 0; i < index_count; ++i) {
            idx16[i] = static_cast<uint16_t>(std::max<int16_t>(0, indices[i]));
        }

        glGenVertexArrays(1, &hm.vao);
        glGenBuffers(1, &hm.vbo);
        glGenBuffers(1, &hm.ebo);
        glBindVertexArray(hm.vao);
        glBindBuffer(GL_ARRAY_BUFFER, hm.vbo);
        glBufferData(GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(verts.size() * sizeof(SkinVertex)),
                     verts.data(), GL_STATIC_DRAW);
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, hm.ebo);
        glBufferData(GL_ELEMENT_ARRAY_BUFFER, static_cast<GLsizeiptr>(idx16.size() * sizeof(uint16_t)),
                     idx16.data(), GL_STATIC_DRAW);
        glEnableVertexAttribArray(0);
        glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, sizeof(SkinVertex), reinterpret_cast<void*>(0));
        glEnableVertexAttribArray(1);
        glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, sizeof(SkinVertex), reinterpret_cast<void*>(3 * sizeof(float)));
        glEnableVertexAttribArray(2);
        glVertexAttribPointer(2, 4, GL_FLOAT, GL_FALSE, sizeof(SkinVertex), reinterpret_cast<void*>(6 * sizeof(float)));
        glEnableVertexAttribArray(3);
        glVertexAttribPointer(3, 4, GL_FLOAT, GL_FALSE, sizeof(SkinVertex), reinterpret_cast<void*>(10 * sizeof(float)));
        glBindVertexArray(0);
        hm.index_count = static_cast<GLsizei>(index_count);
        hm.ready = true;
        return true;
    }

    void shutdown() {
        if (depth_rb_) { glDeleteRenderbuffers(1, &depth_rb_); depth_rb_ = 0; }
        if (fbo_) { glDeleteFramebuffers(1, &fbo_); fbo_ = 0; }
        auto del_mesh = [](GLuint& vao, GLuint& vbo) {
            if (vao) { glDeleteVertexArrays(1, &vao); vao = 0; }
            if (vbo) { glDeleteBuffers(1, &vbo); vbo = 0; }
        };
        del_mesh(sph_vao_, sph_vbo_);
        del_mesh(cyl_vao_, cyl_vbo_);
        del_mesh(grid_vao_, grid_vbo_);
        for (int h = 0; h < 2; ++h) {
            if (hand_mesh_[h].vao) { glDeleteVertexArrays(1, &hand_mesh_[h].vao); hand_mesh_[h].vao = 0; }
            if (hand_mesh_[h].vbo) { glDeleteBuffers(1, &hand_mesh_[h].vbo); hand_mesh_[h].vbo = 0; }
            if (hand_mesh_[h].ebo) { glDeleteBuffers(1, &hand_mesh_[h].ebo); hand_mesh_[h].ebo = 0; }
            hand_mesh_[h].ready = false;
        }
        if (skin_prog_) { glDeleteProgram(skin_prog_); skin_prog_ = 0; }
        if (prog_) { glDeleteProgram(prog_); prog_ = 0; }
    }

    void render_eye(GLuint color_tex, const XrView& view, const HandVisualFrame hands[2]) {
        glBindFramebuffer(GL_FRAMEBUFFER, fbo_);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, color_tex, 0);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, depth_rb_);
        glViewport(0, 0, static_cast<GLsizei>(eye_w_), static_cast<GLsizei>(eye_h_));

        glEnable(GL_DEPTH_TEST);
        glDepthFunc(GL_LESS);
        glDisable(GL_CULL_FACE);
        glClearColor(0.042f, 0.052f, 0.072f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);

        const Mat4 proj = mat4_proj(view.fov, 0.03f, 20.0f);
        const Mat4 vm   = mat4_view_from_pose(view.pose);
        const Mat4 vp   = mat4_mul(proj, vm);

        glUseProgram(prog_);
        glUniformMatrix4fv(u_vp_, 1, GL_FALSE, vp.m);

        // 1. Floor spatial grid
        Mat4 ident{};
        ident.m[0] = ident.m[5] = ident.m[10] = ident.m[15] = 1.0f;
        glUniformMatrix4fv(u_model_, 1, GL_FALSE, ident.m);
        glUniform4f(u_color_, 0.16f, 0.22f, 0.30f, 1.0f);
        glUniform1f(u_unlit_, 1.0f);
        glBindVertexArray(grid_vao_);
        glDrawArrays(GL_LINES, 0, grid_verts_);

        // 2. Render both hands + aim rays + controllers
        for (int h = 0; h < 2; ++h) {
            const HandVisualFrame& hf = hands[h];
            const float base_r = (h == 0) ? 0.22f : 0.96f;
            const float base_g = (h == 0) ? 0.78f : 0.56f;
            const float base_b = (h == 0) ? 0.84f : 0.32f;

            // Blend bright emerald on recent microgesture trigger
            const float pulse = hf.mg_pulse;
            const float hr = base_r + (0.20f - base_r) * pulse;
            const float hg = base_g + (0.95f - base_g) * pulse;
            const float hb = base_b + (0.45f - base_b) * pulse;

            if (hf.joints_active) {
                const auto& hm = hand_mesh_[h];
                if (hm.ready && skin_prog_) {
                    // Render real PICO GPU-skinned 3D hand mesh from XR_FB_hand_tracking_mesh!
                    Mat4 skin_mats[XR_HAND_JOINT_COUNT_EXT];
                    const XrFlags64 req_pose = XR_SPACE_LOCATION_POSITION_VALID_BIT | XR_SPACE_LOCATION_ORIENTATION_VALID_BIT;
                    Mat4 wrist_skin{};
                    wrist_skin.m[0] = wrist_skin.m[5] = wrist_skin.m[10] = wrist_skin.m[15] = 1.0f;
                    if ((hf.joints[XR_HAND_JOINT_WRIST_EXT].locationFlags & req_pose) == req_pose) {
                        wrist_skin = mat4_mul(mat4_from_pose(hf.joints[XR_HAND_JOINT_WRIST_EXT].pose),
                                              hm.inv_bind[XR_HAND_JOINT_WRIST_EXT]);
                    }
                    for (uint32_t j = 0; j < XR_HAND_JOINT_COUNT_EXT; ++j) {
                        if ((hf.joints[j].locationFlags & req_pose) == req_pose) {
                            skin_mats[j] = mat4_mul(mat4_from_pose(hf.joints[j].pose), hm.inv_bind[j]);
                        } else {
                            skin_mats[j] = wrist_skin;
                        }
                    }

                    const float max_pinch = std::max(std::max(hf.pinch[0], hf.pinch[1]),
                                                     std::max(hf.pinch[2], hf.pinch[3]));
                    const bool any_pinch = (hf.aim_status & (XR_HAND_TRACKING_AIM_INDEX_PINCHING_BIT_FB |
                                                             XR_HAND_TRACKING_AIM_MIDDLE_PINCHING_BIT_FB |
                                                             XR_HAND_TRACKING_AIM_RING_PINCHING_BIT_FB |
                                                             XR_HAND_TRACKING_AIM_LITTLE_PINCHING_BIT_FB)) != 0;
                    const float pg = any_pinch ? 0.55f : std::clamp(max_pinch * 0.45f, 0.0f, 0.45f);
                    const float sr = hr * 0.72f + (1.0f - hr * 0.72f) * pg * 0.5f;
                    const float sg = hg * 0.78f + (0.90f - hg * 0.78f) * pg * 0.5f;
                    const float sb = hb * 0.85f + (0.35f - hb * 0.85f) * pg * 0.4f;

                    float rr = 0.55f + 0.45f * base_r, rg = 0.55f + 0.45f * base_g, rb = 0.55f + 0.45f * base_b;
                    if (hf.aim_status & XR_HAND_TRACKING_AIM_MENU_PRESSED_BIT_FB) {
                        rr = 1.0f; rg = 0.30f; rb = 0.32f;
                    } else if (pulse > 0.05f) {
                        rr = 0.25f; rg = 1.0f; rb = 0.55f;
                    } else if (any_pinch) {
                        rr = 1.0f; rg = 0.90f; rb = 0.32f;
                    }

                    glUseProgram(skin_prog_);
                    glEnable(GL_CULL_FACE);
                    glCullFace(GL_BACK);
                    glFrontFace(GL_CCW);
                    glUniformMatrix4fv(su_vp_, 1, GL_FALSE, vp.m);
                    glUniformMatrix4fv(su_skin_, XR_HAND_JOINT_COUNT_EXT, GL_FALSE, skin_mats[0].m);
                    glUniform3f(su_eyepos_, view.pose.position.x, view.pose.position.y, view.pose.position.z);
                    glUniform4f(su_color_, sr, sg, sb, 1.0f);
                    glUniform4f(su_rim_, rr, rg, rb, 1.0f);
                    glBindVertexArray(hm.vao);
                    glDrawElements(GL_TRIANGLES, hm.index_count, GL_UNSIGNED_SHORT, nullptr);
                    glDisable(GL_CULL_FACE);

                    // Switch back to rigid shader for pinch fingertip highlights & aim ray
                    glUseProgram(prog_);
                    glUniformMatrix4fv(u_vp_, 1, GL_FALSE, vp.m);

                    // Subtle glowing pinch orbs only on actively pinching fingertips
                    static constexpr uint32_t kTipJ[4] = {
                        XR_HAND_JOINT_INDEX_TIP_EXT,
                        XR_HAND_JOINT_MIDDLE_TIP_EXT,
                        XR_HAND_JOINT_RING_TIP_EXT,
                        XR_HAND_JOINT_LITTLE_TIP_EXT,
                    };
                    static constexpr XrFlags64 kTipBit[4] = {
                        XR_HAND_TRACKING_AIM_INDEX_PINCHING_BIT_FB,
                        XR_HAND_TRACKING_AIM_MIDDLE_PINCHING_BIT_FB,
                        XR_HAND_TRACKING_AIM_RING_PINCHING_BIT_FB,
                        XR_HAND_TRACKING_AIM_LITTLE_PINCHING_BIT_FB,
                    };
                    glBindVertexArray(sph_vao_);
                    for (int f = 0; f < 4; ++f) {
                        const bool p_bit = (hf.aim_status & kTipBit[f]) != 0;
                        const float p_str = hf.pinch[f];
                        if ((p_bit || p_str > 0.35f) &&
                            (hf.joints[kTipJ[f]].locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT) != 0) {
                            const float g = p_bit ? 1.0f : p_str;
                            const Mat4 sm = mat4_sphere(hf.joints[kTipJ[f]].pose.position, 0.008f + 0.005f * g);
                            glUniformMatrix4fv(u_model_, 1, GL_FALSE, sm.m);
                            glUniform4f(u_color_, 1.0f, 0.90f, 0.25f, 1.0f);
                            glUniform1f(u_unlit_, 0.85f);
                            glDrawArrays(GL_TRIANGLES, 0, sph_verts_);
                        }
                    }
                } else {
                    // Fallback when XR_FB_hand_tracking_mesh is unavailable: 26-joint articulated skeleton
                    glBindVertexArray(cyl_vao_);
                    glUniform1f(u_unlit_, 0.0f);
                    glUniform4f(u_color_, hr * 0.82f, hg * 0.82f, hb * 0.82f, 1.0f);
                    for (const auto& seg : kHandBones) {
                        const auto& ja = hf.joints[seg.first];
                        const auto& jb = hf.joints[seg.second];
                        if ((ja.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT) == 0 ||
                            (jb.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT) == 0) {
                            continue;
                        }
                        const float r_bone = std::clamp(0.5f * (ja.radius + jb.radius) * 0.72f, 0.0045f, 0.012f);
                        const Mat4 bm = mat4_bone(ja.pose.position, jb.pose.position, r_bone);
                        glUniformMatrix4fv(u_model_, 1, GL_FALSE, bm.m);
                        glDrawArrays(GL_TRIANGLES, 0, cyl_verts_);
                    }

                    glBindVertexArray(sph_vao_);
                    for (uint32_t j = 0; j < XR_HAND_JOINT_COUNT_EXT; ++j) {
                        const auto& jt = hf.joints[j];
                        if ((jt.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT) == 0) continue;
                        float cr = hr, cg = hg, cb = hb;
                        float unlit = 0.0f;
                        float rad = std::clamp(jt.radius * 0.95f, 0.0065f, 0.018f);

                        float p_str = 0.0f;
                        bool p_bit = false;
                        if (j == XR_HAND_JOINT_INDEX_TIP_EXT) {
                            p_str = hf.pinch[0];
                            p_bit = (hf.aim_status & XR_HAND_TRACKING_AIM_INDEX_PINCHING_BIT_FB) != 0;
                        } else if (j == XR_HAND_JOINT_MIDDLE_TIP_EXT) {
                            p_str = hf.pinch[1];
                            p_bit = (hf.aim_status & XR_HAND_TRACKING_AIM_MIDDLE_PINCHING_BIT_FB) != 0;
                        } else if (j == XR_HAND_JOINT_RING_TIP_EXT) {
                            p_str = hf.pinch[2];
                            p_bit = (hf.aim_status & XR_HAND_TRACKING_AIM_RING_PINCHING_BIT_FB) != 0;
                        } else if (j == XR_HAND_JOINT_LITTLE_TIP_EXT) {
                            p_str = hf.pinch[3];
                            p_bit = (hf.aim_status & XR_HAND_TRACKING_AIM_LITTLE_PINCHING_BIT_FB) != 0;
                        } else if (j == XR_HAND_JOINT_THUMB_TIP_EXT) {
                            p_str = std::max(std::max(hf.pinch[0], hf.pinch[1]), std::max(hf.pinch[2], hf.pinch[3]));
                            p_bit = (hf.aim_status & (XR_HAND_TRACKING_AIM_INDEX_PINCHING_BIT_FB |
                                                      XR_HAND_TRACKING_AIM_MIDDLE_PINCHING_BIT_FB |
                                                      XR_HAND_TRACKING_AIM_RING_PINCHING_BIT_FB |
                                                      XR_HAND_TRACKING_AIM_LITTLE_PINCHING_BIT_FB)) != 0;
                        }
                        if (p_str > 0.1f || p_bit) {
                            const float g = p_bit ? 1.0f : std::clamp(p_str, 0.0f, 1.0f);
                            cr = cr + (1.0f - cr) * g;
                            cg = cg + (0.90f - cg) * g;
                            cb = cb + (0.20f - cb) * g;
                            unlit = g * 0.6f;
                            rad *= (1.0f + 0.35f * g);
                        } else if (j == XR_HAND_JOINT_PALM_EXT) {
                            if (hf.aim_status & XR_HAND_TRACKING_AIM_MENU_PRESSED_BIT_FB) {
                                cr = 1.0f; cg = 0.25f; cb = 0.28f; unlit = 0.7f; rad = 0.022f;
                            } else if (hf.aim_status & XR_HAND_TRACKING_AIM_SYSTEM_GESTURE_BIT_FB) {
                                cr = 0.95f; cg = 0.75f; cb = 0.20f; unlit = 0.4f; rad = 0.020f;
                            }
                        }

                        const Mat4 sm = mat4_sphere(jt.pose.position, rad);
                        glUniformMatrix4fv(u_model_, 1, GL_FALSE, sm.m);
                        glUniform4f(u_color_, cr, cg, cb, 1.0f);
                        glUniform1f(u_unlit_, unlit);
                        glDrawArrays(GL_TRIANGLES, 0, sph_verts_);
                    }
                }

                // Draw 3D Aim ray beam
                if (hf.aim_valid) {
                    const XrVector3f dir = quat_rotate(hf.aim_pose.orientation, {0.0f, 0.0f, -1.0f});
                    const XrVector3f end_pt = hf.aim_hit_valid
                        ? hf.aim_hit
                        : v_add(hf.aim_pose.position, v_mul(dir, 1.25f));
                    const bool idx_p = (hf.aim_status & XR_HAND_TRACKING_AIM_INDEX_PINCHING_BIT_FB) != 0;
                    const Mat4 rm = mat4_bone(hf.aim_pose.position, end_pt, idx_p ? 0.0038f : 0.0022f);
                    glBindVertexArray(cyl_vao_);
                    glUniformMatrix4fv(u_model_, 1, GL_FALSE, rm.m);
                    glUniform4f(u_color_, idx_p ? 1.0f : base_r, idx_p ? 0.88f : base_g, idx_p ? 0.25f : base_b, 1.0f);
                    glUniform1f(u_unlit_, 0.9f);
                    glDrawArrays(GL_TRIANGLES, 0, cyl_verts_);
                }
            }

            // Draw 3D controller handle marker when tracked (simultaneous hands + controllers)
            if (hf.ctrl_tracked) {
                glBindVertexArray(sph_vao_);
                glUniform1f(u_unlit_, 0.1f);
                const Mat4 cm = mat4_pose_scale(hf.ctrl_pose, 0.024f, 0.024f, 0.068f);
                glUniformMatrix4fv(u_model_, 1, GL_FALSE, cm.m);
                glUniform4f(u_color_, 0.88f, 0.72f, 0.22f, 1.0f);
                glDrawArrays(GL_TRIANGLES, 0, sph_verts_);
            }
        }

        glBindVertexArray(0);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
    }

private:
    static GLuint compile(GLenum type, const char* src) {
        GLuint s = glCreateShader(type);
        glShaderSource(s, 1, &src, nullptr);
        glCompileShader(s);
        GLint ok = 0;
        glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
        if (!ok) {
            glDeleteShader(s);
            return 0;
        }
        return s;
    }

    void upload_mesh(const std::vector<VertexPN>& verts, GLuint& vao, GLuint& vbo, GLsizei& count) {
        count = static_cast<GLsizei>(verts.size());
        glGenVertexArrays(1, &vao);
        glGenBuffers(1, &vbo);
        glBindVertexArray(vao);
        glBindBuffer(GL_ARRAY_BUFFER, vbo);
        glBufferData(GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(verts.size() * sizeof(VertexPN)),
                     verts.data(), GL_STATIC_DRAW);
        glEnableVertexAttribArray(0);
        glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, sizeof(VertexPN), reinterpret_cast<void*>(0));
        glEnableVertexAttribArray(1);
        glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, sizeof(VertexPN), reinterpret_cast<void*>(3 * sizeof(float)));
        glBindVertexArray(0);
    }

    void build_sphere_mesh() {
        // UV sphere: 8 stacks x 12 slices (fast, smooth on joints)
        constexpr int kStacks = 8, kSlices = 12;
        constexpr float kPi = 3.14159265f;
        std::vector<VertexPN> v;
        v.reserve(kStacks * kSlices * 6);
        auto pt = [](int st, int sl) -> VertexPN {
            const float phi = kPi * static_cast<float>(st) / kStacks;
            const float th  = 2.0f * kPi * static_cast<float>(sl) / kSlices;
            const float x = std::sin(phi) * std::cos(th);
            const float y = std::cos(phi);
            const float z = std::sin(phi) * std::sin(th);
            return {x, y, z, x, y, z};
        };
        for (int st = 0; st < kStacks; ++st) {
            for (int sl = 0; sl < kSlices; ++sl) {
                const VertexPN a = pt(st, sl);
                const VertexPN b = pt(st + 1, sl);
                const VertexPN c = pt(st + 1, sl + 1);
                const VertexPN d = pt(st, sl + 1);
                v.push_back(a); v.push_back(b); v.push_back(c);
                v.push_back(a); v.push_back(c); v.push_back(d);
            }
        }
        upload_mesh(v, sph_vao_, sph_vbo_, sph_verts_);
    }

    void build_cylinder_mesh() {
        // 10-sided unit cylinder along +Y from y=0 to y=1
        constexpr int kSides = 10;
        constexpr float kTwoPi = 6.28318530f;
        std::vector<VertexPN> v;
        v.reserve(kSides * 6);
        for (int i = 0; i < kSides; ++i) {
            const float a0 = kTwoPi * static_cast<float>(i) / kSides;
            const float a1 = kTwoPi * static_cast<float>(i + 1) / kSides;
            const float c0 = std::cos(a0), s0 = std::sin(a0);
            const float c1 = std::cos(a1), s1 = std::sin(a1);
            const VertexPN b0{c0, 0.0f, s0, c0, 0.0f, s0};
            const VertexPN b1{c1, 0.0f, s1, c1, 0.0f, s1};
            const VertexPN t0{c0, 1.0f, s0, c0, 0.0f, s0};
            const VertexPN t1{c1, 1.0f, s1, c1, 0.0f, s1};
            v.push_back(b0); v.push_back(b1); v.push_back(t1);
            v.push_back(b0); v.push_back(t1); v.push_back(t0);
        }
        upload_mesh(v, cyl_vao_, cyl_vbo_, cyl_verts_);
    }

    void build_grid_mesh() {
        std::vector<VertexPN> v;
        const float y = -1.25f;
        for (int i = -6; i <= 6; ++i) {
            const float f = static_cast<float>(i) * 0.5f;
            v.push_back({f, y, -3.0f, 0, 1, 0});
            v.push_back({f, y,  3.0f, 0, 1, 0});
            v.push_back({-3.0f, y, f, 0, 1, 0});
            v.push_back({ 3.0f, y, f, 0, 1, 0});
        }
        upload_mesh(v, grid_vao_, grid_vbo_, grid_verts_);
    }

    struct SkinnedHandGpu {
        bool    ready = false;
        GLuint  vao = 0, vbo = 0, ebo = 0;
        GLsizei index_count = 0;
        Mat4    inv_bind[XR_HAND_JOINT_COUNT_EXT]{};
    };

    uint32_t eye_w_ = 0, eye_h_ = 0;
    GLuint prog_ = 0, skin_prog_ = 0, fbo_ = 0, depth_rb_ = 0;
    GLuint sph_vao_ = 0, sph_vbo_ = 0;
    GLuint cyl_vao_ = 0, cyl_vbo_ = 0;
    GLuint grid_vao_ = 0, grid_vbo_ = 0;
    GLsizei sph_verts_ = 0, cyl_verts_ = 0, grid_verts_ = 0;
    GLint u_vp_ = -1, u_model_ = -1, u_color_ = -1, u_unlit_ = -1;
    GLint su_vp_ = -1, su_skin_ = -1, su_eyepos_ = -1, su_color_ = -1, su_rim_ = -1;
    SkinnedHandGpu hand_mesh_[2]{};
};

constexpr int kIntCount = 64;
constexpr int kFloatCount = 20;
constexpr int kStrCount = 10;

// Shared state between 90 Hz XR render thread and asynchronous HUD Canvas worker thread
struct AsyncHudState {
    std::mutex mu;
    std::condition_variable cv;
    bool stop = false;
    bool job_pending = false;
    bool job_new_mg = false;
    std::array<jint, kIntCount> job_ints{};
    std::array<jfloat, kFloatCount> job_floats{};
    std::array<std::string, kStrCount> job_strs;

    bool upload_ready = false;
    std::vector<uint8_t> ready_rgba;
    std::vector<uint8_t> work_rgba;
};

} // namespace

extern "C" JNIEXPORT void JNICALL
Java_com_pico_handenhance_HandTestActivity_nativeRequestStop(JNIEnv*, jclass) {
    g_stop_requested.store(true, std::memory_order_release);
}

extern "C" JNIEXPORT void JNICALL
Java_com_pico_handenhance_HandTestActivity_nativeRequestRecenter(JNIEnv*, jclass) {
    g_recenter_requested.store(true, std::memory_order_release);
}

extern "C" JNIEXPORT jint JNICALL
Java_com_pico_handenhance_HandTestActivity_nativeRunSession(
    JNIEnv* env,
    jclass,
    jobject appCtx,
    jobject callbackObj,
    jobject hudBitmap,
    jint hudW,
    jint hudH) {
    g_stop_requested.store(false, std::memory_order_release);
    g_recenter_requested.store(false, std::memory_order_release);

    if (!appCtx || !callbackObj || !hudBitmap || hudW <= 0 || hudH <= 0) {
        return -1;
    }

    jclass localCbClass = env->GetObjectClass(callbackObj);
    jmethodID midRender = env->GetMethodID(localCbClass, "onRenderHud", "([I[F[Ljava/lang/String;Z)V");
    env->DeleteLocalRef(localCbClass);
    if (!midRender) {
        HTV_LOGE("Failed to find onRenderHud callback method");
        return -2;
    }

    JavaVM* jvm = nullptr;
    env->GetJavaVM(&jvm);

    void* fl = dlopen("/system/lib64/libopenxr_forwardloader.so", RTLD_NOW);
    if (!fl) {
        HTV_LOGE("dlopen libopenxr_forwardloader.so failed: %s", dlerror());
        return -10;
    }

    auto pfn_init = reinterpret_cast<PFN_xrInitializeLoaderKHR>(dlsym(fl, "xrInitializeLoaderKHR"));
    auto pfn_neg  = reinterpret_cast<PFN_xrNegotiateLoaderRuntimeInterface>(dlsym(fl, "xrNegotiateLoaderRuntimeInterface"));
    if (!pfn_init || !pfn_neg) {
        dlclose(fl);
        return -11;
    }

    XrLoaderInitInfoAndroidKHR init_info{};
    init_info.type = XR_TYPE_LOADER_INIT_INFO_ANDROID_KHR;
    init_info.applicationVM = jvm;
    init_info.applicationContext = appCtx;
    XrResult r = pfn_init(reinterpret_cast<const XrLoaderInitInfoBaseHeaderKHR*>(&init_info));
    if (!XR_SUCCEEDED(r)) {
        dlclose(fl);
        return -12;
    }

    XrNegotiateLoaderInfo linfo{};
    linfo.structType = XR_LOADER_INTERFACE_STRUCT_LOADER_INFO;
    linfo.structVersion = XR_LOADER_INFO_STRUCT_VERSION;
    linfo.structSize = sizeof(linfo);
    linfo.minInterfaceVersion = 1;
    linfo.maxInterfaceVersion = 1;
    linfo.minApiVersion = (1ULL << 48);
    linfo.maxApiVersion = (1ULL << 48) | (1ULL << 32);

    XrNegotiateRuntimeRequest rreq{};
    rreq.structType = XR_LOADER_INTERFACE_STRUCT_RUNTIME_REQUEST;
    rreq.structVersion = XR_RUNTIME_INFO_STRUCT_VERSION;
    rreq.structSize = sizeof(rreq);
    r = pfn_neg(&linfo, &rreq);
    if (!XR_SUCCEEDED(r) || !rreq.getInstanceProcAddr) {
        dlclose(fl);
        return -13;
    }

    PFN_xrGetInstanceProcAddr gipa = rreq.getInstanceProcAddr;
    auto pfn_enum_ext = gp<PFN_xrEnumerateInstanceExtensionProperties>(gipa, XR_NULL_HANDLE, "xrEnumerateInstanceExtensionProperties");
    auto pfn_create_inst = gp<PFN_xrCreateInstance>(gipa, XR_NULL_HANDLE, "xrCreateInstance");
    if (!pfn_enum_ext || !pfn_create_inst) {
        dlclose(fl);
        return -14;
    }

    uint32_t ext_n = 0;
    pfn_enum_ext(nullptr, 0, &ext_n, nullptr);
    std::vector<XrExtensionProperties> exts(ext_n);
    for (auto& e : exts) e.type = XR_TYPE_EXTENSION_PROPERTIES;
    if (ext_n > 0) pfn_enum_ext(nullptr, ext_n, &ext_n, exts.data());

    bool has_ht = false, has_hi = false, has_bd_ctrl = false;
    uint32_t ver_aim = 0, ver_mesh = 0, ver_ds = 0, ver_mg = 0, ver_mm = 0;
    for (const auto& e : exts) {
        if (std::strcmp(e.extensionName, XR_EXT_HAND_TRACKING_EXTENSION_NAME) == 0) has_ht = true;
        else if (std::strcmp(e.extensionName, XR_EXT_HAND_INTERACTION_EXTENSION_NAME) == 0) has_hi = true;
        else if (std::strcmp(e.extensionName, "XR_BD_controller_interaction") == 0) has_bd_ctrl = true;
        else if (std::strcmp(e.extensionName, XR_FB_HAND_TRACKING_AIM_EXTENSION_NAME) == 0) ver_aim = e.extensionVersion;
        else if (std::strcmp(e.extensionName, XR_FB_HAND_TRACKING_MESH_EXTENSION_NAME) == 0) ver_mesh = e.extensionVersion;
        else if (std::strcmp(e.extensionName, XR_EXT_HAND_TRACKING_DATA_SOURCE_EXTENSION_NAME) == 0) ver_ds = e.extensionVersion;
        else if (std::strcmp(e.extensionName, XR_META_HAND_TRACKING_MICROGESTURES_EXTENSION_NAME) == 0) ver_mg = e.extensionVersion;
        else if (std::strcmp(e.extensionName, XR_META_SIMULTANEOUS_HANDS_AND_CONTROLLERS_EXTENSION_NAME) == 0) ver_mm = e.extensionVersion;
    }

    std::vector<const char*> req_exts;
    req_exts.push_back("XR_KHR_android_create_instance");
    req_exts.push_back("XR_KHR_opengl_es_enable");
    if (has_bd_ctrl) req_exts.push_back("XR_BD_controller_interaction");
    if (has_ht) req_exts.push_back(XR_EXT_HAND_TRACKING_EXTENSION_NAME);
    if (has_hi) req_exts.push_back(XR_EXT_HAND_INTERACTION_EXTENSION_NAME);
    if (has_ht && ver_aim > 0) req_exts.push_back(XR_FB_HAND_TRACKING_AIM_EXTENSION_NAME);
    if (has_ht && ver_mesh > 0) req_exts.push_back(XR_FB_HAND_TRACKING_MESH_EXTENSION_NAME);
    if (has_ht && ver_ds > 0) req_exts.push_back(XR_EXT_HAND_TRACKING_DATA_SOURCE_EXTENSION_NAME);
    if (has_hi && ver_mg > 0) req_exts.push_back(XR_META_HAND_TRACKING_MICROGESTURES_EXTENSION_NAME);
    if (ver_mm > 0) req_exts.push_back(XR_META_SIMULTANEOUS_HANDS_AND_CONTROLLERS_EXTENSION_NAME);

    XrInstanceCreateInfoAndroidKHR aci{};
    aci.type = XR_TYPE_INSTANCE_CREATE_INFO_ANDROID_KHR;
    aci.applicationVM = jvm;
    aci.applicationActivity = appCtx;

    XrInstanceCreateInfo ci{};
    ci.type = XR_TYPE_INSTANCE_CREATE_INFO;
    ci.next = &aci;
    std::strcpy(ci.applicationInfo.applicationName, "PicoHandEnhanceTester");
    ci.applicationInfo.applicationVersion = 1;
    std::strcpy(ci.applicationInfo.engineName, "PicoHandEnhance");
    ci.applicationInfo.engineVersion = 1;
    ci.applicationInfo.apiVersion = (1ULL << 48);
    ci.enabledExtensionCount = static_cast<uint32_t>(req_exts.size());
    ci.enabledExtensionNames = req_exts.data();

    XrInstance inst = XR_NULL_HANDLE;
    r = pfn_create_inst(&ci, &inst);
    if (!XR_SUCCEEDED(r) || inst == XR_NULL_HANDLE) {
        HTV_LOGE("xrCreateInstance failed (%d)", r);
        dlclose(fl);
        return -15;
    }
    HTV_LOGI("OpenXR tester instance created (aim=v%u mesh=v%u ds=v%u mg=v%u mm=v%u)",
             ver_aim, ver_mesh, ver_ds, ver_mg, ver_mm);

    auto pfn_di        = gp<PFN_xrDestroyInstance>(gipa, inst, "xrDestroyInstance");
    auto pfn_get_sys   = gp<PFN_xrGetSystem>(gipa, inst, "xrGetSystem");
    auto pfn_gsp       = gp<PFN_xrGetSystemProperties>(gipa, inst, "xrGetSystemProperties");
    auto pfn_gles_req  = gp<PFN_xrGetOpenGLESGraphicsRequirementsKHR>(gipa, inst, "xrGetOpenGLESGraphicsRequirementsKHR");
    auto pfn_cs        = gp<PFN_xrCreateSession>(gipa, inst, "xrCreateSession");
    auto pfn_ds        = gp<PFN_xrDestroySession>(gipa, inst, "xrDestroySession");
    auto pfn_begin     = gp<PFN_xrBeginSession>(gipa, inst, "xrBeginSession");
    auto pfn_end       = gp<PFN_xrEndSession>(gipa, inst, "xrEndSession");
    auto pfn_poll      = gp<PFN_xrPollEvent>(gipa, inst, "xrPollEvent");
    auto pfn_s2p       = gp<PFN_xrStringToPath>(gipa, inst, "xrStringToPath");
    auto pfn_p2s       = gp<PFN_xrPathToString>(gipa, inst, "xrPathToString");
    auto pfn_cas       = gp<PFN_xrCreateActionSet>(gipa, inst, "xrCreateActionSet");
    auto pfn_das       = gp<PFN_xrDestroyActionSet>(gipa, inst, "xrDestroyActionSet");
    auto pfn_ca        = gp<PFN_xrCreateAction>(gipa, inst, "xrCreateAction");
    auto pfn_sug       = gp<PFN_xrSuggestInteractionProfileBindings>(gipa, inst, "xrSuggestInteractionProfileBindings");
    auto pfn_att       = gp<PFN_xrAttachSessionActionSets>(gipa, inst, "xrAttachSessionActionSets");
    auto pfn_sync      = gp<PFN_xrSyncActions>(gipa, inst, "xrSyncActions");
    auto pfn_getb      = gp<PFN_xrGetActionStateBoolean>(gipa, inst, "xrGetActionStateBoolean");
    auto pfn_getf      = gp<PFN_xrGetActionStateFloat>(gipa, inst, "xrGetActionStateFloat");
    auto pfn_cur_prof  = gp<PFN_xrGetCurrentInteractionProfile>(gipa, inst, "xrGetCurrentInteractionProfile");
    auto pfn_enum_src  = gp<PFN_xrEnumerateBoundSourcesForAction>(gipa, inst, "xrEnumerateBoundSourcesForAction");
    auto pfn_loc_name  = gp<PFN_xrGetInputSourceLocalizedName>(gipa, inst, "xrGetInputSourceLocalizedName");
    auto pfn_crs       = gp<PFN_xrCreateReferenceSpace>(gipa, inst, "xrCreateReferenceSpace");
    auto pfn_casp      = gp<PFN_xrCreateActionSpace>(gipa, inst, "xrCreateActionSpace");
    auto pfn_dsp       = gp<PFN_xrDestroySpace>(gipa, inst, "xrDestroySpace");
    auto pfn_lspace    = gp<PFN_xrLocateSpace>(gipa, inst, "xrLocateSpace");
    auto pfn_cht       = has_ht ? gp<PFN_xrCreateHandTrackerEXT>(gipa, inst, "xrCreateHandTrackerEXT") : nullptr;
    auto pfn_dht       = has_ht ? gp<PFN_xrDestroyHandTrackerEXT>(gipa, inst, "xrDestroyHandTrackerEXT") : nullptr;
    auto pfn_lht       = has_ht ? gp<PFN_xrLocateHandJointsEXT>(gipa, inst, "xrLocateHandJointsEXT") : nullptr;
    auto pfn_mesh      = (has_ht && ver_mesh > 0) ? gp<PFN_xrGetHandMeshFB>(gipa, inst, "xrGetHandMeshFB") : nullptr;
    auto pfn_res_mm    = (ver_mm > 0) ? gp<PFN_xrResumeSimultaneousHandsAndControllersTrackingMETA>(
                             gipa, inst, "xrResumeSimultaneousHandsAndControllersTrackingMETA") : nullptr;
    auto pfn_pau_mm    = (ver_mm > 0) ? gp<PFN_xrPauseSimultaneousHandsAndControllersTrackingMETA>(
                             gipa, inst, "xrPauseSimultaneousHandsAndControllersTrackingMETA") : nullptr;
    auto pfn_enum_vcv  = gp<PFN_xrEnumerateViewConfigurationViews>(gipa, inst, "xrEnumerateViewConfigurationViews");
    auto pfn_enum_fmt  = gp<PFN_xrEnumerateSwapchainFormats>(gipa, inst, "xrEnumerateSwapchainFormats");
    auto pfn_csc       = gp<PFN_xrCreateSwapchain>(gipa, inst, "xrCreateSwapchain");
    auto pfn_dsc       = gp<PFN_xrDestroySwapchain>(gipa, inst, "xrDestroySwapchain");
    auto pfn_enum_img  = gp<PFN_xrEnumerateSwapchainImages>(gipa, inst, "xrEnumerateSwapchainImages");
    auto pfn_acq       = gp<PFN_xrAcquireSwapchainImage>(gipa, inst, "xrAcquireSwapchainImage");
    auto pfn_wait_img  = gp<PFN_xrWaitSwapchainImage>(gipa, inst, "xrWaitSwapchainImage");
    auto pfn_rel       = gp<PFN_xrReleaseSwapchainImage>(gipa, inst, "xrReleaseSwapchainImage");
    auto pfn_wframe    = gp<PFN_xrWaitFrame>(gipa, inst, "xrWaitFrame");
    auto pfn_bframe    = gp<PFN_xrBeginFrame>(gipa, inst, "xrBeginFrame");
    auto pfn_eframe    = gp<PFN_xrEndFrame>(gipa, inst, "xrEndFrame");
    auto pfn_lviews    = gp<PFN_xrLocateViews>(gipa, inst, "xrLocateViews");

    XrSystemGetInfo sgi{XR_TYPE_SYSTEM_GET_INFO, nullptr, XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY};
    XrSystemId sys_id = XR_NULL_SYSTEM_ID;
    if (!pfn_get_sys || pfn_get_sys(inst, &sgi, &sys_id) != XR_SUCCESS || sys_id == XR_NULL_SYSTEM_ID) {
        if (pfn_di) pfn_di(inst);
        dlclose(fl);
        return -16;
    }

    XrSystemHandTrackingPropertiesEXT ht_props{XR_TYPE_SYSTEM_HAND_TRACKING_PROPERTIES_EXT, nullptr, XR_FALSE};
    XrSystemSimultaneousHandsAndControllersPropertiesMETA mm_props{
        XR_TYPE_SYSTEM_SIMULTANEOUS_HANDS_AND_CONTROLLERS_PROPERTIES_META, has_ht ? &ht_props : nullptr, XR_FALSE};
    XrSystemProperties sp{};
    sp.type = XR_TYPE_SYSTEM_PROPERTIES;
    sp.next = (ver_mm > 0) ? static_cast<void*>(&mm_props) : (has_ht ? static_cast<void*>(&ht_props) : nullptr);
    if (pfn_gsp) pfn_gsp(inst, sys_id, &sp);

    XrGraphicsRequirementsOpenGLESKHR gles_req{XR_TYPE_GRAPHICS_REQUIREMENTS_OPENGL_ES_KHR, nullptr, 0, 0};
    if (!pfn_gles_req || pfn_gles_req(inst, sys_id, &gles_req) != XR_SUCCESS) {
        if (pfn_di) pfn_di(inst);
        dlclose(fl);
        return -17;
    }

    EGLDisplay dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    eglInitialize(dpy, nullptr, nullptr);
    const EGLint cfg_attrs[] = {
        EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
        EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
        EGL_NONE
    };
    EGLConfig ecfg = nullptr;
    EGLint ncfg = 0;
    eglChooseConfig(dpy, cfg_attrs, &ecfg, 1, &ncfg);
    const EGLint ctx_attrs[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
    EGLContext ectx = eglCreateContext(dpy, ecfg, EGL_NO_CONTEXT, ctx_attrs);
    const EGLint pb_attrs[] = {EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE};
    EGLSurface esurf = eglCreatePbufferSurface(dpy, ecfg, pb_attrs);
    eglMakeCurrent(dpy, esurf, esurf, ectx);

    XrGraphicsBindingOpenGLESAndroidKHR gbind{
        XR_TYPE_GRAPHICS_BINDING_OPENGL_ES_ANDROID_KHR, nullptr, dpy, ecfg, ectx};
    XrSessionCreateInfo sci{XR_TYPE_SESSION_CREATE_INFO, &gbind, 0, sys_id};
    XrSession sess = XR_NULL_HANDLE;
    r = pfn_cs(inst, &sci, &sess);
    if (!XR_SUCCEEDED(r) || sess == XR_NULL_HANDLE) {
        eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        eglDestroySurface(dpy, esurf);
        eglDestroyContext(dpy, ectx);
        eglTerminate(dpy);
        if (pfn_di) pfn_di(inst);
        dlclose(fl);
        return -18;
    }

    // Choose color format (prefer GL_SRGB8_ALPHA8, fallback GL_RGBA8)
    uint32_t fmt_n = 0;
    pfn_enum_fmt(sess, 0, &fmt_n, nullptr);
    std::vector<int64_t> fmts(fmt_n);
    if (fmt_n > 0) pfn_enum_fmt(sess, fmt_n, &fmt_n, fmts.data());
    int64_t chosen_fmt = GL_RGBA8;
    for (int64_t f : fmts) {
        if (f == GL_SRGB8_ALPHA8) { chosen_fmt = f; break; }
    }
    if (chosen_fmt == GL_RGBA8) {
        bool has_rgba8 = false;
        for (int64_t f : fmts) {
            if (f == GL_RGBA8) { has_rgba8 = true; break; }
        }
        if (!has_rgba8 && !fmts.empty()) chosen_fmt = fmts[0];
    }

    // Query stereo view count and create per-eye 1024x1024 swapchains for crisp 90 FPS 3D hands
    uint32_t view_n = 2;
    if (pfn_enum_vcv) {
        uint32_t n = 0;
        if (pfn_enum_vcv(inst, sys_id, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 0, &n, nullptr) == XR_SUCCESS && n > 0) {
            view_n = n;
        }
    }
    constexpr uint32_t kEyeW = 1024;
    constexpr uint32_t kEyeH = 1024;

    std::vector<XrSwapchain> eye_sc(view_n, XR_NULL_HANDLE);
    std::vector<std::vector<XrSwapchainImageOpenGLESKHR>> eye_imgs(view_n);
    for (uint32_t i = 0; i < view_n; ++i) {
        XrSwapchainCreateInfo esci{};
        esci.type = XR_TYPE_SWAPCHAIN_CREATE_INFO;
        esci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
        esci.format = chosen_fmt;
        esci.sampleCount = 1;
        esci.width = kEyeW;
        esci.height = kEyeH;
        esci.faceCount = 1;
        esci.arraySize = 1;
        esci.mipCount = 1;
        if (pfn_csc(sess, &esci, &eye_sc[i]) == XR_SUCCESS && eye_sc[i] != XR_NULL_HANDLE) {
            uint32_t n = 0;
            pfn_enum_img(eye_sc[i], 0, &n, nullptr);
            eye_imgs[i].resize(n);
            for (auto& im : eye_imgs[i]) im = {XR_TYPE_SWAPCHAIN_IMAGE_OPENGL_ES_KHR, nullptr, 0};
            pfn_enum_img(eye_sc[i], n, &n, reinterpret_cast<XrSwapchainImageBaseHeader*>(eye_imgs[i].data()));
        }
    }

    // Create HUD Quad swapchain
    XrSwapchainCreateInfo hud_sci{};
    hud_sci.type = XR_TYPE_SWAPCHAIN_CREATE_INFO;
    hud_sci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT;
    hud_sci.format = chosen_fmt;
    hud_sci.sampleCount = 1;
    hud_sci.width = static_cast<uint32_t>(hudW);
    hud_sci.height = static_cast<uint32_t>(hudH);
    hud_sci.faceCount = 1;
    hud_sci.arraySize = 1;
    hud_sci.mipCount = 1;

    XrSwapchain hud_sc = XR_NULL_HANDLE;
    std::vector<XrSwapchainImageOpenGLESKHR> hud_imgs;
    if (pfn_csc(sess, &hud_sci, &hud_sc) != XR_SUCCESS || hud_sc == XR_NULL_HANDLE) {
        for (auto sc : eye_sc) if (sc) pfn_dsc(sc);
        pfn_ds(sess);
        eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        eglDestroySurface(dpy, esurf);
        eglDestroyContext(dpy, ectx);
        eglTerminate(dpy);
        pfn_di(inst);
        dlclose(fl);
        return -19;
    }
    {
        uint32_t n = 0;
        pfn_enum_img(hud_sc, 0, &n, nullptr);
        hud_imgs.resize(n);
        for (auto& im : hud_imgs) im = {XR_TYPE_SWAPCHAIN_IMAGE_OPENGL_ES_KHR, nullptr, 0};
        pfn_enum_img(hud_sc, n, &n, reinterpret_cast<XrSwapchainImageBaseHeader*>(hud_imgs.data()));
    }

    StereoRenderer3D renderer3d;
    const bool has_3d = renderer3d.init(kEyeW, kEyeH);
    HTV_LOGI("StereoRenderer3D init=%d (%ux%u x %u eyes, hud=%dx%d)", has_3d ? 1 : 0, kEyeW, kEyeH, view_n, hudW, hudH);

    // Reference spaces
    XrReferenceSpaceCreateInfo rsci{};
    rsci.type = XR_TYPE_REFERENCE_SPACE_CREATE_INFO;
    rsci.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
    rsci.poseInReferenceSpace.orientation.w = 1.0f;
    XrSpace local_sp = XR_NULL_HANDLE;
    pfn_crs(sess, &rsci, &local_sp);
    rsci.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW;
    XrSpace view_sp = XR_NULL_HANDLE;
    pfn_crs(sess, &rsci, &view_sp);

    // Hand trackers
    XrHandTrackerEXT ht[2] = {XR_NULL_HANDLE, XR_NULL_HANDLE};
    if (pfn_cht) {
        XrHandTrackingDataSourceEXT ds_list[2] = {
            XR_HAND_TRACKING_DATA_SOURCE_UNOBSTRUCTED_EXT,
            XR_HAND_TRACKING_DATA_SOURCE_CONTROLLER_EXT,
        };
        XrHandTrackingDataSourceInfoEXT ds_info{
            XR_TYPE_HAND_TRACKING_DATA_SOURCE_INFO_EXT, nullptr, 2, ds_list};
        for (int h = 0; h < 2; ++h) {
            XrHandTrackerCreateInfoEXT ht_ci{};
            ht_ci.type = XR_TYPE_HAND_TRACKER_CREATE_INFO_EXT;
            ht_ci.next = (ver_ds > 0) ? &ds_info : nullptr;
            ht_ci.hand = (h == 0) ? XR_HAND_LEFT_EXT : XR_HAND_RIGHT_EXT;
            ht_ci.handJointSet = 0;
            pfn_cht(sess, &ht_ci, &ht[h]);
        }
    }

    // Fetch real PICO 3D hand meshes via XR_FB_hand_tracking_mesh (two-call idiom) and upload to GPU
    uint32_t mesh_verts[2] = {0, 0};
    uint32_t mesh_tris[2] = {0, 0};
    if (has_3d && pfn_mesh) {
        for (int h = 0; h < 2; ++h) {
            if (ht[h] == XR_NULL_HANDLE) continue;
            XrHandTrackingMeshFB qm{};
            qm.type = XR_TYPE_HAND_TRACKING_MESH_FB;
            if (pfn_mesh(ht[h], &qm) == XR_SUCCESS &&
                qm.jointCountOutput == XR_HAND_JOINT_COUNT_EXT &&
                qm.vertexCountOutput > 0 && qm.indexCountOutput > 0) {
                std::vector<XrPosef> bind_poses(qm.jointCountOutput);
                std::vector<float> radii(qm.jointCountOutput);
                std::vector<XrHandJointEXT> parents(qm.jointCountOutput);
                std::vector<XrVector3f> pos(qm.vertexCountOutput), nrm(qm.vertexCountOutput);
                std::vector<XrVector2f> uvs(qm.vertexCountOutput);
                std::vector<XrVector4sFB> bi(qm.vertexCountOutput);
                std::vector<XrVector4f> bw(qm.vertexCountOutput);
                std::vector<int16_t> idx(qm.indexCountOutput);

                XrHandTrackingMeshFB fm{};
                fm.type = XR_TYPE_HAND_TRACKING_MESH_FB;
                fm.jointCapacityInput = qm.jointCountOutput;
                fm.jointBindPoses = bind_poses.data();
                fm.jointRadii = radii.data();
                fm.jointParents = parents.data();
                fm.vertexCapacityInput = qm.vertexCountOutput;
                fm.vertexPositions = pos.data();
                fm.vertexNormals = nrm.data();
                fm.vertexUVs = uvs.data();
                fm.vertexBlendIndices = bi.data();
                fm.vertexBlendWeights = bw.data();
                fm.indexCapacityInput = qm.indexCountOutput;
                fm.indices = idx.data();

                if (pfn_mesh(ht[h], &fm) == XR_SUCCESS &&
                    renderer3d.upload_hand_mesh(h, bind_poses.data(), fm.jointCountOutput,
                                                pos.data(), nrm.data(), bi.data(), bw.data(),
                                                fm.vertexCountOutput, idx.data(), fm.indexCountOutput)) {
                    mesh_verts[h] = fm.vertexCountOutput;
                    mesh_tris[h] = fm.indexCountOutput / 3;
                    HTV_LOGI("XR_FB_hand_tracking_mesh uploaded side=%s (%u verts, %u tris)",
                             h == 0 ? "L" : "R", mesh_verts[h], mesh_tris[h]);
                }
            }
        }
    }

    // Actions & bindings
    auto to_path = [&](const char* s) -> XrPath {
        XrPath p = XR_NULL_PATH;
        if (pfn_s2p) pfn_s2p(inst, s, &p);
        return p;
    };
    const XrPath p_hand[2] = {to_path("/user/hand/left"), to_path("/user/hand/right")};

    XrActionSetCreateInfo asci{};
    asci.type = XR_TYPE_ACTION_SET_CREATE_INFO;
    std::strcpy(asci.actionSetName, "handtest_set");
    std::strcpy(asci.localizedActionSetName, "Hand Test Set");
    XrActionSet aset = XR_NULL_HANDLE;
    pfn_cas(inst, &asci, &aset);

    auto mk_act = [&](const char* name, XrActionType t) -> XrAction {
        XrActionCreateInfo aci_act{};
        aci_act.type = XR_TYPE_ACTION_CREATE_INFO;
        std::strcpy(aci_act.actionName, name);
        std::strcpy(aci_act.localizedActionName, name);
        aci_act.actionType = t;
        aci_act.countSubactionPaths = 2;
        aci_act.subactionPaths = p_hand;
        XrAction a = XR_NULL_HANDLE;
        pfn_ca(aset, &aci_act, &a);
        return a;
    };

    XrAction a_mg[5] = {
        mk_act("mg_swipe_left",     XR_ACTION_TYPE_BOOLEAN_INPUT),
        mk_act("mg_swipe_right",    XR_ACTION_TYPE_BOOLEAN_INPUT),
        mk_act("mg_swipe_forward",  XR_ACTION_TYPE_BOOLEAN_INPUT),
        mk_act("mg_swipe_backward", XR_ACTION_TYPE_BOOLEAN_INPUT),
        mk_act("mg_tap_thumb",      XR_ACTION_TYPE_BOOLEAN_INPUT),
    };
    XrAction a_mg_tap_float = mk_act("mg_tap_thumb_float", XR_ACTION_TYPE_FLOAT_INPUT);
    XrAction a_pinch_val    = mk_act("hand_pinch_value",   XR_ACTION_TYPE_FLOAT_INPUT);
    XrAction a_ctrl_grip    = mk_act("ctrl_grip_pose",     XR_ACTION_TYPE_POSE_INPUT);
    XrAction a_ctrl_exit    = mk_act("ctrl_exit_btn",      XR_ACTION_TYPE_BOOLEAN_INPUT);

    XrPath p_r_tap_click = to_path("/user/hand/right/input/tap_thumb_meta/click");
    if (has_hi) {
        XrPath p_hi_prof = to_path("/interaction_profiles/ext/hand_interaction_ext");
        std::vector<XrActionSuggestedBinding> hi_binds;
        hi_binds.push_back({a_pinch_val, to_path("/user/hand/left/input/pinch_ext/value")});
        hi_binds.push_back({a_pinch_val, to_path("/user/hand/right/input/pinch_ext/value")});
        if (ver_mg > 0) {
            static const char* kMgSuffix[5] = {
                "swipe_left_meta/click",
                "swipe_right_meta/click",
                "swipe_forward_meta/click",
                "swipe_backward_meta/click",
                "tap_thumb_meta/click",
            };
            for (int h = 0; h < 2; ++h) {
                const char* pfx = (h == 0) ? "/user/hand/left/input/" : "/user/hand/right/input/";
                for (int s = 0; s < 5; ++s) {
                    const std::string full = std::string(pfx) + kMgSuffix[s];
                    hi_binds.push_back({a_mg[s], to_path(full.c_str())});
                }
                const std::string tap_full = std::string(pfx) + "tap_thumb_meta/click";
                hi_binds.push_back({a_mg_tap_float, to_path(tap_full.c_str())});
            }
        }
        XrInteractionProfileSuggestedBinding sb{
            XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING, nullptr, p_hi_prof,
            static_cast<uint32_t>(hi_binds.size()), hi_binds.data()};
        HTV_LOGI("Suggest hand_interaction_ext (%zu bindings) -> %d", hi_binds.size(), pfn_sug(inst, &sb));
    }

    {
        if (has_bd_ctrl) {
            XrPath p_pico = to_path("/interaction_profiles/bytedance/pico4_controller");
            XrActionSuggestedBinding pico_binds[] = {
                {a_ctrl_grip, to_path("/user/hand/left/input/grip/pose")},
                {a_ctrl_grip, to_path("/user/hand/right/input/grip/pose")},
                {a_ctrl_exit, to_path("/user/hand/left/input/y/click")},
                {a_ctrl_exit, to_path("/user/hand/right/input/b/click")},
            };
            XrInteractionProfileSuggestedBinding sb{
                XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING, nullptr, p_pico, 4, pico_binds};
            HTV_LOGI("Suggest pico4_controller -> %d", pfn_sug(inst, &sb));
        }
        XrPath p_touch = to_path("/interaction_profiles/oculus/touch_controller");
        XrActionSuggestedBinding touch_binds[] = {
            {a_ctrl_grip, to_path("/user/hand/left/input/grip/pose")},
            {a_ctrl_grip, to_path("/user/hand/right/input/grip/pose")},
            {a_ctrl_exit, to_path("/user/hand/left/input/y/click")},
            {a_ctrl_exit, to_path("/user/hand/right/input/b/click")},
        };
        XrInteractionProfileSuggestedBinding sbt{
            XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING, nullptr, p_touch, 4, touch_binds};
        HTV_LOGI("Suggest touch_controller -> %d", pfn_sug(inst, &sbt));

        XrPath p_simple = to_path("/interaction_profiles/khr/simple_controller");
        XrActionSuggestedBinding simple_binds[] = {
            {a_ctrl_grip, to_path("/user/hand/left/input/grip/pose")},
            {a_ctrl_grip, to_path("/user/hand/right/input/grip/pose")},
            {a_ctrl_exit, to_path("/user/hand/left/input/menu/click")},
            {a_ctrl_exit, to_path("/user/hand/right/input/menu/click")},
        };
        XrInteractionProfileSuggestedBinding sb2{
            XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING, nullptr, p_simple, 4, simple_binds};
        HTV_LOGI("Suggest simple_controller -> %d", pfn_sug(inst, &sb2));
    }

    XrSessionActionSetsAttachInfo att_ci{XR_TYPE_SESSION_ACTION_SETS_ATTACH_INFO, nullptr, 1, &aset};
    pfn_att(sess, &att_ci);

    XrSpace ctrl_sp[2] = {XR_NULL_HANDLE, XR_NULL_HANDLE};
    for (int h = 0; h < 2; ++h) {
        XrActionSpaceCreateInfo as_ci{};
        as_ci.type = XR_TYPE_ACTION_SPACE_CREATE_INFO;
        as_ci.action = a_ctrl_grip;
        as_ci.subactionPath = p_hand[h];
        as_ci.poseInActionSpace.orientation.w = 1.0f;
        pfn_casp(sess, &as_ci, &ctrl_sp[h]);
    }

    std::string localized_tap_r = "(n/a)";
    if (ver_mg > 0 && pfn_loc_name && p_r_tap_click != XR_NULL_PATH) {
        XrInputSourceLocalizedNameGetInfo lni{
            XR_TYPE_INPUT_SOURCE_LOCALIZED_NAME_GET_INFO, nullptr, p_r_tap_click,
            XR_INPUT_SOURCE_LOCALIZED_NAME_USER_PATH_BIT | XR_INPUT_SOURCE_LOCALIZED_NAME_COMPONENT_BIT};
        char lbuf[128] = {};
        uint32_t ln = 0;
        if (pfn_loc_name(sess, &lni, sizeof(lbuf), &ln, lbuf) == XR_SUCCESS && lbuf[0] != '\0') {
            localized_tap_r = lbuf;
        }
    }

    // Launch asynchronous HUD Canvas worker thread so 90 Hz VR loop NEVER blocks on CPU Canvas drawing
    jobject gCallback = env->NewGlobalRef(callbackObj);
    jobject gBitmap   = env->NewGlobalRef(hudBitmap);
    AsyncHudState hud_async;
    const size_t hud_bytes = static_cast<size_t>(hudW) * static_cast<size_t>(hudH) * 4u;
    hud_async.ready_rgba.resize(hud_bytes);
    hud_async.work_rgba.resize(hud_bytes);

    std::thread hud_worker([&]() {
        JNIEnv* wenv = nullptr;
        if (jvm->AttachCurrentThread(&wenv, nullptr) != JNI_OK || !wenv) {
            HTV_LOGE("HUD worker failed to attach to JVM");
            return;
        }
        jintArray wInts = wenv->NewIntArray(kIntCount);
        jfloatArray wFloats = wenv->NewFloatArray(kFloatCount);
        jclass strCls = wenv->FindClass("java/lang/String");
        jobjectArray wStrs = wenv->NewObjectArray(kStrCount, strCls, nullptr);
        const size_t row_bytes = static_cast<size_t>(hudW) * 4u;

        while (true) {
            std::array<jint, kIntCount> li{};
            std::array<jfloat, kFloatCount> lf{};
            std::array<std::string, kStrCount> ls;
            bool new_mg = false;
            {
                std::unique_lock<std::mutex> lk(hud_async.mu);
                hud_async.cv.wait(lk, [&]() { return hud_async.stop || hud_async.job_pending; });
                if (hud_async.stop) break;
                li = hud_async.job_ints;
                lf = hud_async.job_floats;
                ls = hud_async.job_strs;
                new_mg = hud_async.job_new_mg;
                hud_async.job_pending = false;
                hud_async.job_new_mg = false;
            }

            wenv->SetIntArrayRegion(wInts, 0, kIntCount, li.data());
            wenv->SetFloatArrayRegion(wFloats, 0, kFloatCount, lf.data());
            for (int i = 0; i < kStrCount; ++i) {
                jstring js = wenv->NewStringUTF(ls[i].c_str());
                wenv->SetObjectArrayElement(wStrs, i, js);
                wenv->DeleteLocalRef(js);
            }
            wenv->CallVoidMethod(gCallback, midRender, wInts, wFloats, wStrs, new_mg ? JNI_TRUE : JNI_FALSE);
            if (wenv->ExceptionCheck()) {
                wenv->ExceptionClear();
            }

            void* px = nullptr;
            if (AndroidBitmap_lockPixels(wenv, gBitmap, &px) == ANDROID_BITMAP_RESULT_SUCCESS && px) {
                const auto* src = static_cast<const uint8_t*>(px);
                for (int y = 0; y < hudH; ++y) {
                    std::memcpy(hud_async.work_rgba.data() + static_cast<size_t>(hudH - 1 - y) * row_bytes,
                                src + static_cast<size_t>(y) * row_bytes,
                                row_bytes);
                }
                AndroidBitmap_unlockPixels(wenv, gBitmap);

                std::lock_guard<std::mutex> lk(hud_async.mu);
                hud_async.ready_rgba.swap(hud_async.work_rgba);
                hud_async.upload_ready = true;
            }
        }

        wenv->DeleteLocalRef(wInts);
        wenv->DeleteLocalRef(wFloats);
        wenv->DeleteLocalRef(wStrs);
        wenv->DeleteLocalRef(strCls);
        jvm->DetachCurrentThread();
    });

    std::vector<XrView> views(view_n);
    std::vector<XrCompositionLayerProjectionView> proj_views(view_n);

    XrPosef quad_pose{};
    quad_pose.orientation = {0.0f, 0.0f, 0.0f, 1.0f};
    quad_pose.position = {0.0f, 0.0f, -1.45f};
    const XrExtent2Df quad_size = {1.46f, 1.46f * static_cast<float>(hudH) / static_cast<float>(hudW)};
    bool quad_initialized = false;

    bool session_running = false;
    bool mm_resumed = false;
    int32_t session_state = XR_SESSION_STATE_IDLE;
    int64_t last_hud_kick_ms = 0;
    int64_t fps_window_start = mono_ms();
    int fps_frames = 0;
    int fps_x10 = 0;
    uint64_t total_frames = 0;
    uint64_t hud_uploads = 0;
    bool hud_has_initial_texture = false;

    int mg_count[2][5] = {};
    int64_t mg_last_ms[2][5] = {};
    int64_t hand_mg_pulse_ms[2] = {};
    int mg_float_count[2] = {};
    bool prev_index_pinch[2] = {false, false};
    std::vector<std::string> recent_events;
    static const char* kSlotLabelZh[5] = {"左滑", "右滑", "前滑", "后滑", "拇指轻点"};

    while (!g_stop_requested.load(std::memory_order_acquire)) {
        // 1. Poll events
        XrEventDataBuffer ev{};
        ev.type = XR_TYPE_EVENT_DATA_BUFFER;
        while (pfn_poll(inst, &ev) == XR_SUCCESS) {
            if (ev.type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED) {
                const auto* sc = reinterpret_cast<const XrEventDataSessionStateChanged*>(&ev);
                session_state = sc->state;
                HTV_LOGI("SessionState -> %d", session_state);
                if (session_state == XR_SESSION_STATE_READY && !session_running) {
                    XrSessionBeginInfo sbi{
                        XR_TYPE_SESSION_BEGIN_INFO, nullptr, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO};
                    if (pfn_begin(sess, &sbi) == XR_SUCCESS) {
                        session_running = true;
                        if (pfn_res_mm && mm_props.supportsSimultaneousHandsAndControllers == XR_TRUE && !mm_resumed) {
                            XrSimultaneousHandsAndControllersTrackingResumeInfoMETA ri{
                                XR_TYPE_SIMULTANEOUS_HANDS_AND_CONTROLLERS_TRACKING_RESUME_INFO_META, nullptr};
                            if (pfn_res_mm(sess, &ri) == XR_SUCCESS) {
                                mm_resumed = true;
                                HTV_LOGI("Simultaneous hands+controllers RESUMED");
                            }
                        }
                    }
                } else if (session_state == XR_SESSION_STATE_STOPPING && session_running) {
                    if (pfn_pau_mm && mm_resumed) {
                        XrSimultaneousHandsAndControllersTrackingPauseInfoMETA pi{
                            XR_TYPE_SIMULTANEOUS_HANDS_AND_CONTROLLERS_TRACKING_PAUSE_INFO_META, nullptr};
                        pfn_pau_mm(sess, &pi);
                        mm_resumed = false;
                    }
                    pfn_end(sess);
                    session_running = false;
                } else if (session_state == XR_SESSION_STATE_EXITING ||
                           session_state == XR_SESSION_STATE_LOSS_PENDING) {
                    g_stop_requested.store(true, std::memory_order_release);
                }
            }
            ev = {};
            ev.type = XR_TYPE_EVENT_DATA_BUFFER;
        }

        if (!session_running) {
            usleep(12000);
            continue;
        }

        // 2. WaitFrame + BeginFrame
        XrFrameWaitInfo fwi{XR_TYPE_FRAME_WAIT_INFO, nullptr};
        XrFrameState fstate{XR_TYPE_FRAME_STATE, nullptr, 0, 0, XR_FALSE};
        if (pfn_wframe(sess, &fwi, &fstate) != XR_SUCCESS) {
            usleep(8000);
            continue;
        }
        XrFrameBeginInfo fbi{XR_TYPE_FRAME_BEGIN_INFO, nullptr};
        if (pfn_bframe(sess, &fbi) != XR_SUCCESS) {
            continue;
        }

        const int64_t now = mono_ms();
        ++total_frames;
        ++fps_frames;
        if (now - fps_window_start >= 500) {
            fps_x10 = static_cast<int>((fps_frames * 10000LL) / std::max<int64_t>(1, now - fps_window_start));
            fps_frames = 0;
            fps_window_start = now;
        }

        // 3. Place or recenter HUD quad comfortably in front of head (1.45 m away so hands never clip it)
        if ((!quad_initialized || g_recenter_requested.exchange(false)) &&
            view_sp != XR_NULL_HANDLE && local_sp != XR_NULL_HANDLE && fstate.predictedDisplayTime > 0) {
            XrSpaceLocation hloc{XR_TYPE_SPACE_LOCATION, nullptr, 0, {{0, 0, 0, 1}, {0, 0, 0}}};
            if (pfn_lspace(view_sp, local_sp, fstate.predictedDisplayTime, &hloc) == XR_SUCCESS &&
                (hloc.locationFlags & (XR_SPACE_LOCATION_POSITION_VALID_BIT | XR_SPACE_LOCATION_ORIENTATION_VALID_BIT)) ==
                    (XR_SPACE_LOCATION_POSITION_VALID_BIT | XR_SPACE_LOCATION_ORIENTATION_VALID_BIT)) {
                XrVector3f fwd = quat_rotate(hloc.pose.orientation, {0.0f, 0.0f, -1.0f});
                fwd.y = 0.0f;
                const float flen = v_len(fwd);
                if (flen > 1e-3f) {
                    fwd = v_mul(fwd, 1.0f / flen);
                    const float yaw = std::atan2(-fwd.x, -fwd.z);
                    quad_pose.orientation = {0.0f, std::sin(yaw * 0.5f), 0.0f, std::cos(yaw * 0.5f)};
                    quad_pose.position = {
                        hloc.pose.position.x + fwd.x * 1.52f,
                        hloc.pose.position.y + 0.12f,
                        hloc.pose.position.z + fwd.z * 1.52f,
                    };
                    quad_initialized = true;
                }
            }
        }

        // 4. Sync actions & read microgestures
        XrActiveActionSet aas{aset, XR_NULL_PATH};
        XrActionsSyncInfo sync_ci{XR_TYPE_ACTIONS_SYNC_INFO, nullptr, 1, &aas};
        const XrResult sync_res = pfn_sync(sess, &sync_ci);

        bool new_mg_event = false;
        int mg_active_mask[2] = {0, 0};
        int mg_state_mask[2] = {0, 0};
        int mg_float_active[2] = {0, 0};
        float mg_float_val[2] = {0.0f, 0.0f};

        for (int h = 0; h < 2; ++h) {
            if (total_frames > 10) {
                XrActionStateGetInfo egi{XR_TYPE_ACTION_STATE_GET_INFO, nullptr, a_ctrl_exit, p_hand[h]};
                XrActionStateBoolean est{XR_TYPE_ACTION_STATE_BOOLEAN, nullptr, XR_FALSE, XR_FALSE, 0, XR_FALSE};
                if (pfn_getb(sess, &egi, &est) == XR_SUCCESS &&
                    est.isActive == XR_TRUE && est.currentState == XR_TRUE && est.changedSinceLastSync == XR_TRUE) {
                    HTV_LOGI("Controller exit button pressed (hand=%d)", h);
                    g_stop_requested.store(true, std::memory_order_release);
                }
            }

            if (ver_mg > 0) {
                XrActionStateGetInfo fgi{XR_TYPE_ACTION_STATE_GET_INFO, nullptr, a_mg_tap_float, p_hand[h]};
                XrActionStateFloat fst{XR_TYPE_ACTION_STATE_FLOAT, nullptr, 0.0f, XR_FALSE, 0, XR_FALSE};
                if (pfn_getf && pfn_getf(sess, &fgi, &fst) == XR_SUCCESS) {
                    mg_float_active[h] = (fst.isActive == XR_TRUE) ? 1 : 0;
                    mg_float_val[h] = fst.currentState;
                    if (fst.isActive == XR_TRUE && fst.currentState > 0.5f && fst.changedSinceLastSync == XR_TRUE) {
                        ++mg_float_count[h];
                    }
                }
                for (int s = 0; s < 5; ++s) {
                    XrActionStateGetInfo gi{XR_TYPE_ACTION_STATE_GET_INFO, nullptr, a_mg[s], p_hand[h]};
                    XrActionStateBoolean bst{XR_TYPE_ACTION_STATE_BOOLEAN, nullptr, XR_FALSE, XR_FALSE, 0, XR_FALSE};
                    if (pfn_getb(sess, &gi, &bst) == XR_SUCCESS) {
                        if (bst.isActive == XR_TRUE) mg_active_mask[h] |= (1 << s);
                        if (bst.currentState == XR_TRUE) {
                            mg_state_mask[h] |= (1 << s);
                            if (bst.changedSinceLastSync == XR_TRUE) {
                                ++mg_count[h][s];
                                mg_last_ms[h][s] = now;
                                hand_mg_pulse_ms[h] = now;
                                new_mg_event = true;
                                char ev_buf[160];
                                const char* hstr = (h == 0) ? "L 左手" : "R 右手";
                                if (s == 4) {
                                    std::snprintf(ev_buf, sizeof(ev_buf), "%s · %s (bool=1 float=%.1f #%d)",
                                                  hstr, kSlotLabelZh[s], mg_float_val[h], mg_count[h][s]);
                                } else {
                                    std::snprintf(ev_buf, sizeof(ev_buf), "%s · %s (bool=1 #%d)",
                                                  hstr, kSlotLabelZh[s], mg_count[h][s]);
                                }
                                HTV_LOGI("MICROGESTURE TRIGGER: %s", ev_buf);
                                recent_events.insert(recent_events.begin(), ev_buf);
                                if (recent_events.size() > 6) recent_events.resize(6);
                            }
                        }
                    }
                }
            }
        }

        // 5. Locate hands (joints + Aim + DataSource) and controllers
        HandVisualFrame hvis[2]{};
        int ds_active[2] = {0, 0};
        int ds_source[2] = {0, 0};
        int cursor_valid[2] = {0, 0};
        float cursor_u[2] = {0.5f, 0.5f};
        float cursor_v[2] = {0.5f, 0.5f};
        float ctrl_dist_cm[2] = {-1.0f, -1.0f};
        int hovered_btn = 0;

        for (int h = 0; h < 2; ++h) {
            const int64_t pulse_age = (hand_mg_pulse_ms[h] > 0) ? (now - hand_mg_pulse_ms[h]) : 9999;
            hvis[h].mg_pulse = (pulse_age < 450) ? (1.0f - static_cast<float>(pulse_age) / 450.0f) : 0.0f;

            XrSpaceLocation cloc{XR_TYPE_SPACE_LOCATION, nullptr, 0, {{0, 0, 0, 1}, {0, 0, 0}}};
            if (ctrl_sp[h] != XR_NULL_HANDLE && fstate.predictedDisplayTime > 0 &&
                pfn_lspace(ctrl_sp[h], local_sp, fstate.predictedDisplayTime, &cloc) == XR_SUCCESS &&
                (cloc.locationFlags & XR_SPACE_LOCATION_POSITION_TRACKED_BIT) != 0) {
                hvis[h].ctrl_tracked = true;
                hvis[h].ctrl_pose = cloc.pose;
            }

            if (pfn_lht && ht[h] != XR_NULL_HANDLE && fstate.predictedDisplayTime > 0) {
                XrHandTrackingScaleFB scale_st{};
                scale_st.type = XR_TYPE_HAND_TRACKING_SCALE_FB;
                scale_st.next = nullptr;
                XrHandTrackingDataSourceStateEXT ds_st{
                    XR_TYPE_HAND_TRACKING_DATA_SOURCE_STATE_EXT,
                    (ver_mesh > 0) ? static_cast<void*>(&scale_st) : nullptr,
                    XR_FALSE, 0};
                XrHandTrackingAimStateFB aim_st{};
                aim_st.type = XR_TYPE_HAND_TRACKING_AIM_STATE_FB;
                aim_st.next = (ver_ds > 0) ? static_cast<void*>(&ds_st)
                                           : ((ver_mesh > 0) ? static_cast<void*>(&scale_st) : nullptr);
                XrHandJointLocationsEXT locs{};
                locs.type = XR_TYPE_HAND_JOINT_LOCATIONS_EXT;
                locs.next = (ver_aim > 0) ? static_cast<void*>(&aim_st) : aim_st.next;
                locs.jointCount = XR_HAND_JOINT_COUNT_EXT;
                locs.jointLocations = hvis[h].joints;
                XrHandJointsLocateInfoEXT li{
                    XR_TYPE_HAND_JOINTS_LOCATE_INFO_EXT, nullptr, local_sp, fstate.predictedDisplayTime};
                if (pfn_lht(ht[h], &li, &locs) == XR_SUCCESS) {
                    hvis[h].joints_active = (locs.isActive == XR_TRUE);
                    if (ver_ds > 0) {
                        ds_active[h] = (ds_st.isActive == XR_TRUE) ? 1 : 0;
                        ds_source[h] = ds_st.dataSource;
                    }
                    if (ver_aim > 0) {
                        hvis[h].aim_status = aim_st.status;
                        hvis[h].pinch[0] = aim_st.pinchStrengthIndex;
                        hvis[h].pinch[1] = aim_st.pinchStrengthMiddle;
                        hvis[h].pinch[2] = aim_st.pinchStrengthRing;
                        hvis[h].pinch[3] = aim_st.pinchStrengthLittle;

                        if (locs.isActive == XR_TRUE &&
                            (aim_st.status & XR_HAND_TRACKING_AIM_VALID_BIT_FB) != 0) {
                            hvis[h].aim_valid = true;
                            hvis[h].aim_pose = aim_st.aimPose;
                            float u = 0.0f, v = 0.0f;
                            XrVector3f hit{};
                            if (intersect_ray_quad(aim_st.aimPose, quad_pose, quad_size, u, v, hit)) {
                                cursor_valid[h] = 1;
                                cursor_u[h] = u;
                                cursor_v[h] = v;
                                hvis[h].aim_hit_valid = true;
                                hvis[h].aim_hit = hit;
                                const int btn = hit_test_button(u, v);
                                if (btn != 0) hovered_btn = btn;

                                const bool idx_now = (aim_st.status & XR_HAND_TRACKING_AIM_INDEX_PINCHING_BIT_FB) != 0;
                                if (idx_now && !prev_index_pinch[h] && btn != 0) {
                                    if (btn == 1) {
                                        g_recenter_requested.store(true, std::memory_order_release);
                                    } else if (btn == 2) {
                                        HTV_LOGI("HUD Exit button pinched by hand=%d", h);
                                        g_stop_requested.store(true, std::memory_order_release);
                                    }
                                }
                                prev_index_pinch[h] = idx_now;
                            } else {
                                prev_index_pinch[h] = (aim_st.status & XR_HAND_TRACKING_AIM_INDEX_PINCHING_BIT_FB) != 0;
                            }
                        } else {
                            prev_index_pinch[h] = false;
                        }
                    }
                    if (hvis[h].ctrl_tracked && hvis[h].joints_active &&
                        (hvis[h].joints[XR_HAND_JOINT_PALM_EXT].locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT) != 0) {
                        const float dm = v_len(v_sub(hvis[h].joints[XR_HAND_JOINT_PALM_EXT].pose.position, cloc.pose.position));
                        ctrl_dist_cm[h] = dm * 100.0f;
                    }
                }
            }
        }

        // 6. Kick asynchronous HUD redraw (~25 Hz or immediately on microgesture event) — NEVER blocks VR thread!
        if (fstate.shouldRender == XR_TRUE && (new_mg_event || last_hud_kick_ms == 0 || (now - last_hud_kick_ms) >= 40)) {
            std::string prof_str[2] = {"NONE", "NONE"};
            if (pfn_cur_prof && pfn_p2s) {
                for (int h = 0; h < 2; ++h) {
                    XrInteractionProfileState ips{XR_TYPE_INTERACTION_PROFILE_STATE, nullptr, XR_NULL_PATH};
                    if (pfn_cur_prof(sess, p_hand[h], &ips) == XR_SUCCESS && ips.interactionProfile != XR_NULL_PATH) {
                        char pbuf[256] = {};
                        uint32_t pn = 0;
                        if (pfn_p2s(inst, ips.interactionProfile, sizeof(pbuf), &pn, pbuf) == XR_SUCCESS) {
                            prof_str[h] = short_profile_name(pbuf);
                        }
                    }
                }
            }
            uint32_t bound_tap = 0;
            if (ver_mg > 0 && pfn_enum_src) {
                XrBoundSourcesForActionEnumerateInfo bsei{
                    XR_TYPE_BOUND_SOURCES_FOR_ACTION_ENUMERATE_INFO, nullptr, a_mg[4]};
                pfn_enum_src(sess, &bsei, 0, &bound_tap, nullptr);
            }
            char mg_raw[PROP_VALUE_MAX] = {};
            __system_property_get("pxr.quest_hand.mg", mg_raw);

            std::array<jint, kIntCount> ints{};
            ints[0] = static_cast<jint>(ver_aim);
            ints[1] = static_cast<jint>(ver_ds);
            ints[2] = static_cast<jint>(ver_mg);
            ints[3] = static_cast<jint>(ver_mm);
            ints[4] = mm_resumed ? 1 : 0;
            ints[5] = session_state;
            ints[6] = fps_x10;
            ints[7] = static_cast<jint>(sync_res);
            ints[8] = static_cast<jint>(bound_tap);
            ints[9] = (mg_raw[0] == '1') ? 1 : 0;
            ints[10] = hovered_btn;
            ints[11] = (ver_mesh > 0 && mesh_verts[0] > 0 && mesh_verts[1] > 0) ? static_cast<jint>(ver_mesh) : 0;

            std::array<jfloat, kFloatCount> floats{};
            for (int h = 0; h < 2; ++h) {
                const int b = 12 + h * 26;
                ints[b + 0] = hvis[h].joints_active ? 1 : 0;
                ints[b + 1] = ds_active[h];
                ints[b + 2] = ds_source[h];
                ints[b + 3] = static_cast<jint>(hvis[h].aim_status & 0xFFFFFFFFULL);
                ints[b + 4] = cursor_valid[h];
                ints[b + 5] = hvis[h].ctrl_tracked ? 1 : 0;
                ints[b + 6] = mg_active_mask[h];
                ints[b + 7] = mg_state_mask[h];
                for (int s = 0; s < 5; ++s) {
                    ints[b + 8 + s] = mg_count[h][s];
                    const int64_t age = (mg_last_ms[h][s] > 0) ? (now - mg_last_ms[h][s]) : 9999;
                    ints[b + 13 + s] = (age < 900) ? static_cast<jint>(900 - age) : 0;
                }
                ints[b + 18] = mg_float_active[h];
                ints[b + 19] = mg_float_count[h];

                const int fb = h * 10;
                for (int f = 0; f < 4; ++f) floats[fb + f] = hvis[h].pinch[f];
                floats[fb + 4] = cursor_u[h];
                floats[fb + 5] = cursor_v[h];
                floats[fb + 6] = ctrl_dist_cm[h];
                floats[fb + 7] = mg_float_val[h];
            }

            {
                std::lock_guard<std::mutex> lk(hud_async.mu);
                hud_async.job_ints = ints;
                hud_async.job_floats = floats;
                hud_async.job_strs[0] = prof_str[0];
                hud_async.job_strs[1] = prof_str[1];
                hud_async.job_strs[2] = mg_raw[0] ? std::string(mg_raw) : std::string("(empty)");
                hud_async.job_strs[3] = localized_tap_r;
                for (int i = 0; i < 6; ++i) {
                    hud_async.job_strs[4 + i] = (i < static_cast<int>(recent_events.size())) ? recent_events[i] : std::string();
                }
                hud_async.job_pending = true;
                if (new_mg_event) hud_async.job_new_mg = true;
            }
            hud_async.cv.notify_one();
            last_hud_kick_ms = now;
        }

        // 7. Non-blocking fast GPU upload if HUD worker finished a new frame (~0.3 ms)
        if (fstate.shouldRender == XR_TRUE) {
            bool do_upload = false;
            {
                std::lock_guard<std::mutex> lk(hud_async.mu);
                do_upload = hud_async.upload_ready;
            }
            if (do_upload) {
                uint32_t img_idx = 0;
                XrSwapchainImageAcquireInfo ai{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO, nullptr};
                if (pfn_acq(hud_sc, &ai, &img_idx) == XR_SUCCESS) {
                    XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO, nullptr, XR_INFINITE_DURATION};
                    if (pfn_wait_img(hud_sc, &wi) == XR_SUCCESS && img_idx < hud_imgs.size()) {
                        std::lock_guard<std::mutex> lk(hud_async.mu);
                        glBindTexture(GL_TEXTURE_2D, hud_imgs[img_idx].image);
                        glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
                        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, hudW, hudH, GL_RGBA, GL_UNSIGNED_BYTE,
                                        hud_async.ready_rgba.data());
                        glBindTexture(GL_TEXTURE_2D, 0);
                        hud_async.upload_ready = false;
                        hud_has_initial_texture = true;
                        ++hud_uploads;
                        if (hud_uploads == 1) {
                            HTV_LOGI("First async HUD frame uploaded (%dx%d, state=%d, sync=%d)",
                                     hudW, hudH, session_state, sync_res);
                        }
                    }
                    XrSwapchainImageReleaseInfo rel_i{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO, nullptr};
                    pfn_rel(hud_sc, &rel_i);
                }
            }
        }

        // 8. Render stereo 3D hands + aim rays + controllers + grid at full 90 FPS & submit layers
        std::vector<const XrCompositionLayerBaseHeader*> layers;
        XrCompositionLayerProjection proj_layer{};
        XrCompositionLayerQuad quad_layer{};

        if (fstate.shouldRender == XR_TRUE) {
            // Submit Quad HUD behind hands? Wait: in OpenXR compositor, later layers composite ON TOP
            // of earlier layers! Submitting Quad BEFORE Projection? No, Projection is OPAQUE so Quad
            // MUST be submitted AFTER Projection to be visible; putting Quad at 1.45m with alpha blend
            // keeps it readable, and we can draw our hands clearly in front of the dark studio background
            // (and even draw an extra depth-clean HUD? Wait: Quad overlays Projection regardless of depth,
            // so placing Quad slightly higher/comfortably at y=+0.16m lets you hold your 3D hands right
            // below/in front of the panel without the Quad covering your 3D hands!).
            if (has_3d && pfn_lviews) {
                XrViewLocateInfo vli{
                    XR_TYPE_VIEW_LOCATE_INFO, nullptr, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO,
                    fstate.predictedDisplayTime, local_sp};
                XrViewState vst{XR_TYPE_VIEW_STATE, nullptr, 0};
                for (auto& v : views) v = {XR_TYPE_VIEW, nullptr, {{0, 0, 0, 1}, {0, 0, 0}}, {-0.7f, 0.7f, 0.7f, -0.7f}};
                uint32_t vout = 0;
                if (pfn_lviews(sess, &vli, &vst, view_n, &vout, views.data()) == XR_SUCCESS && vout > 0) {
                    bool all_eyes_ok = true;
                    for (uint32_t i = 0; i < vout; ++i) {
                        if (eye_sc[i] == XR_NULL_HANDLE || eye_imgs[i].empty()) {
                            all_eyes_ok = false;
                            break;
                        }
                        uint32_t img_idx = 0;
                        XrSwapchainImageAcquireInfo ai{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO, nullptr};
                        if (pfn_acq(eye_sc[i], &ai, &img_idx) != XR_SUCCESS) {
                            all_eyes_ok = false;
                            break;
                        }
                        XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO, nullptr, XR_INFINITE_DURATION};
                        if (pfn_wait_img(eye_sc[i], &wi) == XR_SUCCESS && img_idx < eye_imgs[i].size()) {
                            renderer3d.render_eye(eye_imgs[i][img_idx].image, views[i], hvis);
                        }
                        XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO, nullptr};
                        pfn_rel(eye_sc[i], &ri);

                        proj_views[i] = {};
                        proj_views[i].type = XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW;
                        proj_views[i].pose = views[i].pose;
                        proj_views[i].fov = views[i].fov;
                        proj_views[i].subImage.swapchain = eye_sc[i];
                        proj_views[i].subImage.imageRect = {{0, 0}, {static_cast<int32_t>(kEyeW), static_cast<int32_t>(kEyeH)}};
                    }
                    if (all_eyes_ok) {
                        proj_layer.type = XR_TYPE_COMPOSITION_LAYER_PROJECTION;
                        proj_layer.space = local_sp;
                        proj_layer.viewCount = vout;
                        proj_layer.views = proj_views.data();
                        layers.push_back(reinterpret_cast<const XrCompositionLayerBaseHeader*>(&proj_layer));
                    }
                }
            }

            if (hud_has_initial_texture) {
                quad_layer.type = XR_TYPE_COMPOSITION_LAYER_QUAD;
                quad_layer.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
                quad_layer.space = local_sp;
                quad_layer.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
                quad_layer.subImage.swapchain = hud_sc;
                quad_layer.subImage.imageRect = {{0, 0}, {hudW, hudH}};
                quad_layer.pose = quad_pose;
                quad_layer.size = quad_size;
                layers.push_back(reinterpret_cast<const XrCompositionLayerBaseHeader*>(&quad_layer));
            }
        }

        XrFrameEndInfo fei{};
        fei.type = XR_TYPE_FRAME_END_INFO;
        fei.displayTime = fstate.predictedDisplayTime;
        fei.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
        fei.layerCount = static_cast<uint32_t>(layers.size());
        fei.layers = layers.empty() ? nullptr : layers.data();
        const XrResult ef_res = pfn_eframe(sess, &fei);
        if (total_frames == 1) {
            HTV_LOGI("First xrEndFrame -> %d (shouldRender=%u layers=%zu)", ef_res, fstate.shouldRender, layers.size());
        }
    }

    HTV_LOGI("Render loop ended (frames=%llu hud_uploads=%llu last_fps=%.1f state=%d)",
             (unsigned long long)total_frames, (unsigned long long)hud_uploads, fps_x10 / 10.0f, session_state);

    // Stop HUD worker before tearing down global refs & session
    {
        std::lock_guard<std::mutex> lk(hud_async.mu);
        hud_async.stop = true;
    }
    hud_async.cv.notify_all();
    if (hud_worker.joinable()) hud_worker.join();
    env->DeleteGlobalRef(gCallback);
    env->DeleteGlobalRef(gBitmap);

    if (pfn_pau_mm && mm_resumed) {
        XrSimultaneousHandsAndControllersTrackingPauseInfoMETA pi{
            XR_TYPE_SIMULTANEOUS_HANDS_AND_CONTROLLERS_TRACKING_PAUSE_INFO_META, nullptr};
        pfn_pau_mm(sess, &pi);
    }
    if (session_running) pfn_end(sess);
    for (int h = 0; h < 2; ++h) {
        if (ht[h] && pfn_dht) pfn_dht(ht[h]);
        if (ctrl_sp[h] && pfn_dsp) pfn_dsp(ctrl_sp[h]);
    }
    if (view_sp && pfn_dsp) pfn_dsp(view_sp);
    if (local_sp && pfn_dsp) pfn_dsp(local_sp);
    if (aset && pfn_das) pfn_das(aset);
    if (hud_sc) pfn_dsc(hud_sc);
    for (auto sc : eye_sc) if (sc) pfn_dsc(sc);
    renderer3d.shutdown();
    pfn_ds(sess);
    pfn_di(inst);

    eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    eglDestroySurface(dpy, esurf);
    eglDestroyContext(dpy, ectx);
    eglTerminate(dpy);
    dlclose(fl);

    HTV_LOGI("OpenXR tester session exited cleanly");
    return 0;
}
