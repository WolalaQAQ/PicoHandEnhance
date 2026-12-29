#include "mm_layer.h"
#include "xrshell_hand_mesh.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#ifndef _WIN32
#include <time.h>
#endif

#ifdef __ANDROID__
#include <android/log.h>
#include <sys/system_properties.h>
#define MM_LOGI(...) __android_log_print(ANDROID_LOG_INFO,  "PicoMultimodalXR", __VA_ARGS__)
#define MM_LOGW(...) __android_log_print(ANDROID_LOG_WARN,  "PicoMultimodalXR", __VA_ARGS__)
#define MM_LOGE(...) __android_log_print(ANDROID_LOG_ERROR, "PicoMultimodalXR", __VA_ARGS__)
#else
#define MM_LOGI(...) do {} while (0)
#define MM_LOGW(...) do {} while (0)
#define MM_LOGE(...) do {} while (0)
#endif

namespace pico_mm_xr {

namespace {

constexpr const char* kPropMultimodalEn   = "persist.pxr.multimodal.enable";
constexpr const char* kPropHandExtEn      = "persist.pxr.hand_ext.enable";
constexpr const char* kPropDominantHand   = "persist.pxr.hand_ext.dominant_hand";
constexpr const char* kPropMenuGesture    = "persist.pxr.quest_hand.menu_gesture";
constexpr const char* kPropSuppressHeld   = "persist.pxr.multimodal.suppress_held";
constexpr const char* kPropSuppressCm     = "persist.pxr.multimodal.suppress_cm";
constexpr const char* kPropActiveInputDev = "pvr.active.input_device";
constexpr const char* kPropMicrogesture   = "pxr.quest_hand.mg";
constexpr const char* kPropSysLocale      = "persist.sys.locale";
constexpr const char* kPropProdLocale     = "ro.product.locale";

constexpr uint64_t kPicoApiClassOnlyBit = 0x08ULL; // Enables XR_PICO_android_controller_function_ext_enable

constexpr const char* kHandInteractionProfile = "/interaction_profiles/ext/hand_interaction_ext";
constexpr int64_t     kMgEventMaxAgeMs        = 600;

struct CtrlActionHint {
    int side = -1;     // 0 = left, 1 = right, 2 = both (disambiguated by subactionPath)
    int priority = 0;  // 2 = grip/pose, 1 = aim/pose
};

struct MgBinding {
    XrAction action = XR_NULL_HANDLE;
    XrPath   binding_path = XR_NULL_PATH;
    int      side = -1; // 0 = left, 1 = right
    int      slot = -1; // 0=left, 1=right, 2=forward, 3=backward, 4=tap_thumb
};

struct MgSyncedSideState {
    bool   active = false;
    bool   current = false;
    XrTime fire_time = 0;
};

struct CombinedActionEdge {
    bool     has_prev = false;
    bool     was_active = false;
    bool     prev_bool = false;
    float    prev_float = 0.0f;
    XrTime   last_change_time = 0;
    uint64_t eval_sync_gen = 0;
    bool     eval_changed = false;
    XrTime   eval_change_time = 0;
};

struct InstanceState {
    uint64_t   obj_id = 0;
    XrInstance handle = XR_NULL_HANDLE;
    bool       multimodal_enabled = false;
    bool       native_meta_passthrough = false;
    bool       multimodal_supported = false;
    bool       app_requested_pico_ctrl_ext = false;

    bool       fb_aim_enabled = false;
    bool       native_fb_aim_passthrough = false;
    bool       fb_mesh_enabled = false;
    bool       native_fb_mesh_passthrough = false;
    bool       data_source_enabled = false;
    bool       native_data_source_passthrough = false;
    bool       microgestures_enabled = false;
    bool       native_microgestures_passthrough = false;
    int        runtime_dominant_side = -1; // -1 = unknown, 0 = left, 1 = right
    bool       had_native_hand_profile_bindings = false;

    PFN_xrDestroyInstance                                      pfn_destroy_instance = nullptr;
    PFN_xrGetSystemProperties                                  pfn_get_system_properties = nullptr;
    PFN_xrCreateSession                                        pfn_create_session = nullptr;
    PFN_xrDestroySession                                       pfn_destroy_session = nullptr;
    PFN_xrPollEvent                                            pfn_poll_event = nullptr;
    PFN_xrStringToPath                                         pfn_string_to_path = nullptr;
    PFN_xrPathToString                                         pfn_path_to_string = nullptr;
    PFN_xrSuggestInteractionProfileBindings                    pfn_suggest_bindings = nullptr;
    PFN_xrCreateActionSet                                      pfn_create_action_set = nullptr;
    PFN_xrDestroyActionSet                                     pfn_destroy_action_set = nullptr;
    PFN_xrCreateAction                                         pfn_create_action = nullptr;
    PFN_xrDestroyAction                                        pfn_destroy_action = nullptr;
    PFN_xrAttachSessionActionSets                              pfn_attach_action_sets = nullptr;
    PFN_xrGetCurrentInteractionProfile                         pfn_get_current_interaction_profile = nullptr;
    PFN_xrSyncActions                                          pfn_sync_actions = nullptr;
    PFN_xrGetActionStateBoolean                                pfn_get_action_state_boolean = nullptr;
    PFN_xrGetActionStateFloat                                  pfn_get_action_state_float = nullptr;
    PFN_xrEnumerateBoundSourcesForAction                       pfn_enumerate_bound_sources = nullptr;
    PFN_xrGetInputSourceLocalizedName                          pfn_get_input_source_localized_name = nullptr;
    PFN_xrCreateReferenceSpace                                 pfn_create_reference_space = nullptr;
    PFN_xrCreateActionSpace                                    pfn_create_action_space = nullptr;
    PFN_xrDestroySpace                                         pfn_destroy_space = nullptr;
    PFN_xrLocateSpace                                          pfn_locate_space = nullptr;
    PFN_xrCreateHandTrackerEXT                                 pfn_create_hand_tracker = nullptr;
    PFN_xrDestroyHandTrackerEXT                                pfn_destroy_hand_tracker = nullptr;
    PFN_xrLocateHandJointsEXT                                  pfn_locate_hand_joints = nullptr;
    PFN_xrGetHandMeshFB                                        pfn_native_get_hand_mesh = nullptr;
    PFN_xrSetAppHandTrackingEnabledPico                        pfn_set_app_ht = nullptr;
    PFN_xrGetActiveInputDeviceTypePico                         pfn_get_active_input = nullptr;
    PFN_xrResumeSimultaneousHandsAndControllersTrackingMETA    pfn_native_resume_mm = nullptr;
    PFN_xrPauseSimultaneousHandsAndControllersTrackingMETA     pfn_native_pause_mm = nullptr;

    // Suggested bindings stored per interaction profile so re-suggestion replaces prior bindings cleanly.
    std::unordered_map<XrPath, std::unordered_map<XrAction, CtrlActionHint>> profile_ctrl_actions;
    std::unordered_map<XrAction, CtrlActionHint> ctrl_actions;

    // XR_META_hand_tracking_microgestures suggested bindings on /interaction_profiles/ext/hand_interaction_ext
    std::vector<MgBinding> mg_bindings;
    std::unordered_map<XrPath, std::unordered_set<XrAction>> profile_non_mg_actions;
    std::unordered_set<XrAction> non_mg_actions;
};

struct SessionState {
    uint64_t   obj_id = 0;
    XrSession  handle = XR_NULL_HANDLE;
    XrInstance instance = XR_NULL_HANDLE;
    bool       simultaneous_resumed = false;
    bool       retiring = false;
    uint64_t   suppress_gen = 0;
    bool       held_suppressed[2] = {false, false};
    int32_t    last_observed_input_type = 0;
    int64_t    last_reassert_ms = 0;
    std::vector<XrSpace> ctrl_spaces[2]; // 0 = left, 1 = right

    // XR_META_hand_tracking_microgestures per-session sync state
    std::unordered_set<XrActionSet> attached_action_sets;
    uint64_t sync_gen = 0;
    XrTime   last_sync_time_ns = 0;
    bool     mg_seq_initialized = false;
    uint64_t mg_last_seq[2] = {0, 0};
    bool     mg_hand_profile_active[2] = {true, true};
    std::unordered_map<XrAction, std::array<MgSyncedSideState, 2>> mg_action_states;
    std::unordered_map<XrAction, std::array<CombinedActionEdge, 3>> combined_edges; // 0=L, 1=R, 2=ALL
};

struct SpaceState {
    uint64_t   obj_id = 0;
    XrSpace    handle = XR_NULL_HANDLE;
    XrSession  session = XR_NULL_HANDLE;
    XrInstance instance = XR_NULL_HANDLE;
    bool       is_action_space = false;
    XrAction   action = XR_NULL_HANDLE;
    int        subaction_side = -1; // 0 = left, 1 = right, -1 = unspecified
    int        side = -1;           // resolved 0 = left, 1 = right, -1 = not a controller space
    int        priority = 0;        // 2 = grip/pose, 1 = aim/pose, 0 = none
    XrPosef    pose_in_action_space{{0.0f, 0.0f, 0.0f, 1.0f}, {0.0f, 0.0f, 0.0f}};
    int        in_use = 0;
    bool       retiring = false;
};

struct ActionSetMeta {
    uint64_t   obj_id = 0;
    XrInstance instance = XR_NULL_HANDLE;
    uint32_t   priority = 0;
};

struct ActionMeta {
    uint64_t     obj_id = 0;
    XrInstance   instance = XR_NULL_HANDLE;
    XrActionSet  action_set = XR_NULL_HANDLE;
    XrActionType action_type = 0;
};

struct HandTrackerState {
    uint64_t         obj_id = 0;
    XrHandTrackerEXT handle = XR_NULL_HANDLE;
    XrSession        session = XR_NULL_HANDLE;
    XrInstance       instance = XR_NULL_HANDLE;
    int              side = -1; // 0 = left, 1 = right
    bool             retiring = false;
    bool             has_data_source_info = false;
    bool             fallback_pinch[4] = {false, false, false, false}; // Stock engine geometric fallback hysteresis
};

struct LayerGlobals {
    // Lock ordering: ht_switch_mu (outer) -> mu (inner). Never acquire ht_switch_mu while holding mu.
    std::mutex ht_switch_mu;
    std::mutex mu;
    std::condition_variable space_cv;

    PFN_xrGetInstanceProcAddr real_gipa = nullptr;
    uint64_t next_obj_id = 1;
    int active_simultaneous_count = 0;

    std::unordered_map<XrInstance, InstanceState>          instances;
    std::unordered_map<XrSession, SessionState>            sessions;
    std::unordered_map<XrSpace, SpaceState>                spaces;
    std::unordered_map<XrActionSet, ActionSetMeta>         action_sets;
    std::unordered_map<XrAction, ActionMeta>               actions;
    std::unordered_map<XrHandTrackerEXT, HandTrackerState> hand_trackers;

    TestConfigOverrides test_cfg;
};

LayerGlobals& G() {
    static LayerGlobals g;
    return g;
}

uint64_t alloc_obj_id_locked() {
    return G().next_obj_id++;
}

std::string read_sysprop(const char* key) {
#ifdef __ANDROID__
    char buf[PROP_VALUE_MAX] = {};
    int n = __system_property_get(key, buf);
    if (n <= 0) return {};
    return std::string(buf, static_cast<size_t>(n));
#else
    (void)key;
    return {};
#endif
}

bool is_multimodal_ext_enabled() {
    {
        std::lock_guard<std::mutex> lk(G().mu);
        if (G().test_cfg.active) {
            return G().test_cfg.multimodal_ext_enabled;
        }
    }
    return read_sysprop(kPropMultimodalEn) != "0";
}

bool is_hand_ext_enabled() {
    {
        std::lock_guard<std::mutex> lk(G().mu);
        if (G().test_cfg.active) {
            return G().test_cfg.hand_ext_enabled;
        }
    }
    return read_sysprop(kPropHandExtEn) != "0";
}

std::string get_mesh_apk_path() {
    {
        std::lock_guard<std::mutex> lk(G().mu);
        if (G().test_cfg.active && G().test_cfg.mesh_apk_override_active) {
            return G().test_cfg.mesh_apk_path_override;
        }
    }
    return kDefaultXrshellApkPath;
}

bool is_hand_mesh_available() {
    return is_cached_hand_mesh_available(get_mesh_apk_path());
}

int64_t monotonic_now_ms() {
    {
        std::lock_guard<std::mutex> lk(G().mu);
        if (G().test_cfg.active && G().test_cfg.now_mono_ms_override > 0) {
            return G().test_cfg.now_mono_ms_override;
        }
    }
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

struct MgSnapshot {
    bool engine_active = false;
    struct Hand {
        uint64_t seq = 0;
        int      mg_class = 0;
        int64_t  ts_ms = 0;
    } hand[2];
};

MgSnapshot read_mg_snapshot() {
    std::string raw;
    {
        std::lock_guard<std::mutex> lk(G().mu);
        if (G().test_cfg.active && G().test_cfg.mg_override_active) {
            raw = G().test_cfg.mg_prop_override;
        }
    }
    if (raw.empty()) {
        raw = read_sysprop(kPropMicrogesture);
    }
    MgSnapshot snap{};
    if (raw.empty()) return snap;

    int active = 0;
    unsigned long long lseq = 0, rseq = 0;
    int lcls = 0, rcls = 0;
    long long lts = 0, rts = 0;
    if (std::sscanf(raw.c_str(), "%d,%llu:%d:%lld,%llu:%d:%lld",
                    &active, &lseq, &lcls, &lts, &rseq, &rcls, &rts) == 7) {
        snap.engine_active = (active != 0);
        snap.hand[0] = {static_cast<uint64_t>(lseq), lcls, static_cast<int64_t>(lts)};
        snap.hand[1] = {static_cast<uint64_t>(rseq), rcls, static_cast<int64_t>(rts)};
    }
    return snap;
}

bool starts_with(const std::string& s, const char* prefix);
bool ends_with(const std::string& s, const char* suffix);

// Matches both explicit .../click paths and component parent paths (OpenXR 1.0 §11.4).
bool parse_microgesture_path(const std::string& bpath, int& out_side, int& out_slot) {
    out_side = -1;
    out_slot = -1;
    size_t off = 0;
    if (starts_with(bpath, "/user/hand/left/input/")) {
        out_side = 0;
        off = std::strlen("/user/hand/left/input/");
    } else if (starts_with(bpath, "/user/hand/right/input/")) {
        out_side = 1;
        off = std::strlen("/user/hand/right/input/");
    } else {
        return false;
    }
    const char* rest = bpath.c_str() + off;
    if (std::strcmp(rest, "swipe_left_meta/click") == 0 || std::strcmp(rest, "swipe_left_meta") == 0) {
        out_slot = 0;
    } else if (std::strcmp(rest, "swipe_right_meta/click") == 0 || std::strcmp(rest, "swipe_right_meta") == 0) {
        out_slot = 1;
    } else if (std::strcmp(rest, "swipe_forward_meta/click") == 0 || std::strcmp(rest, "swipe_forward_meta") == 0) {
        out_slot = 2;
    } else if (std::strcmp(rest, "swipe_backward_meta/click") == 0 || std::strcmp(rest, "swipe_backward_meta") == 0) {
        out_slot = 3;
    } else if (std::strcmp(rest, "tap_thumb_meta/click") == 0 || std::strcmp(rest, "tap_thumb_meta") == 0) {
        out_slot = 4;
    } else {
        return false;
    }
    return true;
}

std::string canonical_microgesture_path(int side, int slot) {
    static const char* kSlots[5] = {
        "swipe_left_meta/click",
        "swipe_right_meta/click",
        "swipe_forward_meta/click",
        "swipe_backward_meta/click",
        "tap_thumb_meta/click",
    };
    if ((side != 0 && side != 1) || slot < 0 || slot >= 5) return {};
    return std::string(side == 0 ? "/user/hand/left/input/" : "/user/hand/right/input/") + kSlots[slot];
}

// Verified Meta Quest 2 MGV30MG canonical class -> OpenXR XR_META_hand_tracking_microgestures slot:
//   DPEV30MG/MGV30MG runs in canonical left-hand space (right hand is horizontally mirrored at input):
//   class 1 = SwipeTip (thumb toward index fingertip): Right hand = swipe_left (0), Left hand = swipe_right (1)
//   class 2 = SwipeKnuckle (thumb toward index knuckle): Right hand = swipe_right (1), Left hand = swipe_left (0)
//   class 3 = SwipeForward (2), class 4 = SwipeBackward (3), class 5 = ThumbTap (4).
int map_mg_class_to_slot(int side, int mg_class) {
    if (side != 0 && side != 1) return -1;
    switch (mg_class) {
        case 1: return (side == 1) ? 0 : 1; // SwipeTip
        case 2: return (side == 1) ? 1 : 0; // SwipeKnuckle
        case 3: return 2;                   // SwipeForward
        case 4: return 3;                   // SwipeBackward
        case 5: return 4;                   // ThumbTap
        default: return -1;
    }
}

bool is_quest_menu_gesture_active() {
    std::string val;
    {
        std::lock_guard<std::mutex> lk(G().mu);
        if (G().test_cfg.active && !G().test_cfg.menu_gesture_override.empty()) {
            val = G().test_cfg.menu_gesture_override;
        }
    }
    if (val.empty()) {
        val = read_sysprop(kPropMenuGesture);
    }
    std::string low;
    for (char c : val) {
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') continue;
        low.push_back((c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c);
    }
    return (low == "quest" || low == "1");
}

bool is_zh_locale() {
    std::string loc;
    {
        std::lock_guard<std::mutex> lk(G().mu);
        if (G().test_cfg.active && !G().test_cfg.locale_override.empty()) {
            loc = G().test_cfg.locale_override;
        }
    }
    if (loc.empty()) {
        loc = read_sysprop(kPropSysLocale);
        if (loc.empty()) loc = read_sysprop(kPropProdLocale);
    }
    return loc.size() >= 2 &&
           (loc[0] == 'z' || loc[0] == 'Z') &&
           (loc[1] == 'h' || loc[1] == 'H');
}

int get_configured_dominant_side() {
    std::string dom;
    {
        std::lock_guard<std::mutex> lk(G().mu);
        if (G().test_cfg.active && !G().test_cfg.dominant_hand_override.empty()) {
            dom = G().test_cfg.dominant_hand_override;
        }
    }
    if (dom.empty()) {
        dom = read_sysprop(kPropDominantHand);
    }
    std::string low;
    for (char c : dom) {
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') continue;
        low.push_back((c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c);
    }
    if (low == "left" || low == "0") return 0;
    if (low == "right" || low == "1") return 1;
    return -1;
}

std::string build_mg_localized_name(int side, int slot, XrInputSourceLocalizedNameFlags which) {
    const bool zh = is_zh_locale();
    static const char* kSlotNamesEn[5] = {
        "Swipe Left",
        "Swipe Right",
        "Swipe Forward",
        "Swipe Backward",
        "Thumb Tap",
    };
    static const char* kSlotNamesZh[5] = {
        "\xE5\x90\x91\xE5\xB7\xA6\xE8\xBD\xBB\xE6\xBB\x91", // 向左轻滑
        "\xE5\x90\x91\xE5\x8F\xB3\xE8\xBD\xBB\xE6\xBB\x91", // 向右轻滑
        "\xE5\x90\x91\xE5\x89\x8D\xE8\xBD\xBB\xE6\xBB\x91", // 向前轻滑
        "\xE5\x90\x91\xE5\x90\x8E\xE8\xBD\xBB\xE6\xBB\x91", // 向后轻滑
        "\xE6\x8B\x87\xE6\x8C\x87\xE8\xBD\xBB\xE7\x82\xB9", // 拇指轻点
    };
    const char* const* slot_names = zh ? kSlotNamesZh : kSlotNamesEn;
    const char* hand_name = zh
        ? (side == 0 ? "\xE5\xB7\xA6\xE6\x89\x8B" : "\xE5\x8F\xB3\xE6\x89\x8B") // 左手 / 右手
        : (side == 0 ? "Left Hand" : "Right Hand");
    const char* prof_name = zh
        ? "\xE6\x89\x8B\xE9\x83\xA8\xE4\xBA\xA4\xE4\xBA\x92" // 手部交互
        : "Hand Interaction";

    std::string out;
    auto append = [&](const char* part) {
        if (!out.empty()) out.push_back(' ');
        out += part;
    };
    if (which & XR_INPUT_SOURCE_LOCALIZED_NAME_USER_PATH_BIT) {
        append(hand_name);
    }
    if (which & XR_INPUT_SOURCE_LOCALIZED_NAME_INTERACTION_PROFILE_BIT) {
        append(prof_name);
    }
    if (which & XR_INPUT_SOURCE_LOCALIZED_NAME_COMPONENT_BIT) {
        if (slot >= 0 && slot < 5) {
            append(slot_names[slot]);
        }
    }
    if (out.empty()) {
        append(hand_name);
        if (slot >= 0 && slot < 5) append(slot_names[slot]);
    }
    return out;
}

struct SuppressConfig {
    bool  enabled = true;
    float on_m = 0.13f;
    float off_m = 0.16f;
};

SuppressConfig get_suppress_config() {
    SuppressConfig cfg;
    {
        std::lock_guard<std::mutex> lk(G().mu);
        if (G().test_cfg.active) {
            cfg.enabled = G().test_cfg.suppress_held;
            cfg.on_m    = G().test_cfg.suppress_on_m;
            cfg.off_m   = G().test_cfg.suppress_off_m;
            return cfg;
        }
    }
    const std::string en = read_sysprop(kPropSuppressHeld);
    if (en == "0") {
        cfg.enabled = false;
        return cfg;
    }
    const std::string cm_str = read_sysprop(kPropSuppressCm);
    if (!cm_str.empty()) {
        const float cm = std::strtof(cm_str.c_str(), nullptr);
        if (std::isfinite(cm) && cm >= 3.0f && cm <= 35.0f) {
            cfg.on_m  = cm * 0.01f;
            cfg.off_m = (cm + 3.0f) * 0.01f;
        }
    }
    return cfg;
}

bool is_controller_primary_input(XrInstance inst, PFN_xrGetActiveInputDeviceTypePico pfn_get_active) {
    {
        std::lock_guard<std::mutex> lk(G().mu);
        if (G().test_cfg.active && G().test_cfg.active_input_prop >= 0) {
            return G().test_cfg.active_input_prop == 0;
        }
    }
    if (pfn_get_active != nullptr && inst != XR_NULL_HANDLE) {
        int32_t active_type = 0;
        if (pfn_get_active(inst, &active_type) == XR_SUCCESS && (active_type == 1 || active_type == 2)) {
            return active_type == 1;
        }
    }
    const std::string prop = read_sysprop(kPropActiveInputDev);
    return prop == "0";
}

bool path_to_string(XrInstance inst, PFN_xrPathToString pfn, XrPath path, std::string& out) {
    out.clear();
    if (!pfn || inst == XR_NULL_HANDLE || path == XR_NULL_PATH) return false;
    uint32_t count = 0;
    if (pfn(inst, path, 0, &count, nullptr) != XR_SUCCESS || count == 0 || count > 512) {
        return false;
    }
    std::string buf(count, '\0');
    uint32_t written = 0;
    if (pfn(inst, path, count, &written, buf.data()) != XR_SUCCESS) {
        return false;
    }
    if (!buf.empty() && buf.back() == '\0') {
        buf.pop_back();
    }
    out = std::move(buf);
    return true;
}

template <typename Fn>
Fn resolve_fn(PFN_xrGetInstanceProcAddr gipa, XrInstance inst, const char* name) {
    PFN_xrVoidFunction fn = nullptr;
    if (!gipa || gipa(inst, name, &fn) != XR_SUCCESS) {
        return nullptr;
    }
    return reinterpret_cast<Fn>(fn);
}

struct RuntimeExtCaps {
    bool has_ext_hand_tracking = false;
    bool has_ext_hand_interaction = false;
    bool has_native_meta_mm = false;
    bool has_native_fb_aim = false;
    bool has_native_fb_mesh = false;
    bool has_native_data_source = false;
    bool has_native_microgestures = false;
};

RuntimeExtCaps query_runtime_ext_caps(PFN_xrGetInstanceProcAddr gipa) {
    RuntimeExtCaps caps{};
    auto real_enum = resolve_fn<PFN_xrEnumerateInstanceExtensionProperties>(
        gipa, XR_NULL_HANDLE, "xrEnumerateInstanceExtensionProperties");
    if (!real_enum) return caps;
    uint32_t count = 0;
    if (!XR_SUCCEEDED(real_enum(nullptr, 0, &count, nullptr)) || count == 0) {
        return caps;
    }
    std::vector<XrExtensionProperties> props(count);
    for (auto& ep : props) {
        std::memset(&ep, 0, sizeof(ep));
        ep.type = XR_TYPE_EXTENSION_PROPERTIES;
    }
    uint32_t written = 0;
    if (!XR_SUCCEEDED(real_enum(nullptr, count, &written, props.data()))) {
        return caps;
    }
    props.resize(std::min<size_t>(written, props.size()));
    for (const auto& ep : props) {
        if (std::strcmp(ep.extensionName, XR_EXT_HAND_TRACKING_EXTENSION_NAME) == 0) {
            caps.has_ext_hand_tracking = true;
        } else if (std::strcmp(ep.extensionName, XR_EXT_HAND_INTERACTION_EXTENSION_NAME) == 0) {
            caps.has_ext_hand_interaction = true;
        } else if (std::strcmp(ep.extensionName, XR_META_SIMULTANEOUS_HANDS_AND_CONTROLLERS_EXTENSION_NAME) == 0) {
            caps.has_native_meta_mm = true;
        } else if (std::strcmp(ep.extensionName, XR_FB_HAND_TRACKING_AIM_EXTENSION_NAME) == 0) {
            caps.has_native_fb_aim = true;
        } else if (std::strcmp(ep.extensionName, XR_FB_HAND_TRACKING_MESH_EXTENSION_NAME) == 0) {
            caps.has_native_fb_mesh = true;
        } else if (std::strcmp(ep.extensionName, XR_EXT_HAND_TRACKING_DATA_SOURCE_EXTENSION_NAME) == 0) {
            caps.has_native_data_source = true;
        } else if (std::strcmp(ep.extensionName, XR_META_HAND_TRACKING_MICROGESTURES_EXTENSION_NAME) == 0) {
            caps.has_native_microgestures = true;
        }
    }
    return caps;
}

bool ends_with(const std::string& s, const char* suffix) {
    const size_t slen = std::strlen(suffix);
    return s.size() >= slen && s.compare(s.size() - slen, slen, suffix) == 0;
}

bool starts_with(const std::string& s, const char* prefix) {
    const size_t plen = std::strlen(prefix);
    return s.size() >= plen && s.compare(0, plen, prefix) == 0;
}

bool vec3_finite(const XrVector3f& v) {
    return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
}

bool vec3_nonzero(const XrVector3f& v) {
    return v.x != 0.0f || v.y != 0.0f || v.z != 0.0f;
}

bool quat_finite(const XrQuaternionf& q) {
    return std::isfinite(q.x) && std::isfinite(q.y) && std::isfinite(q.z) && std::isfinite(q.w);
}

float vec3_dist(const XrVector3f& a, const XrVector3f& b) {
    const float dx = a.x - b.x;
    const float dy = a.y - b.y;
    const float dz = a.z - b.z;
    return std::sqrt(dx * dx + dy * dy + dz * dz);
}

// Recover action space origin in baseSpace when the app supplied a non-identity poseInActionSpace.
// Returns false if a non-zero translation offset cannot be rotated due to missing/invalid orientation.
bool recover_action_origin(const XrPosef& located_pose,
                           XrFlags64 location_flags,
                           const XrPosef& pose_in_action,
                           XrVector3f& out_origin) {
    const XrVector3f& off = pose_in_action.position;
    if (!vec3_finite(off)) {
        return false;
    }
    if (!vec3_nonzero(off)) {
        out_origin = located_pose.position;
        return true;
    }
    if ((location_flags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT) == 0) {
        return false;
    }
    XrQuaternionf ql = located_pose.orientation;
    XrQuaternionf qo = pose_in_action.orientation;
    if (!quat_finite(ql) || !quat_finite(qo)) {
        return false;
    }
    const float ln = std::sqrt(ql.x * ql.x + ql.y * ql.y + ql.z * ql.z + ql.w * ql.w);
    const float on = std::sqrt(qo.x * qo.x + qo.y * qo.y + qo.z * qo.z + qo.w * qo.w);
    if (ln < 1e-6f || on < 1e-6f) {
        return false;
    }
    ql.x /= ln; ql.y /= ln; ql.z /= ln; ql.w /= ln;
    qo.x /= on; qo.y /= on; qo.z /= on; qo.w /= on;

    // qa = ql * conj(qo)
    const float qox = -qo.x, qoy = -qo.y, qoz = -qo.z, qow = qo.w;
    const float ax = ql.w * qox + ql.x * qow + ql.y * qoz - ql.z * qoy;
    const float ay = ql.w * qoy - ql.x * qoz + ql.y * qow + ql.z * qox;
    const float az = ql.w * qoz + ql.x * qoy - ql.y * qox + ql.z * qow;
    const float aw = ql.w * qow - ql.x * qox - ql.y * qoy - ql.z * qoz;

    const float tx = 2.0f * (ay * off.z - az * off.y);
    const float ty = 2.0f * (az * off.x - ax * off.z);
    const float tz = 2.0f * (ax * off.y - ay * off.x);
    const float rx = off.x + aw * tx + (ay * tz - az * ty);
    const float ry = off.y + aw * ty + (az * tx - ax * tz);
    const float rz = off.z + aw * tz + (ax * ty - ay * tx);

    out_origin = {
        located_pose.position.x - rx,
        located_pose.position.y - ry,
        located_pose.position.z - rz
    };
    return vec3_finite(out_origin);
}

void rebuild_ctrl_actions_locked(InstanceState& inst) {
    inst.ctrl_actions.clear();
    for (const auto& pkv : inst.profile_ctrl_actions) {
        for (const auto& akv : pkv.second) {
            auto& dst = inst.ctrl_actions[akv.first];
            if (dst.priority == 0) {
                dst = akv.second;
            } else {
                if (dst.side != akv.second.side) {
                    dst.side = 2;
                }
                dst.priority = std::max(dst.priority, akv.second.priority);
            }
        }
    }
}

void rebuild_non_mg_actions_locked(InstanceState& inst) {
    inst.non_mg_actions.clear();
    for (const auto& pkv : inst.profile_non_mg_actions) {
        for (XrAction a : pkv.second) {
            inst.non_mg_actions.insert(a);
        }
    }
}

void purge_action_mg_state_locked(XrInstance owner, XrAction action) {
    auto iit = G().instances.find(owner);
    if (iit != G().instances.end()) {
        auto& mgb = iit->second.mg_bindings;
        mgb.erase(std::remove_if(mgb.begin(), mgb.end(),
                                 [action](const MgBinding& b) { return b.action == action; }),
                  mgb.end());
        for (auto& pkv : iit->second.profile_non_mg_actions) {
            pkv.second.erase(action);
        }
        rebuild_non_mg_actions_locked(iit->second);
    }
    for (auto& skv : G().sessions) {
        if (skv.second.instance == owner) {
            skv.second.mg_action_states.erase(action);
            skv.second.combined_edges.erase(action);
        }
    }
}

void resolve_hand_profile_active_unlocked(
    XrSession session,
    XrInstance inst,
    PFN_xrGetCurrentInteractionProfile pfn_cur_prof,
    PFN_xrStringToPath pfn_s2p,
    PFN_xrPathToString pfn_p2s,
    bool had_native_hand_bindings,
    bool simultaneous_resumed,
    bool out_active[2]) {
    out_active[0] = true;
    out_active[1] = true;
    if (simultaneous_resumed) {
        // Under XR_META_simultaneous_hands_and_controllers on PICO OS, picking up one controller
        // causes libpxrruntime.so to report the controller profile globally on both user hand paths
        // even while the opposite hand remains bare and optically tracked. Held-controller suppression
        // (held_suppressed[h]) separately gates the hand that is actually holding a controller.
        return;
    }
    if (!pfn_cur_prof || !pfn_s2p || !pfn_p2s) {
        return;
    }
    static const char* kUserHands[2] = {"/user/hand/left", "/user/hand/right"};
    for (int h = 0; h < 2; ++h) {
        XrPath upath = XR_NULL_PATH;
        if (pfn_s2p(inst, kUserHands[h], &upath) != XR_SUCCESS || upath == XR_NULL_PATH) {
            continue;
        }
        XrInteractionProfileState ips{XR_TYPE_INTERACTION_PROFILE_STATE, nullptr, XR_NULL_PATH};
        const XrResult r = pfn_cur_prof(session, upath, &ips);
        if (!XR_SUCCEEDED(r)) {
            continue;
        }
        if (ips.interactionProfile == XR_NULL_PATH) {
            // If native hand bindings were suggested on hand_interaction_ext and runtime still
            // reports XR_NULL_PATH, the hand profile is inactive; if ONLY stripped MG bindings
            // were suggested (nothing forwarded to runtime), allow hand profile to be active.
            out_active[h] = !had_native_hand_bindings;
        } else {
            std::string prof;
            out_active[h] = path_to_string(inst, pfn_p2s, ips.interactionProfile, prof) &&
                            (prof == kHandInteractionProfile);
        }
    }
}

void classify_space_locked(const InstanceState& inst, SpaceState& sp) {
    sp.side = -1;
    sp.priority = 0;
    if (!sp.is_action_space || !inst.multimodal_enabled || inst.native_meta_passthrough) {
        return;
    }
    auto ait = inst.ctrl_actions.find(sp.action);
    if (ait == inst.ctrl_actions.end() || ait->second.priority <= 0) {
        return;
    }
    int resolved = (sp.subaction_side == 0 || sp.subaction_side == 1) ? sp.subaction_side : ait->second.side;
    if (resolved == 0 || resolved == 1) {
        sp.side = resolved;
        sp.priority = ait->second.priority;
    }
}

// Recompute controller space classifications for every live session of `instance` whenever
// interaction profile bindings change or actions/actionSets are destroyed.
void reclassify_instance_spaces_locked(XrInstance instance) {
    auto iit = G().instances.find(instance);
    if (iit == G().instances.end()) return;
    for (auto& skv : G().sessions) {
        if (skv.second.instance == instance) {
            skv.second.ctrl_spaces[0].clear();
            skv.second.ctrl_spaces[1].clear();
        }
    }
    for (auto& spkv : G().spaces) {
        SpaceState& sp = spkv.second;
        if (sp.instance != instance || sp.retiring) continue;
        classify_space_locked(iit->second, sp);
        if (sp.side == 0 || sp.side == 1) {
            auto sit = G().sessions.find(sp.session);
            if (sit != G().sessions.end() && !sit->second.retiring) {
                sit->second.ctrl_spaces[sp.side].push_back(sp.handle);
            }
        }
    }
}

void remove_session_spaces_locked(XrSession session) {
    for (auto it = G().spaces.begin(); it != G().spaces.end(); ) {
        if (it->second.session == session) {
            it = G().spaces.erase(it);
        } else {
            ++it;
        }
    }
}

void remove_instance_actions_locked(XrInstance instance) {
    for (auto it = G().actions.begin(); it != G().actions.end(); ) {
        if (it->second.instance == instance) {
            it = G().actions.erase(it);
        } else {
            ++it;
        }
    }
    for (auto it = G().action_sets.begin(); it != G().action_sets.end(); ) {
        if (it->second.instance == instance) {
            it = G().action_sets.erase(it);
        } else {
            ++it;
        }
    }
}

// ============================================================================
// Wrapped OpenXR API functions
// ============================================================================

XRAPI_ATTR XrResult XRAPI_CALL mm_xrEnumerateInstanceExtensionProperties(
    const char*            layerName,
    uint32_t               propertyCapacityInput,
    uint32_t*              propertyCountOutput,
    XrExtensionProperties* properties) {
    if (!propertyCountOutput) {
        return XR_ERROR_VALIDATION_FAILURE;
    }

    PFN_xrGetInstanceProcAddr gipa = nullptr;
    {
        std::lock_guard<std::mutex> lk(G().mu);
        gipa = G().real_gipa;
    }
    auto real_enum = resolve_fn<PFN_xrEnumerateInstanceExtensionProperties>(
        gipa, XR_NULL_HANDLE, "xrEnumerateInstanceExtensionProperties");
    if (!real_enum) {
        return XR_ERROR_RUNTIME_FAILURE;
    }

    if (layerName != nullptr) {
        return real_enum(layerName, propertyCapacityInput, propertyCountOutput, properties);
    }

    uint32_t base_count = 0;
    XrResult r = real_enum(nullptr, 0, &base_count, nullptr);
    if (!XR_SUCCEEDED(r)) {
        return r;
    }

    std::vector<XrExtensionProperties> base_props(base_count);
    for (auto& ep : base_props) {
        std::memset(&ep, 0, sizeof(ep));
        ep.type = XR_TYPE_EXTENSION_PROPERTIES;
    }
    uint32_t actual_base = 0;
    if (base_count > 0) {
        r = real_enum(nullptr, base_count, &actual_base, base_props.data());
        if (!XR_SUCCEEDED(r)) {
            return r;
        }
        base_props.resize(std::min<size_t>(actual_base, base_props.size()));
    }

    bool has_ext_ht = false;
    bool has_ext_hi = false;
    bool has_native_mm = false;
    bool has_native_aim = false;
    bool has_native_mesh = false;
    bool has_native_ds = false;
    bool has_native_mg = false;
    for (const auto& ep : base_props) {
        if (std::strcmp(ep.extensionName, XR_EXT_HAND_TRACKING_EXTENSION_NAME) == 0) {
            has_ext_ht = true;
        } else if (std::strcmp(ep.extensionName, XR_EXT_HAND_INTERACTION_EXTENSION_NAME) == 0) {
            has_ext_hi = true;
        } else if (std::strcmp(ep.extensionName, XR_META_SIMULTANEOUS_HANDS_AND_CONTROLLERS_EXTENSION_NAME) == 0) {
            has_native_mm = true;
        } else if (std::strcmp(ep.extensionName, XR_FB_HAND_TRACKING_AIM_EXTENSION_NAME) == 0) {
            has_native_aim = true;
        } else if (std::strcmp(ep.extensionName, XR_FB_HAND_TRACKING_MESH_EXTENSION_NAME) == 0) {
            has_native_mesh = true;
        } else if (std::strcmp(ep.extensionName, XR_EXT_HAND_TRACKING_DATA_SOURCE_EXTENSION_NAME) == 0) {
            has_native_ds = true;
        } else if (std::strcmp(ep.extensionName, XR_META_HAND_TRACKING_MICROGESTURES_EXTENSION_NAME) == 0) {
            has_native_mg = true;
        }
    }

    struct SynthExt {
        const char* name;
        uint32_t    version;
    };
    std::vector<SynthExt> extras;
    if (is_multimodal_ext_enabled() && !has_native_mm) {
        extras.push_back({XR_META_SIMULTANEOUS_HANDS_AND_CONTROLLERS_EXTENSION_NAME,
                          XR_META_simultaneous_hands_and_controllers_SPEC_VERSION});
    }
    if (is_hand_ext_enabled()) {
        if (has_ext_ht && !has_native_aim) {
            extras.push_back({XR_FB_HAND_TRACKING_AIM_EXTENSION_NAME, XR_FB_hand_tracking_aim_SPEC_VERSION});
        }
        if (has_ext_ht && !has_native_mesh && is_hand_mesh_available()) {
            extras.push_back({XR_FB_HAND_TRACKING_MESH_EXTENSION_NAME, XR_FB_hand_tracking_mesh_SPEC_VERSION});
        }
        if (has_ext_ht && !has_native_ds) {
            extras.push_back({XR_EXT_HAND_TRACKING_DATA_SOURCE_EXTENSION_NAME,
                              XR_EXT_hand_tracking_data_source_SPEC_VERSION});
        }
        if (has_ext_hi && !has_native_mg) {
            extras.push_back({XR_META_HAND_TRACKING_MICROGESTURES_EXTENSION_NAME,
                              XR_META_hand_tracking_microgestures_SPEC_VERSION});
        }
    }

    const uint32_t total_count = static_cast<uint32_t>(base_props.size() + extras.size());
    *propertyCountOutput = total_count;

    if (propertyCapacityInput == 0) {
        return XR_SUCCESS;
    }
    if (propertyCapacityInput < total_count) {
        return XR_ERROR_SIZE_INSUFFICIENT;
    }
    if (!properties) {
        return XR_ERROR_VALIDATION_FAILURE;
    }

    for (size_t i = 0; i < base_props.size(); ++i) {
        void* orig_next = properties[i].next;
        properties[i] = base_props[i];
        properties[i].next = orig_next;
    }
    for (size_t j = 0; j < extras.size(); ++j) {
        XrExtensionProperties& dst = properties[base_props.size() + j];
        void* orig_next = dst.next;
        std::memset(&dst, 0, sizeof(dst));
        dst.type = XR_TYPE_EXTENSION_PROPERTIES;
        dst.next = orig_next;
        std::strncpy(dst.extensionName, extras[j].name, XR_MAX_EXTENSION_NAME_SIZE - 1);
        dst.extensionName[XR_MAX_EXTENSION_NAME_SIZE - 1] = '\0';
        dst.extensionVersion = extras[j].version;
    }
    return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL mm_xrCreateInstance(
    const XrInstanceCreateInfo* createInfo,
    XrInstance*                 instance) {
    if (!createInfo || !instance) {
        return XR_ERROR_VALIDATION_FAILURE;
    }

    PFN_xrGetInstanceProcAddr gipa = nullptr;
    {
        std::lock_guard<std::mutex> lk(G().mu);
        gipa = G().real_gipa;
    }
    auto real_create = resolve_fn<PFN_xrCreateInstance>(gipa, XR_NULL_HANDLE, "xrCreateInstance");
    if (!real_create) {
        return XR_ERROR_RUNTIME_FAILURE;
    }

    const RuntimeExtCaps caps = query_runtime_ext_caps(gipa);
    const bool mm_cfg_en = is_multimodal_ext_enabled();
    const bool he_cfg_en = is_hand_ext_enabled();

    bool wants_multimodal = false;
    bool wants_fb_aim = false;
    bool wants_fb_mesh = false;
    bool wants_data_source = false;
    bool wants_microgestures = false;
    bool req_ext_ht = false;
    bool req_ext_hi = false;
    bool has_pico_ctrl_ext = false;

    if (createInfo->enabledExtensionCount > 0 && createInfo->enabledExtensionNames != nullptr) {
        for (uint32_t i = 0; i < createInfo->enabledExtensionCount; ++i) {
            const char* ext = createInfo->enabledExtensionNames[i];
            if (!ext) continue;
            if (std::strcmp(ext, XR_EXT_HAND_TRACKING_EXTENSION_NAME) == 0) {
                req_ext_ht = true;
            } else if (std::strcmp(ext, XR_EXT_HAND_INTERACTION_EXTENSION_NAME) == 0) {
                req_ext_hi = true;
            } else if (std::strcmp(ext, XR_META_SIMULTANEOUS_HANDS_AND_CONTROLLERS_EXTENSION_NAME) == 0) {
                wants_multimodal = true;
            } else if (std::strcmp(ext, XR_FB_HAND_TRACKING_AIM_EXTENSION_NAME) == 0) {
                wants_fb_aim = true;
            } else if (std::strcmp(ext, XR_FB_HAND_TRACKING_MESH_EXTENSION_NAME) == 0) {
                wants_fb_mesh = true;
            } else if (std::strcmp(ext, XR_EXT_HAND_TRACKING_DATA_SOURCE_EXTENSION_NAME) == 0) {
                wants_data_source = true;
            } else if (std::strcmp(ext, XR_META_HAND_TRACKING_MICROGESTURES_EXTENSION_NAME) == 0) {
                wants_microgestures = true;
            } else if (std::strcmp(ext, XR_PICO_ANDROID_CONTROLLER_FUNCTION_EXT_ENABLE_NAME) == 0) {
                has_pico_ctrl_ext = true;
            }
        }
    }

    const bool native_meta = wants_multimodal && caps.has_native_meta_mm;
    const bool native_fb_aim = wants_fb_aim && caps.has_native_fb_aim;
    const bool native_fb_mesh = wants_fb_mesh && caps.has_native_fb_mesh;
    const bool native_data_source = wants_data_source && caps.has_native_data_source;
    const bool native_microgestures = wants_microgestures && caps.has_native_microgestures;

    const bool synth_mm = wants_multimodal && !native_meta;
    const bool synth_fb_aim = wants_fb_aim && !native_fb_aim;
    const bool synth_fb_mesh = wants_fb_mesh && !native_fb_mesh;
    const bool synth_data_source = wants_data_source && !native_data_source;
    const bool synth_microgestures = wants_microgestures && !native_microgestures;

    if (synth_mm && !mm_cfg_en) {
        return XR_ERROR_EXTENSION_NOT_PRESENT;
    }
    if (synth_fb_aim) {
        if (!he_cfg_en || !caps.has_ext_hand_tracking) return XR_ERROR_EXTENSION_NOT_PRESENT;
        if (!req_ext_ht) return XR_ERROR_EXTENSION_DEPENDENCY_NOT_ENABLED;
    }
    if (synth_fb_mesh) {
        if (!he_cfg_en || !caps.has_ext_hand_tracking || !is_hand_mesh_available()) {
            return XR_ERROR_EXTENSION_NOT_PRESENT;
        }
        if (!req_ext_ht) return XR_ERROR_EXTENSION_DEPENDENCY_NOT_ENABLED;
    }
    if (synth_data_source) {
        if (!he_cfg_en || !caps.has_ext_hand_tracking) return XR_ERROR_EXTENSION_NOT_PRESENT;
        if (!req_ext_ht) return XR_ERROR_EXTENSION_DEPENDENCY_NOT_ENABLED;
    }
    if (synth_microgestures) {
        if (!he_cfg_en || !caps.has_ext_hand_interaction) return XR_ERROR_EXTENSION_NOT_PRESENT;
        if (!req_ext_hi) return XR_ERROR_EXTENSION_DEPENDENCY_NOT_ENABLED;
    }

    const bool need_filter = synth_mm || synth_fb_aim || synth_fb_mesh || synth_data_source || synth_microgestures;
    XrResult res = XR_ERROR_RUNTIME_FAILURE;
    if (need_filter) {
        std::vector<const char*> filtered_exts;
        if (createInfo->enabledExtensionCount > 0 && createInfo->enabledExtensionNames != nullptr) {
            filtered_exts.reserve(createInfo->enabledExtensionCount + 1);
            for (uint32_t i = 0; i < createInfo->enabledExtensionCount; ++i) {
                const char* ext = createInfo->enabledExtensionNames[i];
                if (!ext) continue;
                if (synth_mm && std::strcmp(ext, XR_META_SIMULTANEOUS_HANDS_AND_CONTROLLERS_EXTENSION_NAME) == 0) {
                    continue;
                }
                if (synth_fb_aim && std::strcmp(ext, XR_FB_HAND_TRACKING_AIM_EXTENSION_NAME) == 0) {
                    continue;
                }
                if (synth_fb_mesh && std::strcmp(ext, XR_FB_HAND_TRACKING_MESH_EXTENSION_NAME) == 0) {
                    continue;
                }
                if (synth_data_source && std::strcmp(ext, XR_EXT_HAND_TRACKING_DATA_SOURCE_EXTENSION_NAME) == 0) {
                    continue;
                }
                if (synth_microgestures && std::strcmp(ext, XR_META_HAND_TRACKING_MICROGESTURES_EXTENSION_NAME) == 0) {
                    continue;
                }
                filtered_exts.push_back(ext);
            }
        }
        bool added_pico_ctrl = false;
        if (synth_mm) {
            auto pfn_mark = resolve_fn<PFN_xrMarkApiClass>(gipa, XR_NULL_HANDLE, "xrMarkApiClass");
            if (pfn_mark) {
                pfn_mark(kPicoApiClassOnlyBit);
            }
            if (!has_pico_ctrl_ext) {
                filtered_exts.push_back(XR_PICO_ANDROID_CONTROLLER_FUNCTION_EXT_ENABLE_NAME);
                added_pico_ctrl = true;
            }
        }
        XrInstanceCreateInfo mod_ci = *createInfo;
        mod_ci.enabledExtensionCount = static_cast<uint32_t>(filtered_exts.size());
        mod_ci.enabledExtensionNames = filtered_exts.empty() ? nullptr : filtered_exts.data();
        res = real_create(&mod_ci, instance);
        if (res == XR_ERROR_EXTENSION_NOT_PRESENT && added_pico_ctrl) {
            filtered_exts.pop_back();
            mod_ci.enabledExtensionCount = static_cast<uint32_t>(filtered_exts.size());
            mod_ci.enabledExtensionNames = filtered_exts.empty() ? nullptr : filtered_exts.data();
            res = real_create(&mod_ci, instance);
        }
    } else {
        res = real_create(createInfo, instance);
    }

    if (!XR_SUCCEEDED(res) || *instance == XR_NULL_HANDLE) {
        return res;
    }

    InstanceState st;
    st.handle                          = *instance;
    st.multimodal_enabled              = wants_multimodal;
    st.native_meta_passthrough         = native_meta;
    st.app_requested_pico_ctrl_ext     = has_pico_ctrl_ext;
    st.fb_aim_enabled                  = wants_fb_aim;
    st.native_fb_aim_passthrough       = native_fb_aim;
    st.fb_mesh_enabled                 = wants_fb_mesh;
    st.native_fb_mesh_passthrough      = native_fb_mesh;
    st.data_source_enabled             = wants_data_source;
    st.native_data_source_passthrough  = native_data_source;
    st.microgestures_enabled           = wants_microgestures;
    st.native_microgestures_passthrough = native_microgestures;
    st.pfn_destroy_instance            = resolve_fn<PFN_xrDestroyInstance>(gipa, *instance, "xrDestroyInstance");
    st.pfn_get_system_properties       = resolve_fn<PFN_xrGetSystemProperties>(gipa, *instance, "xrGetSystemProperties");
    st.pfn_create_session              = resolve_fn<PFN_xrCreateSession>(gipa, *instance, "xrCreateSession");
    st.pfn_destroy_session             = resolve_fn<PFN_xrDestroySession>(gipa, *instance, "xrDestroySession");
    st.pfn_poll_event                  = resolve_fn<PFN_xrPollEvent>(gipa, *instance, "xrPollEvent");
    st.pfn_string_to_path              = resolve_fn<PFN_xrStringToPath>(gipa, *instance, "xrStringToPath");
    st.pfn_path_to_string              = resolve_fn<PFN_xrPathToString>(gipa, *instance, "xrPathToString");
    st.pfn_suggest_bindings            = resolve_fn<PFN_xrSuggestInteractionProfileBindings>(gipa, *instance, "xrSuggestInteractionProfileBindings");
    st.pfn_create_action_set           = resolve_fn<PFN_xrCreateActionSet>(gipa, *instance, "xrCreateActionSet");
    st.pfn_destroy_action_set          = resolve_fn<PFN_xrDestroyActionSet>(gipa, *instance, "xrDestroyActionSet");
    st.pfn_create_action               = resolve_fn<PFN_xrCreateAction>(gipa, *instance, "xrCreateAction");
    st.pfn_destroy_action              = resolve_fn<PFN_xrDestroyAction>(gipa, *instance, "xrDestroyAction");
    st.pfn_attach_action_sets          = resolve_fn<PFN_xrAttachSessionActionSets>(gipa, *instance, "xrAttachSessionActionSets");
    st.pfn_get_current_interaction_profile = resolve_fn<PFN_xrGetCurrentInteractionProfile>(gipa, *instance, "xrGetCurrentInteractionProfile");
    st.pfn_sync_actions                = resolve_fn<PFN_xrSyncActions>(gipa, *instance, "xrSyncActions");
    st.pfn_get_action_state_boolean    = resolve_fn<PFN_xrGetActionStateBoolean>(gipa, *instance, "xrGetActionStateBoolean");
    st.pfn_get_action_state_float      = resolve_fn<PFN_xrGetActionStateFloat>(gipa, *instance, "xrGetActionStateFloat");
    st.pfn_enumerate_bound_sources     = resolve_fn<PFN_xrEnumerateBoundSourcesForAction>(gipa, *instance, "xrEnumerateBoundSourcesForAction");
    st.pfn_get_input_source_localized_name = resolve_fn<PFN_xrGetInputSourceLocalizedName>(gipa, *instance, "xrGetInputSourceLocalizedName");
    st.pfn_create_reference_space      = resolve_fn<PFN_xrCreateReferenceSpace>(gipa, *instance, "xrCreateReferenceSpace");
    st.pfn_create_action_space         = resolve_fn<PFN_xrCreateActionSpace>(gipa, *instance, "xrCreateActionSpace");
    st.pfn_destroy_space               = resolve_fn<PFN_xrDestroySpace>(gipa, *instance, "xrDestroySpace");
    st.pfn_locate_space                = resolve_fn<PFN_xrLocateSpace>(gipa, *instance, "xrLocateSpace");
    st.pfn_create_hand_tracker         = resolve_fn<PFN_xrCreateHandTrackerEXT>(gipa, *instance, "xrCreateHandTrackerEXT");
    st.pfn_destroy_hand_tracker        = resolve_fn<PFN_xrDestroyHandTrackerEXT>(gipa, *instance, "xrDestroyHandTrackerEXT");
    st.pfn_locate_hand_joints          = resolve_fn<PFN_xrLocateHandJointsEXT>(gipa, *instance, "xrLocateHandJointsEXT");
    if (native_fb_mesh) {
        st.pfn_native_get_hand_mesh    = resolve_fn<PFN_xrGetHandMeshFB>(gipa, *instance, "xrGetHandMeshFB");
    }

    if (synth_fb_aim || synth_fb_mesh || synth_data_source || synth_microgestures) {
        MM_LOGI("xrCreateInstance: hand extensions ENABLED (instance=0x%llx, fb_aim=%d, fb_mesh=%d, data_source=%d, microgestures=%d)",
                static_cast<unsigned long long>(*instance),
                synth_fb_aim ? 1 : 0,
                synth_fb_mesh ? 1 : 0,
                synth_data_source ? 1 : 0,
                synth_microgestures ? 1 : 0);
    }

    if (wants_multimodal && native_meta) {
        st.pfn_native_resume_mm = resolve_fn<PFN_xrResumeSimultaneousHandsAndControllersTrackingMETA>(
            gipa, *instance, "xrResumeSimultaneousHandsAndControllersTrackingMETA");
        st.pfn_native_pause_mm = resolve_fn<PFN_xrPauseSimultaneousHandsAndControllersTrackingMETA>(
            gipa, *instance, "xrPauseSimultaneousHandsAndControllersTrackingMETA");
        st.multimodal_supported = (st.pfn_native_resume_mm != nullptr && st.pfn_native_pause_mm != nullptr);
        MM_LOGI("xrCreateInstance: native runtime XR_META_simultaneous_hands_and_controllers PASSTHROUGH (instance=0x%llx)",
                static_cast<unsigned long long>(*instance));
    } else if (wants_multimodal) {
        st.pfn_set_app_ht       = resolve_fn<PFN_xrSetAppHandTrackingEnabledPico>(gipa, *instance, "xrSetAppHandTrackingEnabledPico");
        st.pfn_get_active_input = resolve_fn<PFN_xrGetActiveInputDeviceTypePico>(gipa, *instance, "xrGetActiveInputDeviceTypePico");
        st.multimodal_supported = (st.pfn_set_app_ht != nullptr);
        MM_LOGI("xrCreateInstance: XR_META_simultaneous_hands_and_controllers ENABLED (instance=0x%llx, supported=%d, setAppHT=%p, getActive=%p)",
                static_cast<unsigned long long>(*instance),
                st.multimodal_supported ? 1 : 0,
                reinterpret_cast<void*>(st.pfn_set_app_ht),
                reinterpret_cast<void*>(st.pfn_get_active_input));
    }

    {
        std::lock_guard<std::mutex> lk(G().mu);
        st.obj_id = alloc_obj_id_locked();
        G().instances[*instance] = std::move(st);
    }
    return res;
}

XRAPI_ATTR XrResult XRAPI_CALL mm_xrDestroyInstance(XrInstance instance) {
    std::lock_guard<std::mutex> slk(G().ht_switch_mu);

    uint64_t expected_obj_id = 0;
    PFN_xrDestroyInstance pfn_destroy = nullptr;
    PFN_xrSetAppHandTrackingEnabledPico pfn_set_app_ht = nullptr;
    PFN_xrGetActiveInputDeviceTypePico pfn_get_active = nullptr;
    bool native_passthrough = false;
    int inst_resumed_sessions = 0;
    int total_resumed_before = 0;

    {
        std::lock_guard<std::mutex> lk(G().mu);
        auto it = G().instances.find(instance);
        if (it != G().instances.end()) {
            expected_obj_id = it->second.obj_id;
            pfn_destroy = it->second.pfn_destroy_instance;
            pfn_set_app_ht = it->second.pfn_set_app_ht;
            pfn_get_active = it->second.pfn_get_active_input;
            native_passthrough = it->second.native_meta_passthrough;
        }
        total_resumed_before = G().active_simultaneous_count;
        for (const auto& skv : G().sessions) {
            if (skv.second.instance == instance && skv.second.simultaneous_resumed) {
                ++inst_resumed_sessions;
            }
        }
    }

    if (!pfn_destroy) {
        PFN_xrGetInstanceProcAddr gipa = nullptr;
        {
            std::lock_guard<std::mutex> lk(G().mu);
            gipa = G().real_gipa;
        }
        pfn_destroy = resolve_fn<PFN_xrDestroyInstance>(gipa, instance, "xrDestroyInstance");
    }
    if (!pfn_destroy) {
        return XR_ERROR_HANDLE_INVALID;
    }

    const bool will_drop_to_zero =
        (!native_passthrough && inst_resumed_sessions > 0 && inst_resumed_sessions >= total_resumed_before);
    bool disabled_hw = false;
    if (will_drop_to_zero && pfn_set_app_ht && is_controller_primary_input(instance, pfn_get_active)) {
        if (XR_SUCCEEDED(pfn_set_app_ht(instance, XR_FALSE))) {
            disabled_hw = true;
            MM_LOGI("xrDestroyInstance: paused multimodal hand tracking cleanly");
        }
    }

    const XrResult res = pfn_destroy(instance);
    if (!XR_SUCCEEDED(res)) {
        if (disabled_hw && pfn_set_app_ht) {
            pfn_set_app_ht(instance, XR_TRUE);
        }
        return res;
    }

    {
        std::lock_guard<std::mutex> lk(G().mu);
        auto iit = G().instances.find(instance);
        if (iit != G().instances.end() && iit->second.obj_id == expected_obj_id) {
            for (auto sit = G().sessions.begin(); sit != G().sessions.end(); ) {
                if (sit->second.instance == instance) {
                    if (sit->second.simultaneous_resumed && G().active_simultaneous_count > 0) {
                        --G().active_simultaneous_count;
                    }
                    remove_session_spaces_locked(sit->first);
                    sit = G().sessions.erase(sit);
                } else {
                    ++sit;
                }
            }
            for (auto hit = G().hand_trackers.begin(); hit != G().hand_trackers.end(); ) {
                if (hit->second.instance == instance) {
                    hit = G().hand_trackers.erase(hit);
                } else {
                    ++hit;
                }
            }
            for (auto sp = G().spaces.begin(); sp != G().spaces.end(); ) {
                if (sp->second.instance == instance) {
                    sp = G().spaces.erase(sp);
                } else {
                    ++sp;
                }
            }
            remove_instance_actions_locked(instance);
            G().instances.erase(iit);
        }
    }
    return res;
}

XRAPI_ATTR XrResult XRAPI_CALL mm_xrGetSystemProperties(
    XrInstance          instance,
    XrSystemId          systemId,
    XrSystemProperties* properties) {
    if (!properties) {
        return XR_ERROR_VALIDATION_FAILURE;
    }

    PFN_xrGetSystemProperties pfn_gsp = nullptr;
    bool mm_supported = false;
    bool native_passthrough = false;
    {
        std::lock_guard<std::mutex> lk(G().mu);
        auto it = G().instances.find(instance);
        if (it != G().instances.end()) {
            pfn_gsp = it->second.pfn_get_system_properties;
            mm_supported = it->second.multimodal_supported;
            native_passthrough = it->second.native_meta_passthrough;
        }
    }
    if (!pfn_gsp) {
        PFN_xrGetInstanceProcAddr gipa = nullptr;
        {
            std::lock_guard<std::mutex> lk(G().mu);
            gipa = G().real_gipa;
        }
        pfn_gsp = resolve_fn<PFN_xrGetSystemProperties>(gipa, instance, "xrGetSystemProperties");
    }
    if (!pfn_gsp) {
        return XR_ERROR_HANDLE_INVALID;
    }

    if (native_passthrough) {
        return pfn_gsp(instance, systemId, properties);
    }

    struct SavedNode {
        XrBaseOutStructure* prev;
        XrBaseOutStructure* node;
    };
    std::vector<SavedNode> unlinked;
    XrBaseOutStructure* prev = reinterpret_cast<XrBaseOutStructure*>(properties);
    XrBaseOutStructure* cur = prev->next;
    while (cur != nullptr) {
        if (cur->type == XR_TYPE_SYSTEM_SIMULTANEOUS_HANDS_AND_CONTROLLERS_PROPERTIES_META) {
            unlinked.push_back({prev, cur});
            prev->next = cur->next;
            cur = cur->next;
        } else {
            prev = cur;
            cur = cur->next;
        }
    }

    const XrResult res = pfn_gsp(instance, systemId, properties);

    for (auto it = unlinked.rbegin(); it != unlinked.rend(); ++it) {
        it->node->next = it->prev->next;
        it->prev->next = it->node;
        if (XR_SUCCEEDED(res)) {
            auto* mm_props = reinterpret_cast<XrSystemSimultaneousHandsAndControllersPropertiesMETA*>(it->node);
            mm_props->supportsSimultaneousHandsAndControllers = mm_supported ? XR_TRUE : XR_FALSE;
        }
    }
    return res;
}

XRAPI_ATTR XrResult XRAPI_CALL mm_xrCreateSession(
    XrInstance  instance,
    const void* createInfo,
    XrSession*  session) {
    PFN_xrCreateSession pfn_create = nullptr;
    {
        std::lock_guard<std::mutex> lk(G().mu);
        auto it = G().instances.find(instance);
        if (it != G().instances.end()) {
            pfn_create = it->second.pfn_create_session;
        }
    }
    if (!pfn_create) {
        PFN_xrGetInstanceProcAddr gipa = nullptr;
        {
            std::lock_guard<std::mutex> lk(G().mu);
            gipa = G().real_gipa;
        }
        pfn_create = resolve_fn<PFN_xrCreateSession>(gipa, instance, "xrCreateSession");
    }
    if (!pfn_create) {
        return XR_ERROR_HANDLE_INVALID;
    }

    const XrResult res = pfn_create(instance, createInfo, session);
    if (XR_SUCCEEDED(res) && session && *session != XR_NULL_HANDLE) {
        std::lock_guard<std::mutex> lk(G().mu);
        SessionState ss;
        ss.obj_id = alloc_obj_id_locked();
        ss.handle = *session;
        ss.instance = instance;
        ss.simultaneous_resumed = false; // OpenXR spec: always starts paused
        G().sessions[*session] = std::move(ss);
    }
    return res;
}

XRAPI_ATTR XrResult XRAPI_CALL mm_xrDestroySession(XrSession session) {
    std::lock_guard<std::mutex> slk(G().ht_switch_mu);

    uint64_t expected_obj_id = 0;
    PFN_xrDestroySession pfn_destroy = nullptr;
    PFN_xrSetAppHandTrackingEnabledPico pfn_set_app_ht = nullptr;
    PFN_xrGetActiveInputDeviceTypePico pfn_get_active = nullptr;
    XrInstance inst = XR_NULL_HANDLE;
    bool native_passthrough = false;
    bool was_resumed = false;

    {
        std::unique_lock<std::mutex> lk(G().mu);
        auto sit = G().sessions.find(session);
        if (sit == G().sessions.end()) {
            return XR_ERROR_HANDLE_INVALID;
        }
        expected_obj_id = sit->second.obj_id;
        sit->second.retiring = true;
        ++sit->second.suppress_gen;
        inst = sit->second.instance;
        was_resumed = sit->second.simultaneous_resumed;
        for (auto& sp : G().spaces) {
            if (sp.second.session == session) {
                sp.second.retiring = true;
            }
        }
        G().space_cv.wait(lk, [session] {
            for (const auto& sp : G().spaces) {
                if (sp.second.session == session && sp.second.in_use > 0) return false;
            }
            return true;
        });
        auto iit = G().instances.find(inst);
        if (iit != G().instances.end()) {
            pfn_destroy = iit->second.pfn_destroy_session;
            pfn_set_app_ht = iit->second.pfn_set_app_ht;
            pfn_get_active = iit->second.pfn_get_active_input;
            native_passthrough = iit->second.native_meta_passthrough;
        }
    }

    if (!pfn_destroy) {
        std::lock_guard<std::mutex> lk(G().mu);
        auto sit = G().sessions.find(session);
        if (sit != G().sessions.end() && sit->second.obj_id == expected_obj_id) {
            sit->second.retiring = false;
        }
        return XR_ERROR_HANDLE_INVALID;
    }

    const XrResult res = pfn_destroy(session);
    if (!XR_SUCCEEDED(res)) {
        std::lock_guard<std::mutex> lk(G().mu);
        auto sit = G().sessions.find(session);
        if (sit != G().sessions.end() && sit->second.obj_id == expected_obj_id) {
            sit->second.retiring = false;
            for (auto& sp : G().spaces) {
                if (sp.second.session == session) {
                    sp.second.retiring = false;
                }
            }
        }
        return res;
    }

    bool need_disable_ht = false;
    {
        std::lock_guard<std::mutex> lk(G().mu);
        auto sit = G().sessions.find(session);
        if (sit != G().sessions.end() && sit->second.obj_id == expected_obj_id) {
            if (!native_passthrough && was_resumed && G().active_simultaneous_count > 0) {
                --G().active_simultaneous_count;
                if (G().active_simultaneous_count == 0) {
                    need_disable_ht = true;
                }
            }
            remove_session_spaces_locked(session);
            G().sessions.erase(sit);
            for (auto hit = G().hand_trackers.begin(); hit != G().hand_trackers.end(); ) {
                if (hit->second.session == session) {
                    hit = G().hand_trackers.erase(hit);
                } else {
                    ++hit;
                }
            }
        }
    }

    if (need_disable_ht && pfn_set_app_ht && is_controller_primary_input(inst, pfn_get_active)) {
        pfn_set_app_ht(inst, XR_FALSE);
        MM_LOGI("xrDestroySession: disabled controller-mode multimodal hand tracking");
    }
    return res;
}

XRAPI_ATTR XrResult XRAPI_CALL mm_xrPollEvent(XrInstance instance, XrEventDataBuffer* eventData) {
    PFN_xrPollEvent pfn_poll = nullptr;
    bool native_passthrough = false;
    {
        std::lock_guard<std::mutex> lk(G().mu);
        auto it = G().instances.find(instance);
        if (it != G().instances.end()) {
            pfn_poll = it->second.pfn_poll_event;
            native_passthrough = it->second.native_meta_passthrough;
        }
    }
    if (!pfn_poll) {
        return XR_ERROR_HANDLE_INVALID;
    }

    const XrResult res = pfn_poll(instance, eventData);
    if (!native_passthrough && XR_SUCCEEDED(res) && eventData &&
        eventData->type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED) {
        const auto* ev = reinterpret_cast<const XrEventDataSessionStateChanged*>(eventData);
        if (ev->state == XR_SESSION_STATE_FOCUSED) {
            std::lock_guard<std::mutex> slk(G().ht_switch_mu);
            PFN_xrSetAppHandTrackingEnabledPico pfn_set_app_ht = nullptr;
            bool should_reassert = false;
            {
                std::lock_guard<std::mutex> lk(G().mu);
                auto sit = G().sessions.find(ev->session);
                if (sit != G().sessions.end() && !sit->second.retiring && sit->second.simultaneous_resumed) {
                    auto iit = G().instances.find(sit->second.instance);
                    if (iit != G().instances.end() && !iit->second.native_meta_passthrough &&
                        iit->second.multimodal_supported && iit->second.pfn_set_app_ht) {
                        pfn_set_app_ht = iit->second.pfn_set_app_ht;
                        should_reassert = true;
                    }
                }
            }
            if (should_reassert && pfn_set_app_ht) {
                pfn_set_app_ht(instance, XR_TRUE);
                MM_LOGI("xrPollEvent(FOCUSED): re-asserted multimodal hand tracking for session=0x%llx",
                        static_cast<unsigned long long>(ev->session));
            }
        }
    }
    return res;
}

XRAPI_ATTR XrResult XRAPI_CALL mm_xrCreateActionSet(
    XrInstance                   instance,
    const XrActionSetCreateInfo* createInfo,
    XrActionSet*                 actionSet) {
    PFN_xrCreateActionSet pfn = nullptr;
    {
        std::lock_guard<std::mutex> lk(G().mu);
        auto it = G().instances.find(instance);
        if (it != G().instances.end()) pfn = it->second.pfn_create_action_set;
    }
    if (!pfn) return XR_ERROR_HANDLE_INVALID;
    const XrResult res = pfn(instance, createInfo, actionSet);
    if (XR_SUCCEEDED(res) && actionSet && *actionSet != XR_NULL_HANDLE) {
        std::lock_guard<std::mutex> lk(G().mu);
        const uint32_t prio = createInfo ? createInfo->priority : 0u;
        G().action_sets[*actionSet] = {alloc_obj_id_locked(), instance, prio};
    }
    return res;
}

XRAPI_ATTR XrResult XRAPI_CALL mm_xrDestroyActionSet(XrActionSet actionSet) {
    uint64_t expected_obj_id = 0;
    XrInstance owner = XR_NULL_HANDLE;
    PFN_xrDestroyActionSet pfn = nullptr;
    {
        std::lock_guard<std::mutex> lk(G().mu);
        auto asit = G().action_sets.find(actionSet);
        if (asit != G().action_sets.end()) {
            expected_obj_id = asit->second.obj_id;
            owner = asit->second.instance;
            auto iit = G().instances.find(owner);
            if (iit != G().instances.end()) pfn = iit->second.pfn_destroy_action_set;
        }
    }
    if (!pfn) return XR_ERROR_HANDLE_INVALID;
    const XrResult res = pfn(actionSet);
    if (XR_SUCCEEDED(res)) {
        std::lock_guard<std::mutex> lk(G().mu);
        auto asit = G().action_sets.find(actionSet);
        if (asit != G().action_sets.end() && asit->second.obj_id == expected_obj_id) {
            G().action_sets.erase(asit);
            std::vector<XrAction> removed_actions;
            for (auto ait = G().actions.begin(); ait != G().actions.end(); ) {
                if (ait->second.action_set == actionSet && ait->second.instance == owner) {
                    removed_actions.push_back(ait->first);
                    ait = G().actions.erase(ait);
                } else {
                    ++ait;
                }
            }
            auto iit = G().instances.find(owner);
            if (iit != G().instances.end() && !removed_actions.empty()) {
                for (XrAction a : removed_actions) {
                    for (auto& pkv : iit->second.profile_ctrl_actions) {
                        pkv.second.erase(a);
                    }
                    purge_action_mg_state_locked(owner, a);
                }
                rebuild_ctrl_actions_locked(iit->second);
                reclassify_instance_spaces_locked(owner);
            }
            for (auto& skv : G().sessions) {
                if (skv.second.instance == owner) {
                    skv.second.attached_action_sets.erase(actionSet);
                }
            }
        }
    }
    return res;
}

XRAPI_ATTR XrResult XRAPI_CALL mm_xrCreateAction(
    XrActionSet               actionSet,
    const XrActionCreateInfo* createInfo,
    XrAction*                 action) {
    XrInstance owner = XR_NULL_HANDLE;
    PFN_xrCreateAction pfn = nullptr;
    {
        std::lock_guard<std::mutex> lk(G().mu);
        auto asit = G().action_sets.find(actionSet);
        if (asit != G().action_sets.end()) {
            owner = asit->second.instance;
            auto iit = G().instances.find(owner);
            if (iit != G().instances.end()) pfn = iit->second.pfn_create_action;
        }
    }
    if (!pfn) return XR_ERROR_HANDLE_INVALID;
    const XrResult res = pfn(actionSet, createInfo, action);
    if (XR_SUCCEEDED(res) && action && *action != XR_NULL_HANDLE) {
        std::lock_guard<std::mutex> lk(G().mu);
        const XrActionType atype = createInfo ? createInfo->actionType : 0;
        G().actions[*action] = {alloc_obj_id_locked(), owner, actionSet, atype};
    }
    return res;
}

XRAPI_ATTR XrResult XRAPI_CALL mm_xrDestroyAction(XrAction action) {
    uint64_t expected_obj_id = 0;
    XrInstance owner = XR_NULL_HANDLE;
    PFN_xrDestroyAction pfn_destroy = nullptr;
    {
        std::lock_guard<std::mutex> lk(G().mu);
        auto oit = G().actions.find(action);
        if (oit != G().actions.end()) {
            expected_obj_id = oit->second.obj_id;
            owner = oit->second.instance;
            auto iit = G().instances.find(owner);
            if (iit != G().instances.end()) {
                pfn_destroy = iit->second.pfn_destroy_action;
            }
        }
    }
    if (!pfn_destroy) {
        return XR_ERROR_HANDLE_INVALID;
    }

    const XrResult res = pfn_destroy(action);
    if (XR_SUCCEEDED(res)) {
        std::lock_guard<std::mutex> lk(G().mu);
        auto oit = G().actions.find(action);
        if (oit != G().actions.end() && oit->second.obj_id == expected_obj_id) {
            G().actions.erase(oit);
            auto iit = G().instances.find(owner);
            if (iit != G().instances.end()) {
                for (auto& pkv : iit->second.profile_ctrl_actions) {
                    pkv.second.erase(action);
                }
                purge_action_mg_state_locked(owner, action);
                rebuild_ctrl_actions_locked(iit->second);
                reclassify_instance_spaces_locked(owner);
            }
        }
    }
    return res;
}

XRAPI_ATTR XrResult XRAPI_CALL mm_xrSuggestInteractionProfileBindings(
    XrInstance                                 instance,
    const XrInteractionProfileSuggestedBinding* suggestedBindings) {
    PFN_xrSuggestInteractionProfileBindings pfn_suggest = nullptr;
    PFN_xrStringToPath pfn_s2p = nullptr;
    PFN_xrPathToString pfn_p2s = nullptr;
    bool mm_enabled = false;
    bool native_passthrough = false;
    bool mg_enabled = false;
    bool native_mg_passthrough = false;
    bool had_native_hand_bindings = false;
    {
        std::lock_guard<std::mutex> lk(G().mu);
        auto it = G().instances.find(instance);
        if (it != G().instances.end()) {
            pfn_suggest = it->second.pfn_suggest_bindings;
            pfn_s2p = it->second.pfn_string_to_path;
            pfn_p2s = it->second.pfn_path_to_string;
            mm_enabled = it->second.multimodal_enabled;
            native_passthrough = it->second.native_meta_passthrough;
            mg_enabled = it->second.microgestures_enabled;
            native_mg_passthrough = it->second.native_microgestures_passthrough;
            had_native_hand_bindings = it->second.had_native_hand_profile_bindings;
        }
    }
    if (!pfn_suggest) {
        return XR_ERROR_HANDLE_INVALID;
    }
    if (!suggestedBindings) {
        return pfn_suggest(instance, suggestedBindings);
    }

    std::string profile_str;
    const bool got_profile =
        pfn_p2s && path_to_string(instance, pfn_p2s, suggestedBindings->interactionProfile, profile_str);
    const bool is_hand_profile = got_profile && (profile_str.find("hand_interaction") != std::string::npos);
    const bool is_exact_ext_hand_profile = got_profile && (profile_str == kHandInteractionProfile);

    // Partition XR_META_hand_tracking_microgestures bindings when enabled on /interaction_profiles/ext/hand_interaction_ext
    const bool intercept_mg = mg_enabled && !native_mg_passthrough && is_exact_ext_hand_profile;
    std::vector<MgBinding> new_mg_bindings;
    std::vector<XrActionSuggestedBinding> passthrough_bindings;
    std::unordered_set<XrAction> non_mg_actions_for_profile;

    if (intercept_mg && suggestedBindings->countSuggestedBindings > 0 && suggestedBindings->suggestedBindings) {
        passthrough_bindings.reserve(suggestedBindings->countSuggestedBindings);
        for (uint32_t i = 0; i < suggestedBindings->countSuggestedBindings; ++i) {
            const auto& b = suggestedBindings->suggestedBindings[i];
            std::string bpath;
            int side = -1;
            int slot = -1;
            if (pfn_p2s && path_to_string(instance, pfn_p2s, b.binding, bpath) &&
                parse_microgesture_path(bpath, side, slot)) {
                // OpenXR §11.4 allows BOTH boolean AND float actions to bind to boolean /click sources.
                XrActionType atype = 0;
                XrActionSet aset = XR_NULL_HANDLE;
                bool already_attached = false;
                {
                    std::lock_guard<std::mutex> lk(G().mu);
                    auto ait = G().actions.find(b.action);
                    if (ait != G().actions.end()) {
                        atype = ait->second.action_type;
                        aset = ait->second.action_set;
                    }
                    if (aset != XR_NULL_HANDLE) {
                        for (const auto& skv : G().sessions) {
                            if (skv.second.instance == instance &&
                                skv.second.attached_action_sets.find(aset) != skv.second.attached_action_sets.end()) {
                                already_attached = true;
                                break;
                            }
                        }
                    }
                }
                if (already_attached) {
                    return XR_ERROR_ACTIONSETS_ALREADY_ATTACHED;
                }
                if (atype != 0 &&
                    atype != XR_ACTION_TYPE_BOOLEAN_INPUT &&
                    atype != XR_ACTION_TYPE_FLOAT_INPUT) {
                    return XR_ERROR_ACTION_TYPE_MISMATCH;
                }
                XrPath canon_path = b.binding;
                if (pfn_s2p) {
                    const std::string cstr = canonical_microgesture_path(side, slot);
                    XrPath resolved = XR_NULL_PATH;
                    if (!cstr.empty() && pfn_s2p(instance, cstr.c_str(), &resolved) == XR_SUCCESS && resolved != XR_NULL_PATH) {
                        canon_path = resolved;
                    }
                }
                new_mg_bindings.push_back({b.action, canon_path, side, slot});
            } else {
                passthrough_bindings.push_back(b);
                non_mg_actions_for_profile.insert(b.action);
            }
        }
    } else if (suggestedBindings->countSuggestedBindings > 0 && suggestedBindings->suggestedBindings) {
        for (uint32_t i = 0; i < suggestedBindings->countSuggestedBindings; ++i) {
            non_mg_actions_for_profile.insert(suggestedBindings->suggestedBindings[i].action);
        }
    }

    // Also reject replacing previously bound microgesture actions whose action sets are already attached.
    if (intercept_mg) {
        std::lock_guard<std::mutex> lk(G().mu);
        auto it = G().instances.find(instance);
        if (it != G().instances.end() && !it->second.mg_bindings.empty()) {
            for (const auto& prev_b : it->second.mg_bindings) {
                auto ait = G().actions.find(prev_b.action);
                if (ait == G().actions.end()) continue;
                const XrActionSet aset = ait->second.action_set;
                for (const auto& skv : G().sessions) {
                    if (skv.second.instance == instance &&
                        skv.second.attached_action_sets.find(aset) != skv.second.attached_action_sets.end()) {
                        return XR_ERROR_ACTIONSETS_ALREADY_ATTACHED;
                    }
                }
            }
        }
    }

    XrResult res = XR_SUCCESS;
    if (intercept_mg && !new_mg_bindings.empty()) {
        if (!passthrough_bindings.empty()) {
            XrInteractionProfileSuggestedBinding mod_sb = *suggestedBindings;
            mod_sb.countSuggestedBindings = static_cast<uint32_t>(passthrough_bindings.size());
            mod_sb.suggestedBindings = passthrough_bindings.data();
            res = pfn_suggest(instance, &mod_sb);
        } else if (had_native_hand_bindings) {
            // Prior suggestion installed native hand_interaction_ext bindings in the runtime;
            // clear them so the gesture-only replacement does not leave stale native bindings active.
            XrInteractionProfileSuggestedBinding clear_sb = *suggestedBindings;
            clear_sb.countSuggestedBindings = 0;
            clear_sb.suggestedBindings = nullptr;
            res = pfn_suggest(instance, &clear_sb);
        }
    } else {
        res = pfn_suggest(instance, suggestedBindings);
    }

    if (!XR_SUCCEEDED(res)) {
        return res;
    }

    if (mg_enabled && !native_mg_passthrough) {
        std::lock_guard<std::mutex> lk(G().mu);
        auto it = G().instances.find(instance);
        if (it != G().instances.end()) {
            if (is_exact_ext_hand_profile) {
                it->second.mg_bindings = std::move(new_mg_bindings);
                it->second.had_native_hand_profile_bindings = !passthrough_bindings.empty() ||
                    (!intercept_mg && suggestedBindings->countSuggestedBindings > 0);
            }
            if (non_mg_actions_for_profile.empty()) {
                it->second.profile_non_mg_actions.erase(suggestedBindings->interactionProfile);
            } else {
                it->second.profile_non_mg_actions[suggestedBindings->interactionProfile] =
                    std::move(non_mg_actions_for_profile);
            }
            rebuild_non_mg_actions_locked(it->second);
        }
    }

    if (!mm_enabled || native_passthrough || !pfn_p2s) {
        return res;
    }

    std::unordered_map<XrAction, CtrlActionHint> profile_hints;
    if (!is_hand_profile) {
        for (uint32_t i = 0; i < suggestedBindings->countSuggestedBindings; ++i) {
            const auto& b = suggestedBindings->suggestedBindings[i];
            std::string bpath;
            if (!path_to_string(instance, pfn_p2s, b.binding, bpath)) continue;
            int side = -1;
            if (starts_with(bpath, "/user/hand/left/")) {
                side = 0;
            } else if (starts_with(bpath, "/user/hand/right/")) {
                side = 1;
            } else {
                continue;
            }
            int prio = 0;
            if (ends_with(bpath, "/input/grip/pose")) {
                prio = 2;
            } else if (ends_with(bpath, "/input/aim/pose")) {
                prio = 1;
            } else {
                continue;
            }
            auto& dst = profile_hints[b.action];
            if (dst.priority == 0) {
                dst = {side, prio};
            } else {
                if (dst.side != side) dst.side = 2;
                dst.priority = std::max(dst.priority, prio);
            }
        }
    }

    {
        std::lock_guard<std::mutex> lk(G().mu);
        auto it = G().instances.find(instance);
        if (it != G().instances.end()) {
            if (profile_hints.empty()) {
                it->second.profile_ctrl_actions.erase(suggestedBindings->interactionProfile);
            } else {
                for (const auto& akv : profile_hints) {
                    if (G().actions.find(akv.first) == G().actions.end()) {
                        G().actions[akv.first] = {alloc_obj_id_locked(), instance, XR_NULL_HANDLE, 0};
                    }
                }
                it->second.profile_ctrl_actions[suggestedBindings->interactionProfile] = std::move(profile_hints);
            }
            rebuild_ctrl_actions_locked(it->second);
            reclassify_instance_spaces_locked(instance);
        }
    }
    return res;
}

XRAPI_ATTR XrResult XRAPI_CALL mm_xrAttachSessionActionSets(
    XrSession                              session,
    const XrSessionActionSetsAttachInfo*   attachInfo) {
    PFN_xrAttachSessionActionSets pfn = nullptr;
    {
        std::lock_guard<std::mutex> lk(G().mu);
        auto sit = G().sessions.find(session);
        if (sit != G().sessions.end() && !sit->second.retiring) {
            auto iit = G().instances.find(sit->second.instance);
            if (iit != G().instances.end()) pfn = iit->second.pfn_attach_action_sets;
        }
    }
    if (!pfn) return XR_ERROR_HANDLE_INVALID;
    const XrResult res = pfn(session, attachInfo);
    if (XR_SUCCEEDED(res) && attachInfo && attachInfo->actionSets) {
        std::lock_guard<std::mutex> lk(G().mu);
        auto sit = G().sessions.find(session);
        if (sit != G().sessions.end() && !sit->second.retiring) {
            sit->second.attached_action_sets.clear();
            for (uint32_t i = 0; i < attachInfo->countActionSets; ++i) {
                sit->second.attached_action_sets.insert(attachInfo->actionSets[i]);
            }
        }
    }
    return res;
}

XRAPI_ATTR XrResult XRAPI_CALL mm_xrSyncActions(
    XrSession                session,
    const XrActionsSyncInfo* syncInfo) {
    PFN_xrSyncActions pfn_sync = nullptr;
    PFN_xrGetCurrentInteractionProfile pfn_cur_prof = nullptr;
    PFN_xrStringToPath pfn_s2p = nullptr;
    PFN_xrPathToString pfn_p2s = nullptr;
    XrInstance inst_handle = XR_NULL_HANDLE;
    bool mg_enabled = false;
    bool native_mg = false;
    bool has_mg_bindings = false;
    bool had_native_hand_bindings = false;
    bool sim_resumed = false;
    {
        std::lock_guard<std::mutex> lk(G().mu);
        auto sit = G().sessions.find(session);
        if (sit != G().sessions.end() && !sit->second.retiring) {
            inst_handle = sit->second.instance;
            sim_resumed = sit->second.simultaneous_resumed;
            auto iit = G().instances.find(inst_handle);
            if (iit != G().instances.end()) {
                pfn_sync = iit->second.pfn_sync_actions;
                pfn_cur_prof = iit->second.pfn_get_current_interaction_profile;
                pfn_s2p = iit->second.pfn_string_to_path;
                pfn_p2s = iit->second.pfn_path_to_string;
                mg_enabled = iit->second.microgestures_enabled;
                native_mg = iit->second.native_microgestures_passthrough;
                has_mg_bindings = !iit->second.mg_bindings.empty();
                had_native_hand_bindings = iit->second.had_native_hand_profile_bindings;
            }
        }
    }
    if (!pfn_sync) return XR_ERROR_HANDLE_INVALID;

    const XrResult res = pfn_sync(session, syncInfo);
    if (!XR_SUCCEEDED(res) || !mg_enabled || native_mg || !has_mg_bindings || !syncInfo) {
        return res;
    }

    // Resolve active action sets, side filters, and active hand interaction profile outside the global lock.
    std::unordered_map<XrActionSet, uint32_t> active_set_sides; // bit 0 = left, bit 1 = right
    if (res != XR_SESSION_NOT_FOCUSED && syncInfo->countActiveActionSets > 0 && syncInfo->activeActionSets) {
        for (uint32_t i = 0; i < syncInfo->countActiveActionSets; ++i) {
            const auto& aas = syncInfo->activeActionSets[i];
            uint32_t side_mask = 0x3u;
            if (aas.subactionPath != XR_NULL_PATH && pfn_p2s) {
                std::string sp;
                if (path_to_string(inst_handle, pfn_p2s, aas.subactionPath, sp)) {
                    if (sp == "/user/hand/left") side_mask = 0x1u;
                    else if (sp == "/user/hand/right") side_mask = 0x2u;
                    else side_mask = 0u;
                }
            }
            active_set_sides[aas.actionSet] |= side_mask;
        }
    }

    bool hand_profile_active[2] = {true, true};
    resolve_hand_profile_active_unlocked(
        session, inst_handle, pfn_cur_prof, pfn_s2p, pfn_p2s, had_native_hand_bindings, sim_resumed, hand_profile_active);

    const SuppressConfig scfg = get_suppress_config();
    const int64_t now_ms = monotonic_now_ms();
    const XrTime now_ns = static_cast<XrTime>(now_ms) * 1000000LL;
    const MgSnapshot snap = read_mg_snapshot();

    std::lock_guard<std::mutex> lk(G().mu);
    auto sit = G().sessions.find(session);
    auto iit = G().instances.find(inst_handle);
    if (sit == G().sessions.end() || sit->second.retiring || iit == G().instances.end()) {
        return res;
    }

    SessionState& ss = sit->second;
    ++ss.sync_gen;
    ss.last_sync_time_ns = now_ns;
    ss.mg_hand_profile_active[0] = hand_profile_active[0];
    ss.mg_hand_profile_active[1] = hand_profile_active[1];

    // Clear stale held-controller suppression whenever suppression no longer applies.
    for (int h = 0; h < 2; ++h) {
        if (!ss.simultaneous_resumed || !scfg.enabled || ss.ctrl_spaces[h].empty()) {
            ss.held_suppressed[h] = false;
        }
    }

    if (!ss.mg_seq_initialized) {
        ss.mg_last_seq[0] = snap.hand[0].seq;
        ss.mg_last_seq[1] = snap.hand[1].seq;
        ss.mg_seq_initialized = true;
    }

    int fired_slot[2] = {-1, -1};
    XrTime fired_time[2] = {now_ns, now_ns};
    const bool focused = (res != XR_SESSION_NOT_FOCUSED);
    for (int h = 0; h < 2; ++h) {
        if (snap.hand[h].seq != ss.mg_last_seq[h]) {
            ss.mg_last_seq[h] = snap.hand[h].seq;
            if (focused && snap.engine_active && hand_profile_active[h] && !ss.held_suppressed[h]) {
                const int64_t age_ms = now_ms - snap.hand[h].ts_ms;
                if (age_ms >= -100 && age_ms <= kMgEventMaxAgeMs) {
                    const int slot = map_mg_class_to_slot(h, snap.hand[h].mg_class);
                    if (slot >= 0) {
                        fired_slot[h] = slot;
                        fired_time[h] = static_cast<XrTime>(snap.hand[h].ts_ms) * 1000000LL;
                    }
                }
            }
        }
    }

    // Resolve OpenXR action-set priority per (side, slot): higher numeric priority wins.
    bool slot_has_winner[2][5] = {};
    uint32_t slot_max_prio[2][5] = {};
    for (const auto& b : iit->second.mg_bindings) {
        if ((b.side != 0 && b.side != 1) || b.slot < 0 || b.slot >= 5) continue;
        if (!focused || !snap.engine_active || !hand_profile_active[b.side] || ss.held_suppressed[b.side]) {
            continue;
        }
        auto ait = G().actions.find(b.action);
        const XrActionSet aset = (ait != G().actions.end()) ? ait->second.action_set : XR_NULL_HANDLE;
        auto asit = active_set_sides.find(aset);
        if (asit == active_set_sides.end() || (asit->second & (1u << b.side)) == 0u) continue;
        uint32_t prio = 0;
        auto meta_it = G().action_sets.find(aset);
        if (meta_it != G().action_sets.end()) prio = meta_it->second.priority;
        if (!slot_has_winner[b.side][b.slot] || prio > slot_max_prio[b.side][b.slot]) {
            slot_has_winner[b.side][b.slot] = true;
            slot_max_prio[b.side][b.slot] = prio;
        }
    }

    // Aggregate per-action, per-side microgesture state for this sync cycle.
    struct PendingAction {
        bool   bound[2] = {false, false};
        bool   active[2] = {false, false};
        bool   current[2] = {false, false};
        XrTime fire_time[2] = {0, 0};
    };
    std::unordered_map<XrAction, PendingAction> pending;
    for (const auto& b : iit->second.mg_bindings) {
        if ((b.side != 0 && b.side != 1) || b.slot < 0 || b.slot >= 5) continue;
        auto ait = G().actions.find(b.action);
        const XrActionSet aset = (ait != G().actions.end()) ? ait->second.action_set : XR_NULL_HANDLE;
        auto asit = active_set_sides.find(aset);
        const bool set_active_for_side =
            focused && (asit != active_set_sides.end()) && ((asit->second & (1u << b.side)) != 0u);
        uint32_t prio = 0;
        auto meta_it = G().action_sets.find(aset);
        if (meta_it != G().action_sets.end()) prio = meta_it->second.priority;
        const bool wins_priority = !slot_has_winner[b.side][b.slot] || (prio == slot_max_prio[b.side][b.slot]);

        auto& pa = pending[b.action];
        pa.bound[b.side] = true;
        if (set_active_for_side && wins_priority &&
            snap.engine_active && hand_profile_active[b.side] && !ss.held_suppressed[b.side]) {
            pa.active[b.side] = true;
            if (fired_slot[b.side] == b.slot) {
                pa.current[b.side] = true;
                pa.fire_time[b.side] = fired_time[b.side];
            }
        }
    }

    auto advance_pure_edge = [&](CombinedActionEdge& edge, bool now_active, bool now_cur, XrTime ftime) {
        if (!now_active) {
            edge.was_active = false;
            edge.prev_bool = false;
            edge.prev_float = 0.0f;
            edge.last_change_time = 0;
            edge.eval_sync_gen = ss.sync_gen;
            edge.eval_changed = false;
            edge.eval_change_time = 0;
            return;
        }
        const float fval = now_cur ? 1.0f : 0.0f;
        if (!edge.has_prev || !edge.was_active) {
            edge.has_prev = true;
            edge.was_active = true;
            edge.prev_bool = now_cur;
            edge.prev_float = fval;
            edge.last_change_time = now_cur ? ftime : 0;
            edge.eval_sync_gen = ss.sync_gen;
            edge.eval_changed = false;
            edge.eval_change_time = edge.last_change_time;
            return;
        }
        const bool changed = (now_cur != edge.prev_bool);
        if (changed) {
            edge.last_change_time = now_cur ? ftime : now_ns;
        }
        edge.prev_bool = now_cur;
        edge.prev_float = fval;
        edge.eval_sync_gen = ss.sync_gen;
        edge.eval_changed = changed;
        edge.eval_change_time = edge.last_change_time;
    };

    for (const auto& kv : pending) {
        const XrAction act = kv.first;
        auto& arr = ss.mg_action_states[act];
        for (int h = 0; h < 2; ++h) {
            if (!kv.second.bound[h]) {
                arr[h] = {};
            } else {
                arr[h].active = kv.second.active[h];
                arr[h].current = kv.second.current[h];
                arr[h].fire_time = kv.second.fire_time[h];
            }
        }
        const bool has_non_mg = (iit->second.non_mg_actions.find(act) != iit->second.non_mg_actions.end());
        auto& edges = ss.combined_edges[act];
        if (!has_non_mg) {
            // Eagerly advance edge history for all 3 subaction keys (0=L, 1=R, 2=ALL) so skipped
            // xrGetActionState calls during focus loss / inactivity still reset edge history cleanly.
            for (int h = 0; h < 2; ++h) {
                advance_pure_edge(edges[h], arr[h].active, arr[h].current, arr[h].fire_time);
            }
            const bool all_active = arr[0].active || arr[1].active;
            const bool all_cur = (arr[0].active && arr[0].current) || (arr[1].active && arr[1].current);
            const XrTime all_ftime = std::max(
                (arr[0].active && arr[0].current) ? arr[0].fire_time : 0,
                (arr[1].active && arr[1].current) ? arr[1].fire_time : 0);
            advance_pure_edge(edges[2], all_active, all_cur, all_ftime);
        } else if (!focused) {
            for (int k = 0; k < 3; ++k) {
                edges[k].was_active = false;
                edges[k].prev_bool = false;
                edges[k].prev_float = 0.0f;
                edges[k].last_change_time = 0;
            }
        }
    }
    return res;
}

XRAPI_ATTR XrResult XRAPI_CALL mm_xrGetActionStateBoolean(
    XrSession                   session,
    const XrActionStateGetInfo* getInfo,
    XrActionStateBoolean*       state) {
    PFN_xrGetActionStateBoolean pfn_get = nullptr;
    PFN_xrPathToString pfn_p2s = nullptr;
    XrInstance inst_handle = XR_NULL_HANDLE;
    bool mg_enabled = false;
    bool native_mg = false;
    {
        std::lock_guard<std::mutex> lk(G().mu);
        auto sit = G().sessions.find(session);
        if (sit != G().sessions.end() && !sit->second.retiring) {
            inst_handle = sit->second.instance;
            auto iit = G().instances.find(inst_handle);
            if (iit != G().instances.end()) {
                pfn_get = iit->second.pfn_get_action_state_boolean;
                pfn_p2s = iit->second.pfn_path_to_string;
                mg_enabled = iit->second.microgestures_enabled;
                native_mg = iit->second.native_microgestures_passthrough;
            }
        }
    }
    if (!pfn_get) return XR_ERROR_HANDLE_INVALID;

    const XrResult res = pfn_get(session, getInfo, state);
    if (!XR_SUCCEEDED(res) || !mg_enabled || native_mg || !getInfo || !state) {
        return res;
    }

    int sub_side = -1; // -1 = both sides, 0 = left, 1 = right, -2 = unrelated subaction
    if (getInfo->subactionPath != XR_NULL_PATH && pfn_p2s) {
        std::string sp;
        if (path_to_string(inst_handle, pfn_p2s, getInfo->subactionPath, sp)) {
            if (sp == "/user/hand/left") sub_side = 0;
            else if (sp == "/user/hand/right") sub_side = 1;
            else sub_side = -2;
        }
    }
    if (sub_side == -2) {
        return res;
    }
    const int sub_key = (sub_side == 0) ? 0 : (sub_side == 1 ? 1 : 2);

    std::lock_guard<std::mutex> lk(G().mu);
    auto sit = G().sessions.find(session);
    auto iit = G().instances.find(inst_handle);
    if (sit == G().sessions.end() || iit == G().instances.end()) {
        return res;
    }
    bool side_bound[2] = {false, false};
    bool has_mg = false;
    for (const auto& b : iit->second.mg_bindings) {
        if (b.action == getInfo->action && (b.side == 0 || b.side == 1)) {
            if (sub_side == -1 || sub_side == b.side) {
                side_bound[b.side] = true;
                has_mg = true;
            }
        }
    }
    if (!has_mg) {
        return res;
    }

    bool mg_active = false;
    bool mg_current = false;
    XrTime mg_ftime = 0;
    auto stit = sit->second.mg_action_states.find(getInfo->action);
    if (stit != sit->second.mg_action_states.end()) {
        for (int h = 0; h < 2; ++h) {
            if (!side_bound[h]) continue;
            const auto& st = stit->second[h];
            if (st.active) {
                mg_active = true;
                if (st.current) {
                    mg_current = true;
                    if (st.fire_time > mg_ftime) mg_ftime = st.fire_time;
                }
            }
        }
    }

    const bool has_non_mg = (iit->second.non_mg_actions.find(getInfo->action) != iit->second.non_mg_actions.end());
    auto& edge = sit->second.combined_edges[getInfo->action][sub_key];
    if (!has_non_mg) {
        if (edge.eval_sync_gen == sit->second.sync_gen && sit->second.sync_gen != 0) {
            state->isActive = edge.was_active ? XR_TRUE : XR_FALSE;
            state->currentState = (edge.was_active && edge.prev_bool) ? XR_TRUE : XR_FALSE;
            state->changedSinceLastSync = edge.eval_changed ? XR_TRUE : XR_FALSE;
            state->lastChangeTime = edge.eval_change_time;
        } else {
            state->isActive = XR_FALSE;
            state->currentState = XR_FALSE;
            state->changedSinceLastSync = XR_FALSE;
            state->lastChangeTime = 0;
        }
        return res;
    }

    const bool final_active = (state->isActive == XR_TRUE) || mg_active;
    const bool final_cur = final_active && ((state->isActive == XR_TRUE && state->currentState == XR_TRUE) || mg_current);
    const XrTime sync_ns = sit->second.last_sync_time_ns;

    if (edge.eval_sync_gen != sit->second.sync_gen || sit->second.sync_gen == 0) {
        if (!final_active) {
            edge.was_active = false;
            edge.prev_bool = false;
            edge.prev_float = 0.0f;
            edge.last_change_time = 0;
            edge.eval_changed = false;
            edge.eval_change_time = 0;
        } else if (!edge.has_prev || !edge.was_active) {
            edge.has_prev = true;
            edge.was_active = true;
            edge.prev_bool = final_cur;
            edge.prev_float = final_cur ? 1.0f : 0.0f;
            edge.last_change_time = (state->isActive == XR_TRUE && state->lastChangeTime > 0)
                ? state->lastChangeTime
                : (mg_current ? mg_ftime : 0);
            edge.eval_changed = false;
            edge.eval_change_time = edge.last_change_time;
        } else {
            const bool changed = (final_cur != edge.prev_bool);
            if (changed) {
                XrTime ct = sync_ns;
                if (mg_current && mg_ftime > 0) ct = mg_ftime;
                else if (state->changedSinceLastSync == XR_TRUE && state->lastChangeTime > 0) ct = state->lastChangeTime;
                edge.last_change_time = ct;
            }
            edge.prev_bool = final_cur;
            edge.prev_float = final_cur ? 1.0f : 0.0f;
            edge.eval_changed = changed;
            edge.eval_change_time = edge.last_change_time;
        }
        edge.eval_sync_gen = sit->second.sync_gen;
    }

    state->isActive = final_active ? XR_TRUE : XR_FALSE;
    state->currentState = final_cur ? XR_TRUE : XR_FALSE;
    state->changedSinceLastSync = edge.eval_changed ? XR_TRUE : XR_FALSE;
    state->lastChangeTime = edge.eval_change_time;
    return res;
}

XRAPI_ATTR XrResult XRAPI_CALL mm_xrGetActionStateFloat(
    XrSession                   session,
    const XrActionStateGetInfo* getInfo,
    XrActionStateFloat*         state) {
    PFN_xrGetActionStateFloat pfn_get = nullptr;
    PFN_xrPathToString pfn_p2s = nullptr;
    XrInstance inst_handle = XR_NULL_HANDLE;
    bool mg_enabled = false;
    bool native_mg = false;
    {
        std::lock_guard<std::mutex> lk(G().mu);
        auto sit = G().sessions.find(session);
        if (sit != G().sessions.end() && !sit->second.retiring) {
            inst_handle = sit->second.instance;
            auto iit = G().instances.find(inst_handle);
            if (iit != G().instances.end()) {
                pfn_get = iit->second.pfn_get_action_state_float;
                pfn_p2s = iit->second.pfn_path_to_string;
                mg_enabled = iit->second.microgestures_enabled;
                native_mg = iit->second.native_microgestures_passthrough;
            }
        }
    }
    if (!pfn_get) return XR_ERROR_HANDLE_INVALID;

    const XrResult res = pfn_get(session, getInfo, state);
    if (!XR_SUCCEEDED(res) || !mg_enabled || native_mg || !getInfo || !state) {
        return res;
    }

    int sub_side = -1;
    if (getInfo->subactionPath != XR_NULL_PATH && pfn_p2s) {
        std::string sp;
        if (path_to_string(inst_handle, pfn_p2s, getInfo->subactionPath, sp)) {
            if (sp == "/user/hand/left") sub_side = 0;
            else if (sp == "/user/hand/right") sub_side = 1;
            else sub_side = -2;
        }
    }
    if (sub_side == -2) {
        return res;
    }
    const int sub_key = (sub_side == 0) ? 0 : (sub_side == 1 ? 1 : 2);

    std::lock_guard<std::mutex> lk(G().mu);
    auto sit = G().sessions.find(session);
    auto iit = G().instances.find(inst_handle);
    if (sit == G().sessions.end() || iit == G().instances.end()) {
        return res;
    }
    bool side_bound[2] = {false, false};
    bool has_mg = false;
    for (const auto& b : iit->second.mg_bindings) {
        if (b.action == getInfo->action && (b.side == 0 || b.side == 1)) {
            if (sub_side == -1 || sub_side == b.side) {
                side_bound[b.side] = true;
                has_mg = true;
            }
        }
    }
    if (!has_mg) {
        return res;
    }

    bool mg_active = false;
    bool mg_current = false;
    XrTime mg_ftime = 0;
    auto stit = sit->second.mg_action_states.find(getInfo->action);
    if (stit != sit->second.mg_action_states.end()) {
        for (int h = 0; h < 2; ++h) {
            if (!side_bound[h]) continue;
            const auto& st = stit->second[h];
            if (st.active) {
                mg_active = true;
                if (st.current) {
                    mg_current = true;
                    if (st.fire_time > mg_ftime) mg_ftime = st.fire_time;
                }
            }
        }
    }

    const bool has_non_mg = (iit->second.non_mg_actions.find(getInfo->action) != iit->second.non_mg_actions.end());
    auto& edge = sit->second.combined_edges[getInfo->action][sub_key];
    if (!has_non_mg) {
        if (edge.eval_sync_gen == sit->second.sync_gen && sit->second.sync_gen != 0) {
            state->isActive = edge.was_active ? XR_TRUE : XR_FALSE;
            state->currentState = (edge.was_active && edge.prev_bool) ? 1.0f : 0.0f;
            state->changedSinceLastSync = edge.eval_changed ? XR_TRUE : XR_FALSE;
            state->lastChangeTime = edge.eval_change_time;
        } else {
            state->isActive = XR_FALSE;
            state->currentState = 0.0f;
            state->changedSinceLastSync = XR_FALSE;
            state->lastChangeTime = 0;
        }
        return res;
    }

    const bool final_active = (state->isActive == XR_TRUE) || mg_active;
    const float rt_val = (state->isActive == XR_TRUE) ? state->currentState : 0.0f;
    const float mg_val = (mg_active && mg_current) ? 1.0f : 0.0f;
    const float final_val = final_active ? std::max(rt_val, mg_val) : 0.0f;
    const XrTime sync_ns = sit->second.last_sync_time_ns;

    if (edge.eval_sync_gen != sit->second.sync_gen || sit->second.sync_gen == 0) {
        if (!final_active) {
            edge.was_active = false;
            edge.prev_bool = false;
            edge.prev_float = 0.0f;
            edge.last_change_time = 0;
            edge.eval_changed = false;
            edge.eval_change_time = 0;
        } else if (!edge.has_prev || !edge.was_active) {
            edge.has_prev = true;
            edge.was_active = true;
            edge.prev_bool = (final_val > 0.0f);
            edge.prev_float = final_val;
            edge.last_change_time = (state->isActive == XR_TRUE && state->lastChangeTime > 0)
                ? state->lastChangeTime
                : (mg_current ? mg_ftime : 0);
            edge.eval_changed = false;
            edge.eval_change_time = edge.last_change_time;
        } else {
            const bool changed = (final_val != edge.prev_float);
            if (changed) {
                XrTime ct = sync_ns;
                if (mg_val >= rt_val && mg_current && mg_ftime > 0) ct = mg_ftime;
                else if (state->changedSinceLastSync == XR_TRUE && state->lastChangeTime > 0) ct = state->lastChangeTime;
                edge.last_change_time = ct;
            }
            edge.prev_bool = (final_val > 0.0f);
            edge.prev_float = final_val;
            edge.eval_changed = changed;
            edge.eval_change_time = edge.last_change_time;
        }
        edge.eval_sync_gen = sit->second.sync_gen;
    }

    state->isActive = final_active ? XR_TRUE : XR_FALSE;
    state->currentState = final_val;
    state->changedSinceLastSync = edge.eval_changed ? XR_TRUE : XR_FALSE;
    state->lastChangeTime = edge.eval_change_time;
    return res;
}

XRAPI_ATTR XrResult XRAPI_CALL mm_xrEnumerateBoundSourcesForAction(
    XrSession                                   session,
    const XrBoundSourcesForActionEnumerateInfo* enumerateInfo,
    uint32_t                                    sourceCapacityInput,
    uint32_t*                                   sourceCountOutput,
    XrPath*                                     sources) {
    PFN_xrEnumerateBoundSourcesForAction pfn_enum = nullptr;
    PFN_xrGetCurrentInteractionProfile pfn_cur_prof = nullptr;
    PFN_xrStringToPath pfn_s2p = nullptr;
    PFN_xrPathToString pfn_p2s = nullptr;
    XrInstance inst_handle = XR_NULL_HANDLE;
    bool mg_enabled = false;
    bool native_mg = false;
    bool had_native_hand_bindings = false;
    bool sim_resumed = false;
    bool held_suppressed[2] = {false, false};
    std::vector<MgBinding> cand_mg;
    {
        std::lock_guard<std::mutex> lk(G().mu);
        auto sit = G().sessions.find(session);
        if (sit != G().sessions.end() && !sit->second.retiring) {
            inst_handle = sit->second.instance;
            sim_resumed = sit->second.simultaneous_resumed;
            held_suppressed[0] = sit->second.held_suppressed[0];
            held_suppressed[1] = sit->second.held_suppressed[1];
            auto iit = G().instances.find(inst_handle);
            if (iit != G().instances.end()) {
                pfn_enum = iit->second.pfn_enumerate_bound_sources;
                pfn_cur_prof = iit->second.pfn_get_current_interaction_profile;
                pfn_s2p = iit->second.pfn_string_to_path;
                pfn_p2s = iit->second.pfn_path_to_string;
                mg_enabled = iit->second.microgestures_enabled;
                native_mg = iit->second.native_microgestures_passthrough;
                had_native_hand_bindings = iit->second.had_native_hand_profile_bindings;
                if (mg_enabled && !native_mg && enumerateInfo) {
                    for (const auto& b : iit->second.mg_bindings) {
                        if (b.action == enumerateInfo->action && b.binding_path != XR_NULL_PATH) {
                            cand_mg.push_back(b);
                        }
                    }
                }
            }
        }
    }
    if (!pfn_enum) return XR_ERROR_HANDLE_INVALID;
    if (!mg_enabled || native_mg || cand_mg.empty() || !sourceCountOutput) {
        return pfn_enum(session, enumerateInfo, sourceCapacityInput, sourceCountOutput, sources);
    }

    bool hand_profile_active[2] = {true, true};
    resolve_hand_profile_active_unlocked(
        session, inst_handle, pfn_cur_prof, pfn_s2p, pfn_p2s, had_native_hand_bindings, sim_resumed, hand_profile_active);

    std::vector<XrPath> extra_paths;
    for (const auto& b : cand_mg) {
        if ((b.side == 0 || b.side == 1) && hand_profile_active[b.side] && !held_suppressed[b.side]) {
            if (std::find(extra_paths.begin(), extra_paths.end(), b.binding_path) == extra_paths.end()) {
                extra_paths.push_back(b.binding_path);
            }
        }
    }
    if (extra_paths.empty()) {
        return pfn_enum(session, enumerateInfo, sourceCapacityInput, sourceCountOutput, sources);
    }

    uint32_t base_count = 0;
    XrResult r = pfn_enum(session, enumerateInfo, 0, &base_count, nullptr);
    if (!XR_SUCCEEDED(r)) return r;

    std::vector<XrPath> combined(base_count);
    if (base_count > 0) {
        uint32_t written = 0;
        r = pfn_enum(session, enumerateInfo, base_count, &written, combined.data());
        if (!XR_SUCCEEDED(r)) return r;
        combined.resize(std::min<size_t>(written, combined.size()));
    }
    for (XrPath p : extra_paths) {
        if (std::find(combined.begin(), combined.end(), p) == combined.end()) {
            combined.push_back(p);
        }
    }

    const uint32_t total = static_cast<uint32_t>(combined.size());
    *sourceCountOutput = total;
    if (sourceCapacityInput == 0) return XR_SUCCESS;
    if (sourceCapacityInput < total) return XR_ERROR_SIZE_INSUFFICIENT;
    if (!sources) return XR_ERROR_VALIDATION_FAILURE;
    for (uint32_t i = 0; i < total; ++i) {
        sources[i] = combined[i];
    }
    return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL mm_xrGetInputSourceLocalizedName(
    XrSession                                 session,
    const XrInputSourceLocalizedNameGetInfo*  getInfo,
    uint32_t                                  bufferCapacityInput,
    uint32_t*                                 bufferCountOutput,
    char*                                     buffer) {
    PFN_xrGetInputSourceLocalizedName pfn_loc = nullptr;
    PFN_xrPathToString pfn_p2s = nullptr;
    XrInstance inst_handle = XR_NULL_HANDLE;
    bool mg_enabled = false;
    bool native_mg = false;
    {
        std::lock_guard<std::mutex> lk(G().mu);
        auto sit = G().sessions.find(session);
        if (sit != G().sessions.end() && !sit->second.retiring) {
            inst_handle = sit->second.instance;
            auto iit = G().instances.find(inst_handle);
            if (iit != G().instances.end()) {
                pfn_loc = iit->second.pfn_get_input_source_localized_name;
                pfn_p2s = iit->second.pfn_path_to_string;
                mg_enabled = iit->second.microgestures_enabled;
                native_mg = iit->second.native_microgestures_passthrough;
            }
        }
    }
    if (!pfn_loc) return XR_ERROR_HANDLE_INVALID;

    if (mg_enabled && !native_mg && getInfo && bufferCountOutput && pfn_p2s) {
        std::string sp;
        int side = -1;
        int slot = -1;
        if (path_to_string(inst_handle, pfn_p2s, getInfo->sourcePath, sp) &&
            parse_microgesture_path(sp, side, slot)) {
            const std::string name = build_mg_localized_name(side, slot, getInfo->whichComponents);
            const uint32_t need = static_cast<uint32_t>(name.size() + 1);
            *bufferCountOutput = need;
            if (bufferCapacityInput == 0) return XR_SUCCESS;
            if (bufferCapacityInput < need) return XR_ERROR_SIZE_INSUFFICIENT;
            if (!buffer) return XR_ERROR_VALIDATION_FAILURE;
            std::memcpy(buffer, name.c_str(), need);
            return XR_SUCCESS;
        }
    }
    return pfn_loc(session, getInfo, bufferCapacityInput, bufferCountOutput, buffer);
}

XRAPI_ATTR XrResult XRAPI_CALL mm_xrCreateReferenceSpace(
    XrSession   session,
    const void* createInfo,
    XrSpace*    space) {
    PFN_xrCreateReferenceSpace pfn = nullptr;
    XrInstance inst = XR_NULL_HANDLE;
    {
        std::lock_guard<std::mutex> lk(G().mu);
        auto sit = G().sessions.find(session);
        if (sit != G().sessions.end() && !sit->second.retiring) {
            inst = sit->second.instance;
            auto iit = G().instances.find(inst);
            if (iit != G().instances.end()) pfn = iit->second.pfn_create_reference_space;
        }
    }
    if (!pfn) return XR_ERROR_HANDLE_INVALID;
    const XrResult res = pfn(session, createInfo, space);
    if (XR_SUCCEEDED(res) && space && *space != XR_NULL_HANDLE) {
        std::lock_guard<std::mutex> lk(G().mu);
        auto sit = G().sessions.find(session);
        if (sit != G().sessions.end() && !sit->second.retiring) {
            SpaceState st;
            st.obj_id = alloc_obj_id_locked();
            st.handle = *space;
            st.session = session;
            st.instance = inst;
            st.is_action_space = false;
            G().spaces[*space] = st;
        }
    }
    return res;
}

XRAPI_ATTR XrResult XRAPI_CALL mm_xrCreateActionSpace(
    XrSession                      session,
    const XrActionSpaceCreateInfo* createInfo,
    XrSpace*                       space) {
    PFN_xrCreateActionSpace pfn_create = nullptr;
    PFN_xrPathToString pfn_p2s = nullptr;
    XrInstance inst = XR_NULL_HANDLE;
    {
        std::lock_guard<std::mutex> lk(G().mu);
        auto sit = G().sessions.find(session);
        if (sit != G().sessions.end() && !sit->second.retiring) {
            inst = sit->second.instance;
            auto iit = G().instances.find(inst);
            if (iit != G().instances.end()) {
                pfn_create = iit->second.pfn_create_action_space;
                pfn_p2s = iit->second.pfn_path_to_string;
            }
        }
    }
    if (!pfn_create) {
        return XR_ERROR_HANDLE_INVALID;
    }

    const XrResult res = pfn_create(session, createInfo, space);
    if (XR_SUCCEEDED(res) && createInfo && space && *space != XR_NULL_HANDLE) {
        int subaction_side = -1;
        if (createInfo->subactionPath != XR_NULL_PATH && pfn_p2s) {
            std::string sp;
            if (path_to_string(inst, pfn_p2s, createInfo->subactionPath, sp)) {
                if (sp == "/user/hand/left") subaction_side = 0;
                else if (sp == "/user/hand/right") subaction_side = 1;
            }
        }
        std::lock_guard<std::mutex> lk(G().mu);
        auto sit = G().sessions.find(session);
        auto iit = G().instances.find(inst);
        if (sit != G().sessions.end() && !sit->second.retiring && iit != G().instances.end()) {
            SpaceState st;
            st.obj_id = alloc_obj_id_locked();
            st.handle = *space;
            st.session = session;
            st.instance = inst;
            st.is_action_space = true;
            st.action = createInfo->action;
            st.subaction_side = subaction_side;
            st.pose_in_action_space = createInfo->poseInActionSpace;
            classify_space_locked(iit->second, st);
            G().spaces[*space] = st;
            if (st.side == 0 || st.side == 1) {
                sit->second.ctrl_spaces[st.side].push_back(*space);
            }
        }
    }
    return res;
}

XRAPI_ATTR XrResult XRAPI_CALL mm_xrDestroySpace(XrSpace space) {
    uint64_t expected_obj_id = 0;
    PFN_xrDestroySpace pfn_destroy = nullptr;
    bool tracked = false;
    {
        std::unique_lock<std::mutex> lk(G().mu);
        auto spit = G().spaces.find(space);
        if (spit != G().spaces.end()) {
            tracked = true;
            expected_obj_id = spit->second.obj_id;
            spit->second.retiring = true;
            G().space_cv.wait(lk, [space, expected_obj_id] {
                auto it = G().spaces.find(space);
                return it == G().spaces.end() || it->second.obj_id != expected_obj_id || it->second.in_use == 0;
            });
            spit = G().spaces.find(space);
            if (spit != G().spaces.end() && spit->second.obj_id == expected_obj_id) {
                auto iit = G().instances.find(spit->second.instance);
                if (iit != G().instances.end()) {
                    pfn_destroy = iit->second.pfn_destroy_space;
                }
            }
        }
    }
    if (!pfn_destroy) {
        if (tracked) {
            std::lock_guard<std::mutex> lk(G().mu);
            auto spit = G().spaces.find(space);
            if (spit != G().spaces.end() && spit->second.obj_id == expected_obj_id) {
                spit->second.retiring = false;
            }
        }
        return XR_ERROR_HANDLE_INVALID;
    }

    const XrResult res = pfn_destroy(space);
    if (tracked) {
        std::lock_guard<std::mutex> lk(G().mu);
        auto spit = G().spaces.find(space);
        if (spit != G().spaces.end() && spit->second.obj_id == expected_obj_id) {
            if (XR_SUCCEEDED(res)) {
                auto sit = G().sessions.find(spit->second.session);
                if (sit != G().sessions.end()) {
                    for (int s = 0; s < 2; ++s) {
                        auto& vec = sit->second.ctrl_spaces[s];
                        vec.erase(std::remove(vec.begin(), vec.end(), space), vec.end());
                    }
                }
                G().spaces.erase(spit);
            } else {
                spit->second.retiring = false;
            }
        }
    }
    return res;
}

XRAPI_ATTR XrResult XRAPI_CALL mm_xrCreateHandTrackerEXT(
    XrSession                         session,
    const XrHandTrackerCreateInfoEXT* createInfo,
    XrHandTrackerEXT*                 handTracker) {
    PFN_xrCreateHandTrackerEXT pfn_create = nullptr;
    XrInstance inst = XR_NULL_HANDLE;
    bool ds_enabled = false;
    bool native_ds = false;
    {
        std::lock_guard<std::mutex> lk(G().mu);
        auto sit = G().sessions.find(session);
        if (sit != G().sessions.end() && !sit->second.retiring) {
            inst = sit->second.instance;
            auto iit = G().instances.find(inst);
            if (iit != G().instances.end()) {
                pfn_create = iit->second.pfn_create_hand_tracker;
                ds_enabled = iit->second.data_source_enabled;
                native_ds = iit->second.native_data_source_passthrough;
            }
        }
    }
    if (!pfn_create) {
        return XR_ERROR_HANDLE_INVALID;
    }

    const XrHandTrackerCreateInfoEXT* forward_ci = createInfo;
    XrHandTrackerCreateInfoEXT mod_ci{};
    bool has_ds_info = false;
    if (ds_enabled && !native_ds && createInfo) {
        for (const auto* node = reinterpret_cast<const XrBaseInStructure*>(createInfo->next);
             node != nullptr;
             node = node->next) {
            if (node->type == XR_TYPE_HAND_TRACKING_DATA_SOURCE_INFO_EXT) {
                has_ds_info = true;
                const auto* ds_info = reinterpret_cast<const XrHandTrackingDataSourceInfoEXT*>(node);
                // XR_EXT_hand_tracking_data_source spec: count == 0, null pointer, or duplicate entries
                // MUST return XR_ERROR_VALIDATION_FAILURE.
                if (ds_info->requestedDataSourceCount == 0 || !ds_info->requestedDataSources) {
                    return XR_ERROR_VALIDATION_FAILURE;
                }
                bool has_unobstructed = false;
                for (uint32_t i = 0; i < ds_info->requestedDataSourceCount; ++i) {
                    for (uint32_t j = i + 1; j < ds_info->requestedDataSourceCount; ++j) {
                        if (ds_info->requestedDataSources[i] == ds_info->requestedDataSources[j]) {
                            return XR_ERROR_VALIDATION_FAILURE;
                        }
                    }
                    if (ds_info->requestedDataSources[i] == XR_HAND_TRACKING_DATA_SOURCE_UNOBSTRUCTED_EXT) {
                        has_unobstructed = true;
                    }
                }
                if (!has_unobstructed) {
                    return XR_ERROR_FEATURE_UNSUPPORTED;
                }
            }
        }
        // Skip leading XrHandTrackingDataSourceInfoEXT nodes without mutating caller's const chain.
        const auto* head = reinterpret_cast<const XrBaseInStructure*>(createInfo->next);
        if (head && head->type == XR_TYPE_HAND_TRACKING_DATA_SOURCE_INFO_EXT) {
            mod_ci = *createInfo;
            while (head && head->type == XR_TYPE_HAND_TRACKING_DATA_SOURCE_INFO_EXT) {
                head = head->next;
            }
            mod_ci.next = head;
            forward_ci = &mod_ci;
        }
    }

    const XrResult res = pfn_create(session, forward_ci, handTracker);
    if (XR_SUCCEEDED(res) && createInfo && handTracker && *handTracker != XR_NULL_HANDLE) {
        std::lock_guard<std::mutex> lk(G().mu);
        HandTrackerState hts;
        hts.obj_id = alloc_obj_id_locked();
        hts.handle = *handTracker;
        hts.session = session;
        hts.instance = inst;
        hts.side = (createInfo->hand == XR_HAND_LEFT_EXT) ? 0 :
                   (createInfo->hand == XR_HAND_RIGHT_EXT) ? 1 : -1;
        hts.has_data_source_info = has_ds_info;
        G().hand_trackers[*handTracker] = hts;
    }
    return res;
}

XRAPI_ATTR XrResult XRAPI_CALL mm_xrDestroyHandTrackerEXT(XrHandTrackerEXT handTracker) {
    uint64_t expected_obj_id = 0;
    PFN_xrDestroyHandTrackerEXT pfn_destroy = nullptr;
    bool tracked = false;
    {
        std::lock_guard<std::mutex> lk(G().mu);
        auto hit = G().hand_trackers.find(handTracker);
        if (hit != G().hand_trackers.end()) {
            tracked = true;
            expected_obj_id = hit->second.obj_id;
            hit->second.retiring = true;
            auto iit = G().instances.find(hit->second.instance);
            if (iit != G().instances.end()) {
                pfn_destroy = iit->second.pfn_destroy_hand_tracker;
            }
        }
    }
    if (!pfn_destroy) {
        if (tracked) {
            std::lock_guard<std::mutex> lk(G().mu);
            auto hit = G().hand_trackers.find(handTracker);
            if (hit != G().hand_trackers.end() && hit->second.obj_id == expected_obj_id) {
                hit->second.retiring = false;
            }
        }
        return XR_ERROR_HANDLE_INVALID;
    }

    const XrResult res = pfn_destroy(handTracker);
    if (tracked) {
        std::lock_guard<std::mutex> lk(G().mu);
        auto hit = G().hand_trackers.find(handTracker);
        if (hit != G().hand_trackers.end() && hit->second.obj_id == expected_obj_id) {
            if (XR_SUCCEEDED(res)) {
                G().hand_trackers.erase(hit);
            } else {
                hit->second.retiring = false;
            }
        }
    }
    return res;
}

XRAPI_ATTR XrResult XRAPI_CALL mm_xrLocateHandJointsEXT(
    XrHandTrackerEXT                 handTracker,
    const XrHandJointsLocateInfoEXT* locateInfo,
    XrHandJointLocationsEXT*         locations) {
    struct LeasedSpace {
        XrSpace  space = XR_NULL_HANDLE;
        uint64_t obj_id = 0;
        int      priority = 0;
        XrPosef  pose_in_action_space{{0.0f, 0.0f, 0.0f, 1.0f}, {0.0f, 0.0f, 0.0f}};
    };
    struct SpaceLeaseGuard {
        std::vector<LeasedSpace> list;
        ~SpaceLeaseGuard() {
            if (list.empty()) return;
            std::lock_guard<std::mutex> lk(G().mu);
            for (const auto& ls : list) {
                auto it = G().spaces.find(ls.space);
                if (it != G().spaces.end() && it->second.obj_id == ls.obj_id && it->second.in_use > 0) {
                    --it->second.in_use;
                }
            }
            G().space_cv.notify_all();
        }
    };

    PFN_xrLocateHandJointsEXT pfn_locate_ht = nullptr;
    PFN_xrLocateSpace pfn_locate_space = nullptr;
    PFN_xrGetActiveInputDeviceTypePico pfn_get_active = nullptr;
    PFN_xrSetAppHandTrackingEnabledPico pfn_set_app_ht = nullptr;
    XrInstance inst_handle = XR_NULL_HANDLE;
    XrSession session = XR_NULL_HANDLE;
    uint64_t session_obj_id = 0;
    uint64_t ht_obj_id = 0;
    uint64_t snap_suppress_gen = 0;
    int side = -1;
    bool sim_resumed = false;
    bool native_passthrough = false;
    bool fb_aim_synth = false;
    bool fb_mesh_synth = false;
    bool ds_synth = false;
    bool ht_has_ds_info = false;
    bool prev_suppressed = false;
    SpaceLeaseGuard leases;

    {
        std::lock_guard<std::mutex> lk(G().mu);
        auto hit = G().hand_trackers.find(handTracker);
        if (hit != G().hand_trackers.end() && !hit->second.retiring) {
            ht_obj_id = hit->second.obj_id;
            session = hit->second.session;
            inst_handle = hit->second.instance;
            side = hit->second.side;
            ht_has_ds_info = hit->second.has_data_source_info;
            auto iit = G().instances.find(inst_handle);
            if (iit != G().instances.end()) {
                pfn_locate_ht = iit->second.pfn_locate_hand_joints;
                pfn_locate_space = iit->second.pfn_locate_space;
                pfn_get_active = iit->second.pfn_get_active_input;
                pfn_set_app_ht = iit->second.pfn_set_app_ht;
                native_passthrough = iit->second.native_meta_passthrough;
                fb_aim_synth = iit->second.fb_aim_enabled && !iit->second.native_fb_aim_passthrough;
                fb_mesh_synth = iit->second.fb_mesh_enabled && !iit->second.native_fb_mesh_passthrough;
                ds_synth = iit->second.data_source_enabled && !iit->second.native_data_source_passthrough;
            }
            auto sit = G().sessions.find(session);
            if (!native_passthrough && sit != G().sessions.end() && !sit->second.retiring) {
                session_obj_id = sit->second.obj_id;
                sim_resumed = sit->second.simultaneous_resumed;
                snap_suppress_gen = sit->second.suppress_gen;
                if (sim_resumed && (side == 0 || side == 1)) {
                    prev_suppressed = sit->second.held_suppressed[side];
                    for (XrSpace sp_handle : sit->second.ctrl_spaces[side]) {
                        auto spit = G().spaces.find(sp_handle);
                        if (spit != G().spaces.end() && !spit->second.retiring) {
                            ++spit->second.in_use;
                            leases.list.push_back({
                                sp_handle,
                                spit->second.obj_id,
                                spit->second.priority,
                                spit->second.pose_in_action_space
                            });
                        }
                    }
                }
            }
        }
    }

    if (!pfn_locate_ht) {
        return XR_ERROR_HANDLE_INVALID;
    }

    // Temporarily unlink synthesized extension output structs (XR_EXT_hand_tracking_data_source,
    // XR_FB_hand_tracking_mesh scale) so libpxrruntime.so never sees unknown structure types in
    // locations->next. Note: XrHandTrackingAimStateFB is intentionally KEPT linked because
    // libpxrruntime.so natively populates aimPose in baseSpace + status + pinchStrength!
    struct SavedOutNode {
        XrBaseOutStructure* prev;
        XrBaseOutStructure* node;
    };
    std::vector<SavedOutNode> unlinked_nodes;
    std::vector<XrHandTrackingDataSourceStateEXT*> ds_nodes;
    std::vector<XrHandTrackingScaleFB*> scale_nodes;
    if ((ds_synth || fb_mesh_synth) && locations) {
        XrBaseOutStructure* prev = reinterpret_cast<XrBaseOutStructure*>(locations);
        XrBaseOutStructure* cur = prev->next;
        while (cur != nullptr) {
            if (ds_synth && cur->type == XR_TYPE_HAND_TRACKING_DATA_SOURCE_STATE_EXT) {
                if (!ht_has_ds_info) {
                    // XR_EXT_hand_tracking_data_source spec: tracker MUST have been created with
                    // XrHandTrackingDataSourceInfoEXT before querying XrHandTrackingDataSourceStateEXT.
                    for (auto it = unlinked_nodes.rbegin(); it != unlinked_nodes.rend(); ++it) {
                        it->node->next = it->prev->next;
                        it->prev->next = it->node;
                    }
                    return XR_ERROR_VALIDATION_FAILURE;
                }
                unlinked_nodes.push_back({prev, cur});
                ds_nodes.push_back(reinterpret_cast<XrHandTrackingDataSourceStateEXT*>(cur));
                prev->next = cur->next;
                cur = cur->next;
            } else if (fb_mesh_synth && cur->type == XR_TYPE_HAND_TRACKING_SCALE_FB) {
                unlinked_nodes.push_back({prev, cur});
                scale_nodes.push_back(reinterpret_cast<XrHandTrackingScaleFB*>(cur));
                prev->next = cur->next;
                cur = cur->next;
            } else {
                prev = cur;
                cur = cur->next;
            }
        }
    }

    const XrResult res = pfn_locate_ht(handTracker, locateInfo, locations);

    // Always restore caller's next chain in reverse order before returning.
    for (auto it = unlinked_nodes.rbegin(); it != unlinked_nodes.rend(); ++it) {
        it->node->next = it->prev->next;
        it->prev->next = it->node;
    }

    if (!XR_SUCCEEDED(res) || !locations) {
        return res;
    }

    // Re-assert SetAppHandTrackingEnabled(TRUE) if PICO OS switched Hand -> Controller mode mid-session
    // while simultaneous tracking is resumed (prevents PICO from stopping background hand tracking on pickup).
    if (!native_passthrough && sim_resumed && pfn_set_app_ht && pfn_get_active) {
        int32_t active_type = 0;
        if (XR_SUCCEEDED(pfn_get_active(inst_handle, &active_type))) {
            const int64_t now_ms = monotonic_now_ms();
            bool need_reassert = false;
            {
                std::lock_guard<std::mutex> lk(G().mu);
                auto sit = G().sessions.find(session);
                if (sit != G().sessions.end() && sit->second.obj_id == session_obj_id &&
                    !sit->second.retiring && sit->second.simultaneous_resumed) {
                    const bool transitioned_to_ctrl =
                        (active_type == 1 && sit->second.last_observed_input_type == 2);
                    const bool ctrl_inactive_retry =
                        (active_type == 1 && locations->isActive == XR_FALSE &&
                         (now_ms - sit->second.last_reassert_ms >= 2500));
                    sit->second.last_observed_input_type = active_type;
                    if (transitioned_to_ctrl || ctrl_inactive_retry) {
                        sit->second.last_reassert_ms = now_ms;
                        need_reassert = true;
                    }
                }
            }
            if (need_reassert) {
                std::lock_guard<std::mutex> slk(G().ht_switch_mu);
                bool still_resumed = false;
                {
                    std::lock_guard<std::mutex> lk(G().mu);
                    auto sit = G().sessions.find(session);
                    still_resumed = (sit != G().sessions.end() && sit->second.obj_id == session_obj_id &&
                                     !sit->second.retiring && sit->second.simultaneous_resumed);
                }
                if (still_resumed) {
                    pfn_set_app_ht(inst_handle, XR_TRUE);
                    MM_LOGI("xrLocateHandJointsEXT: re-asserted multimodal hand tracking in controller mode");
                }
            }
        }
    }

    // 1. Multimodal held-controller suppression (runs only when simultaneous tracking is resumed).
    bool suppressed_this_call = false;
    if (!native_passthrough && sim_resumed && locateInfo && (side == 0 || side == 1)) {
        const SuppressConfig scfg = get_suppress_config();
        if (!scfg.enabled || leases.list.empty() || !pfn_locate_space) {
            if (prev_suppressed) {
                std::lock_guard<std::mutex> lk(G().mu);
                auto sit = G().sessions.find(session);
                if (sit != G().sessions.end() &&
                    sit->second.obj_id == session_obj_id &&
                    !sit->second.retiring &&
                    sit->second.suppress_gen == snap_suppress_gen) {
                    sit->second.held_suppressed[side] = false;
                }
            }
        } else if (locations->isActive == XR_TRUE) {
            std::stable_sort(leases.list.begin(), leases.list.end(),
                             [](const LeasedSpace& a, const LeasedSpace& b) { return a.priority > b.priority; });

            bool got_ctrl_pos = false;
            XrVector3f ctrl_origin{0.0f, 0.0f, 0.0f};
            const XrFlags64 req_ctrl_flags = XR_SPACE_LOCATION_POSITION_VALID_BIT | XR_SPACE_LOCATION_POSITION_TRACKED_BIT;
            for (const auto& cand : leases.list) {
                XrSpaceLocation ctrl_loc{};
                ctrl_loc.type = XR_TYPE_SPACE_LOCATION;
                ctrl_loc.next = nullptr;
                const XrResult cres = pfn_locate_space(cand.space, locateInfo->baseSpace, locateInfo->time, &ctrl_loc);
                if (XR_SUCCEEDED(cres) &&
                    (ctrl_loc.locationFlags & req_ctrl_flags) == req_ctrl_flags &&
                    vec3_finite(ctrl_loc.pose.position) &&
                    recover_action_origin(ctrl_loc.pose, ctrl_loc.locationFlags, cand.pose_in_action_space, ctrl_origin)) {
                    got_ctrl_pos = true;
                    break;
                }
            }

            bool new_suppressed = false;
            if (got_ctrl_pos &&
                locations->jointLocations != nullptr &&
                locations->jointCount > XR_HAND_JOINT_WRIST_EXT) {
                float min_d = 1e9f;
                const uint32_t check_joints[2] = {XR_HAND_JOINT_PALM_EXT, XR_HAND_JOINT_WRIST_EXT};
                for (uint32_t j : check_joints) {
                    const auto& jl = locations->jointLocations[j];
                    if ((jl.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT) && vec3_finite(jl.pose.position)) {
                        min_d = std::min(min_d, vec3_dist(jl.pose.position, ctrl_origin));
                    }
                }
                if (min_d < 1e8f) {
                    if (!prev_suppressed) {
                        new_suppressed = (min_d < scfg.on_m);
                    } else {
                        new_suppressed = (min_d <= scfg.off_m);
                    }
                }
            }

            // Fence against pause/resume/destroy that occurred while locate was in flight.
            bool still_valid_gen = false;
            bool state_changed = false;
            {
                std::lock_guard<std::mutex> lk(G().mu);
                auto sit = G().sessions.find(session);
                if (sit != G().sessions.end() &&
                    sit->second.obj_id == session_obj_id &&
                    !sit->second.retiring &&
                    sit->second.simultaneous_resumed &&
                    sit->second.suppress_gen == snap_suppress_gen) {
                    still_valid_gen = true;
                    if (sit->second.held_suppressed[side] != new_suppressed) {
                        sit->second.held_suppressed[side] = new_suppressed;
                        state_changed = true;
                    }
                }
            }
            if (still_valid_gen) {
                if (state_changed) {
                    MM_LOGI("Multimodal held-controller suppression side=%s -> %s",
                            side == 0 ? "LEFT" : "RIGHT", new_suppressed ? "SUPPRESSED" : "ACTIVE");
                }
                if (new_suppressed) {
                    suppressed_this_call = true;
                    locations->isActive = XR_FALSE;
                    if (locations->jointLocations) {
                        for (uint32_t j = 0; j < locations->jointCount; ++j) {
                            locations->jointLocations[j].locationFlags = 0;
                        }
                    }
                    for (auto* node = reinterpret_cast<XrBaseOutStructure*>(locations->next);
                         node != nullptr;
                         node = node->next) {
                        if (node->type == XR_TYPE_HAND_JOINT_VELOCITIES_EXT) {
                            auto* vel = reinterpret_cast<XrHandJointVelocitiesEXT*>(node);
                            if (vel->jointVelocities) {
                                for (uint32_t j = 0; j < vel->jointCount; ++j) {
                                    vel->jointVelocities[j].velocityFlags = 0;
                                }
                            }
                        } else if (node->type == XR_TYPE_HAND_TRACKING_AIM_STATE_FB) {
                            auto* aim = reinterpret_cast<XrHandTrackingAimStateFB*>(node);
                            aim->status = 0;
                            aim->pinchStrengthIndex = 0.0f;
                            aim->pinchStrengthMiddle = 0.0f;
                            aim->pinchStrengthRing = 0.0f;
                            aim->pinchStrengthLittle = 0.0f;
                        }
                    }
                }
            }
        }
    }

    // 2. Populate XR_EXT_hand_tracking_data_source output state:
    //    Per spec, isActive reflects whether the optical UNOBSTRUCTED data source device is active
    //    (even when a hand temporarily leaves camera FOV), while dropping to XR_FALSE when the
    //    hand is suppressed by a held controller or controller-only mode is active without simultaneous HT.
    if (ds_synth && !ds_nodes.empty()) {
        bool ds_active = false;
        if (locations->isActive == XR_TRUE) {
            ds_active = true;
        } else if (!suppressed_this_call) {
            if (sim_resumed) {
                ds_active = true;
            } else if (pfn_get_active) {
                int32_t active_type = 0;
                const XrResult r_at = pfn_get_active(inst_handle, &active_type);
                ds_active = (XR_SUCCEEDED(r_at) && active_type == 2);
            } else {
                // Without XR_PICO_android_controller_function_ext_enable (e.g. app did not enable
                // simultaneous multimodal), fall back to live optical Quest engine active state
                // when a hand temporarily leaves camera FOV.
                ds_active = read_mg_snapshot().engine_active;
            }
        }
        for (XrHandTrackingDataSourceStateEXT* ds : ds_nodes) {
            ds->isActive = ds_active ? XR_TRUE : XR_FALSE;
            ds->dataSource = XR_HAND_TRACKING_DATA_SOURCE_UNOBSTRUCTED_EXT;
        }
    }

    // 2b. Populate XR_FB_hand_tracking_mesh scale output state (XrHandTrackingScaleFB).
    if (fb_mesh_synth && !scale_nodes.empty()) {
        for (XrHandTrackingScaleFB* sc : scale_nodes) {
            sc->sensorOutput = 1.0f;
            if (sc->overrideHandScale != XR_FALSE &&
                std::isfinite(sc->overrideValueInput) &&
                sc->overrideValueInput > 0.0f) {
                sc->currentOutput = sc->overrideValueInput;
            } else {
                sc->currentOutput = 1.0f;
            }
        }
    }

    // 3. Normalize XR_FB_hand_tracking_aim ONLY when the instance explicitly enabled XR_FB_hand_tracking_aim.
    //    CRITICAL: com.picoxr.xrshell chains XrHandTrackingAimStateFB WITHOUT enabling the extension and relies
    //    on PICO private status bits (0x200..0x1000); skipping this block when !fb_aim_synth preserves XRShell.
    if (fb_aim_synth) {
        auto clamp01 = [](float v) -> float {
            if (!std::isfinite(v) || v <= 0.0f) return 0.0f;
            return (v >= 1.0f) ? 1.0f : v;
        };
        for (auto* node = reinterpret_cast<XrBaseOutStructure*>(locations->next);
             node != nullptr;
             node = node->next) {
            if (node->type != XR_TYPE_HAND_TRACKING_AIM_STATE_FB) continue;
            auto* aim = reinterpret_cast<XrHandTrackingAimStateFB*>(node);
            if (locations->isActive != XR_TRUE) {
                aim->status = 0;
                aim->pinchStrengthIndex = 0.0f;
                aim->pinchStrengthMiddle = 0.0f;
                aim->pinchStrengthRing = 0.0f;
                aim->pinchStrengthLittle = 0.0f;
                std::lock_guard<std::mutex> lk(G().mu);
                auto hit = G().hand_trackers.find(handTracker);
                if (hit != G().hand_trackers.end() && hit->second.obj_id == ht_obj_id) {
                    for (int f = 0; f < 4; ++f) hit->second.fallback_pinch[f] = false;
                }
                continue;
            }

            const XrFlags64 raw = aim->status;
            XrFlags64 out = (raw & XR_HAND_TRACKING_AIM_SPEC_MASK_FB) | XR_HAND_TRACKING_AIM_COMPUTED_BIT_FB;
            // Map PICO libpxrinputmanager.so private status bits -> standard XR_FB_hand_tracking_aim bits.
            if (raw & 0x0200ULL) out |= XR_HAND_TRACKING_AIM_INDEX_PINCHING_BIT_FB;
            if (raw & 0x0400ULL) out |= XR_HAND_TRACKING_AIM_SYSTEM_GESTURE_BIT_FB;

            // Determine dominant hand consistently: respect explicit sysprop/override or runtime bit first,
            // defaulting to right hand (1) only when neither specifies left (0), never marking both hands dominant.
            int dominant_side = get_configured_dominant_side();
            if (dominant_side < 0) {
                std::lock_guard<std::mutex> lk(G().mu);
                auto iit = G().instances.find(inst_handle);
                if (iit != G().instances.end()) {
                    if ((raw & XR_HAND_TRACKING_AIM_DOMINANT_HAND_BIT_FB) != 0 && (side == 0 || side == 1)) {
                        iit->second.runtime_dominant_side = side;
                    }
                    dominant_side = iit->second.runtime_dominant_side;
                }
            }
            if (dominant_side < 0) {
                dominant_side = 1; // Right hand default when PICO OS does not expose handedness
            }
            if (side == dominant_side) {
                out |= XR_HAND_TRACKING_AIM_DOMINANT_HAND_BIT_FB;
            } else {
                out &= ~XR_HAND_TRACKING_AIM_DOMINANT_HAND_BIT_FB;
            }

            float ps[4] = {
                clamp01(aim->pinchStrengthIndex),
                clamp01(aim->pinchStrengthMiddle),
                clamp01(aim->pinchStrengthRing),
                clamp01(aim->pinchStrengthLittle),
            };

            // Geometric fallback ONLY when Stock PICO engine is active (Quest engine populates
            // HandState::Pinches & PinchStrength directly, and may intentionally suppress index
            // pinch during Quest-style system menu gestures without wanting geometric resurrection).
            const bool all_strengths_zero =
                (ps[0] == 0.0f && ps[1] == 0.0f && ps[2] == 0.0f && ps[3] == 0.0f);
            const bool run_stock_fallback = all_strengths_zero && !read_mg_snapshot().engine_active;
            if (!run_stock_fallback) {
                std::lock_guard<std::mutex> lk(G().mu);
                auto hit = G().hand_trackers.find(handTracker);
                if (hit != G().hand_trackers.end() && hit->second.obj_id == ht_obj_id) {
                    for (int f = 0; f < 4; ++f) hit->second.fallback_pinch[f] = false;
                }
            }
            if (run_stock_fallback &&
                locations->jointLocations != nullptr &&
                locations->jointCount >= XR_HAND_JOINT_COUNT_EXT) {
                // On Stock engine with Quest-style menu gesture active, menu_gesture_gate.h clears
                // HandState::Status kInputStateValid (mapped to raw 0x0200) on the dominant hand
                // during suppressed menu/closed-hand pinches; do not geometrically resurrect index pinch.
                const bool suppress_dom_index_fallback =
                    is_quest_menu_gesture_active() && (side == dominant_side) && ((raw & 0x0200ULL) == 0);
                const auto& j_thumb = locations->jointLocations[XR_HAND_JOINT_THUMB_TIP_EXT];
                if ((j_thumb.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT) &&
                    vec3_finite(j_thumb.pose.position)) {
                    float scale = 1.0f;
                    const auto& j_wrist = locations->jointLocations[XR_HAND_JOINT_WRIST_EXT];
                    const auto& j_mprox = locations->jointLocations[XR_HAND_JOINT_MIDDLE_PROXIMAL_EXT];
                    if ((j_wrist.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT) &&
                        (j_mprox.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT) &&
                        vec3_finite(j_wrist.pose.position) && vec3_finite(j_mprox.pose.position)) {
                        const float d_wm = vec3_dist(j_wrist.pose.position, j_mprox.pose.position);
                        if (std::isfinite(d_wm) && d_wm > 0.04f) {
                            scale = std::clamp(d_wm / 0.088f, 0.65f, 1.35f);
                        }
                    }
                    static constexpr uint32_t kTipIdx[4] = {
                        XR_HAND_JOINT_INDEX_TIP_EXT,
                        XR_HAND_JOINT_MIDDLE_TIP_EXT,
                        XR_HAND_JOINT_RING_TIP_EXT,
                        XR_HAND_JOINT_LITTLE_TIP_EXT,
                    };
                    static constexpr XrFlags64 kPinchBits[4] = {
                        XR_HAND_TRACKING_AIM_INDEX_PINCHING_BIT_FB,
                        XR_HAND_TRACKING_AIM_MIDDLE_PINCHING_BIT_FB,
                        XR_HAND_TRACKING_AIM_RING_PINCHING_BIT_FB,
                        XR_HAND_TRACKING_AIM_LITTLE_PINCHING_BIT_FB,
                    };
                    bool fb_pinch[4] = {false, false, false, false};
                    {
                        std::lock_guard<std::mutex> lk(G().mu);
                        auto hit = G().hand_trackers.find(handTracker);
                        if (hit != G().hand_trackers.end() && hit->second.obj_id == ht_obj_id) {
                            for (int f = 0; f < 4; ++f) fb_pinch[f] = hit->second.fallback_pinch[f];
                        }
                    }
                    for (int f = 0; f < 4; ++f) {
                        if (f == 0 && suppress_dom_index_fallback) {
                            ps[0] = 0.0f;
                            fb_pinch[0] = false;
                            continue;
                        }
                        const auto& j_tip = locations->jointLocations[kTipIdx[f]];
                        if ((j_tip.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT) &&
                            vec3_finite(j_tip.pose.position)) {
                            const float d_norm = vec3_dist(j_thumb.pose.position, j_tip.pose.position) / scale;
                            if (std::isfinite(d_norm)) {
                                ps[f] = clamp01((0.045f - d_norm) / 0.030f);
                                if (!fb_pinch[f] && d_norm < 0.020f) fb_pinch[f] = true;
                                else if (fb_pinch[f] && d_norm > 0.032f) fb_pinch[f] = false;
                            } else {
                                fb_pinch[f] = false;
                            }
                        } else {
                            fb_pinch[f] = false;
                        }
                        if (fb_pinch[f]) out |= kPinchBits[f];
                    }
                    {
                        std::lock_guard<std::mutex> lk(G().mu);
                        auto hit = G().hand_trackers.find(handTracker);
                        if (hit != G().hand_trackers.end() && hit->second.obj_id == ht_obj_id) {
                            for (int f = 0; f < 4; ++f) hit->second.fallback_pinch[f] = fb_pinch[f];
                        }
                    }
                }
            }

            if (side != dominant_side &&
                (out & XR_HAND_TRACKING_AIM_SYSTEM_GESTURE_BIT_FB) &&
                (out & XR_HAND_TRACKING_AIM_INDEX_PINCHING_BIT_FB)) {
                out |= XR_HAND_TRACKING_AIM_MENU_PRESSED_BIT_FB;
            }

            aim->status = out & XR_HAND_TRACKING_AIM_SPEC_MASK_FB;
            aim->pinchStrengthIndex = ps[0];
            aim->pinchStrengthMiddle = ps[1];
            aim->pinchStrengthRing = ps[2];
            aim->pinchStrengthLittle = ps[3];
        }
    }
    return res;
}

XRAPI_ATTR XrResult XRAPI_CALL mm_xrGetHandMeshFB(
    XrHandTrackerEXT      handTracker,
    XrHandTrackingMeshFB* mesh) {
    if (!mesh || mesh->type != XR_TYPE_HAND_TRACKING_MESH_FB) {
        return XR_ERROR_VALIDATION_FAILURE;
    }

    int side = -1;
    bool fb_mesh_enabled = false;
    bool native_pt = false;
    PFN_xrGetHandMeshFB pfn_native = nullptr;
    {
        std::lock_guard<std::mutex> lk(G().mu);
        auto hit = G().hand_trackers.find(handTracker);
        if (hit == G().hand_trackers.end() || hit->second.retiring) {
            return XR_ERROR_HANDLE_INVALID;
        }
        side = hit->second.side;
        auto iit = G().instances.find(hit->second.instance);
        if (iit == G().instances.end()) {
            return XR_ERROR_HANDLE_INVALID;
        }
        fb_mesh_enabled = iit->second.fb_mesh_enabled;
        native_pt = iit->second.native_fb_mesh_passthrough;
        pfn_native = iit->second.pfn_native_get_hand_mesh;
    }

    if (!fb_mesh_enabled) {
        return XR_ERROR_FUNCTION_UNSUPPORTED;
    }
    if (native_pt) {
        if (!pfn_native) return XR_ERROR_FUNCTION_UNSUPPORTED;
        return pfn_native(handTracker, mesh);
    }
    if (side != 0 && side != 1) {
        return XR_ERROR_HANDLE_INVALID;
    }

    const std::shared_ptr<const HandMeshSet> set = get_cached_hand_mesh_set(get_mesh_apk_path());
    if (!set || !set->loaded || !set->hand[side].valid()) {
        return XR_ERROR_RUNTIME_FAILURE;
    }
    const HandMeshData& hm = set->hand[side];

    const uint32_t jc = static_cast<uint32_t>(hm.joint_bind_poses.size());
    const uint32_t vc = static_cast<uint32_t>(hm.vertex_positions.size());
    const uint32_t ic = static_cast<uint32_t>(hm.indices.size());

    mesh->jointCountOutput = jc;
    mesh->vertexCountOutput = vc;
    mesh->indexCountOutput = ic;

    // Validate all three two-call groups atomically before copying any data.
    if (mesh->jointCapacityInput != 0) {
        if (mesh->jointCapacityInput < jc) return XR_ERROR_SIZE_INSUFFICIENT;
        if (!mesh->jointBindPoses || !mesh->jointRadii || !mesh->jointParents) {
            return XR_ERROR_VALIDATION_FAILURE;
        }
    }
    if (mesh->vertexCapacityInput != 0) {
        if (mesh->vertexCapacityInput < vc) return XR_ERROR_SIZE_INSUFFICIENT;
        if (!mesh->vertexPositions || !mesh->vertexNormals || !mesh->vertexUVs ||
            !mesh->vertexBlendIndices || !mesh->vertexBlendWeights) {
            return XR_ERROR_VALIDATION_FAILURE;
        }
    }
    if (mesh->indexCapacityInput != 0) {
        if (mesh->indexCapacityInput < ic) return XR_ERROR_SIZE_INSUFFICIENT;
        if (!mesh->indices) {
            return XR_ERROR_VALIDATION_FAILURE;
        }
    }

    if (mesh->jointCapacityInput != 0) {
        std::memcpy(mesh->jointBindPoses, hm.joint_bind_poses.data(), jc * sizeof(XrPosef));
        std::memcpy(mesh->jointRadii, hm.joint_radii.data(), jc * sizeof(float));
        std::memcpy(mesh->jointParents, hm.joint_parents.data(), jc * sizeof(XrHandJointEXT));
    }
    if (mesh->vertexCapacityInput != 0) {
        std::memcpy(mesh->vertexPositions, hm.vertex_positions.data(), vc * sizeof(XrVector3f));
        std::memcpy(mesh->vertexNormals, hm.vertex_normals.data(), vc * sizeof(XrVector3f));
        std::memcpy(mesh->vertexUVs, hm.vertex_uvs.data(), vc * sizeof(XrVector2f));
        std::memcpy(mesh->vertexBlendIndices, hm.vertex_blend_indices.data(), vc * sizeof(XrVector4sFB));
        std::memcpy(mesh->vertexBlendWeights, hm.vertex_blend_weights.data(), vc * sizeof(XrVector4f));
    }
    if (mesh->indexCapacityInput != 0) {
        std::memcpy(mesh->indices, hm.indices.data(), ic * sizeof(int16_t));
    }

    MM_LOGI("xrGetHandMeshFB: side=%s cap=%u/%u/%u out=%u/%u/%u -> OK",
            side == 0 ? "L" : "R",
            mesh->jointCapacityInput, mesh->vertexCapacityInput, mesh->indexCapacityInput,
            jc, vc, ic);
    return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL mm_xrResumeSimultaneousHandsAndControllersTrackingMETA(
    XrSession                                                      session,
    const XrSimultaneousHandsAndControllersTrackingResumeInfoMETA* resumeInfo) {
    if (!resumeInfo || resumeInfo->type != XR_TYPE_SIMULTANEOUS_HANDS_AND_CONTROLLERS_TRACKING_RESUME_INFO_META) {
        return XR_ERROR_VALIDATION_FAILURE;
    }

    std::lock_guard<std::mutex> slk(G().ht_switch_mu);

    XrInstance inst = XR_NULL_HANDLE;
    PFN_xrResumeSimultaneousHandsAndControllersTrackingMETA pfn_native = nullptr;
    PFN_xrSetAppHandTrackingEnabledPico pfn_set_app_ht = nullptr;
    {
        std::lock_guard<std::mutex> lk(G().mu);
        auto sit = G().sessions.find(session);
        if (sit == G().sessions.end() || sit->second.retiring) {
            return XR_ERROR_HANDLE_INVALID;
        }
        inst = sit->second.instance;
        auto iit = G().instances.find(inst);
        if (iit == G().instances.end()) {
            return XR_ERROR_HANDLE_INVALID;
        }
        if (!iit->second.multimodal_enabled) {
            return XR_ERROR_FUNCTION_UNSUPPORTED;
        }
        if (iit->second.native_meta_passthrough) {
            pfn_native = iit->second.pfn_native_resume_mm;
            if (!pfn_native) return XR_ERROR_FUNCTION_UNSUPPORTED;
        } else {
            if (!iit->second.multimodal_supported || !iit->second.pfn_set_app_ht) {
                return XR_ERROR_FEATURE_UNSUPPORTED;
            }
            if (sit->second.simultaneous_resumed) {
                return XR_SUCCESS;
            }
            pfn_set_app_ht = iit->second.pfn_set_app_ht;
        }
    }

    if (pfn_native) {
        return pfn_native(session, resumeInfo);
    }

    const XrResult r = pfn_set_app_ht(inst, XR_TRUE);
    if (!XR_SUCCEEDED(r)) {
        MM_LOGE("xrResumeSimultaneousHandsAndControllersTrackingMETA: SetAppHandTrackingEnabled(TRUE) failed (%d)", r);
        return XR_ERROR_RUNTIME_FAILURE;
    }

    {
        std::lock_guard<std::mutex> lk(G().mu);
        auto sit = G().sessions.find(session);
        if (sit != G().sessions.end() && !sit->second.retiring && !sit->second.simultaneous_resumed) {
            sit->second.simultaneous_resumed = true;
            ++sit->second.suppress_gen;
            sit->second.held_suppressed[0] = false;
            sit->second.held_suppressed[1] = false;
            ++G().active_simultaneous_count;
        }
    }
    MM_LOGI("xrResumeSimultaneousHandsAndControllersTrackingMETA: RESUMED (session=0x%llx)",
            static_cast<unsigned long long>(session));
    return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL mm_xrPauseSimultaneousHandsAndControllersTrackingMETA(
    XrSession                                                     session,
    const XrSimultaneousHandsAndControllersTrackingPauseInfoMETA* pauseInfo) {
    if (!pauseInfo || pauseInfo->type != XR_TYPE_SIMULTANEOUS_HANDS_AND_CONTROLLERS_TRACKING_PAUSE_INFO_META) {
        return XR_ERROR_VALIDATION_FAILURE;
    }

    std::lock_guard<std::mutex> slk(G().ht_switch_mu);

    XrInstance inst = XR_NULL_HANDLE;
    PFN_xrPauseSimultaneousHandsAndControllersTrackingMETA pfn_native = nullptr;
    PFN_xrSetAppHandTrackingEnabledPico pfn_set_app_ht = nullptr;
    PFN_xrGetActiveInputDeviceTypePico pfn_get_active = nullptr;
    bool will_drop_to_zero = false;
    {
        std::lock_guard<std::mutex> lk(G().mu);
        auto sit = G().sessions.find(session);
        if (sit == G().sessions.end() || sit->second.retiring) {
            return XR_ERROR_HANDLE_INVALID;
        }
        inst = sit->second.instance;
        auto iit = G().instances.find(inst);
        if (iit == G().instances.end()) {
            return XR_ERROR_HANDLE_INVALID;
        }
        if (!iit->second.multimodal_enabled) {
            return XR_ERROR_FUNCTION_UNSUPPORTED;
        }
        if (iit->second.native_meta_passthrough) {
            pfn_native = iit->second.pfn_native_pause_mm;
            if (!pfn_native) return XR_ERROR_FUNCTION_UNSUPPORTED;
        } else {
            if (!iit->second.multimodal_supported) {
                return XR_ERROR_FEATURE_UNSUPPORTED;
            }
            if (!sit->second.simultaneous_resumed) {
                return XR_SUCCESS;
            }
            will_drop_to_zero = (G().active_simultaneous_count <= 1);
            pfn_set_app_ht = iit->second.pfn_set_app_ht;
            pfn_get_active = iit->second.pfn_get_active_input;
        }
    }

    if (pfn_native) {
        return pfn_native(session, pauseInfo);
    }

    bool stopped_hw = false;
    if (will_drop_to_zero && pfn_set_app_ht && is_controller_primary_input(inst, pfn_get_active)) {
        const XrResult r = pfn_set_app_ht(inst, XR_FALSE);
        if (!XR_SUCCEEDED(r)) {
            MM_LOGE("xrPauseSimultaneousHandsAndControllersTrackingMETA: SetAppHandTrackingEnabled(FALSE) failed (%d)", r);
            return XR_ERROR_RUNTIME_FAILURE;
        }
        stopped_hw = true;
    }

    {
        std::lock_guard<std::mutex> lk(G().mu);
        auto sit = G().sessions.find(session);
        if (sit != G().sessions.end() && sit->second.simultaneous_resumed) {
            sit->second.simultaneous_resumed = false;
            ++sit->second.suppress_gen;
            sit->second.held_suppressed[0] = false;
            sit->second.held_suppressed[1] = false;
            if (G().active_simultaneous_count > 0) {
                --G().active_simultaneous_count;
            }
        }
    }

    if (stopped_hw) {
        MM_LOGI("xrPauseSimultaneousHandsAndControllersTrackingMETA: PAUSED & stopped controller-mode hand tracking");
    } else {
        MM_LOGI("xrPauseSimultaneousHandsAndControllersTrackingMETA: PAUSED (primary hand tracking preserved or refcount > 0)");
    }
    return XR_SUCCESS;
}

} // namespace

void set_real_gipa(PFN_xrGetInstanceProcAddr real_gipa) {
    std::lock_guard<std::mutex> lk(G().mu);
    G().real_gipa = real_gipa;
}

void reset_layer_state_for_test() {
    std::lock_guard<std::mutex> slk(G().ht_switch_mu);
    std::lock_guard<std::mutex> lk(G().mu);
    G().real_gipa = nullptr;
    G().next_obj_id = 1;
    G().active_simultaneous_count = 0;
    G().instances.clear();
    G().sessions.clear();
    G().spaces.clear();
    G().action_sets.clear();
    G().actions.clear();
    G().hand_trackers.clear();
    G().test_cfg = {};
    reset_cached_hand_meshes_for_test();
}

void set_test_config_overrides(const TestConfigOverrides& cfg) {
    std::lock_guard<std::mutex> lk(G().mu);
    G().test_cfg = cfg;
    reset_cached_hand_meshes_for_test();
}

XRAPI_ATTR XrResult XRAPI_CALL mm_xrGetInstanceProcAddr(
    XrInstance          instance,
    const char*         name,
    PFN_xrVoidFunction* function) {
    if (!function) {
        return XR_ERROR_VALIDATION_FAILURE;
    }
    *function = nullptr;
    if (!name) {
        return XR_ERROR_VALIDATION_FAILURE;
    }

    if (std::strcmp(name, "xrGetInstanceProcAddr") == 0) {
        *function = reinterpret_cast<PFN_xrVoidFunction>(&mm_xrGetInstanceProcAddr);
        return XR_SUCCESS;
    }
    if (std::strcmp(name, "xrEnumerateInstanceExtensionProperties") == 0) {
        *function = reinterpret_cast<PFN_xrVoidFunction>(&mm_xrEnumerateInstanceExtensionProperties);
        return XR_SUCCESS;
    }
    if (std::strcmp(name, "xrCreateInstance") == 0) {
        *function = reinterpret_cast<PFN_xrVoidFunction>(&mm_xrCreateInstance);
        return XR_SUCCESS;
    }

    if (std::strcmp(name, "xrResumeSimultaneousHandsAndControllersTrackingMETA") == 0 ||
        std::strcmp(name, "xrPauseSimultaneousHandsAndControllersTrackingMETA") == 0) {
        if (instance == XR_NULL_HANDLE) {
            return XR_ERROR_HANDLE_INVALID;
        }
        bool mm_enabled = false;
        bool native_pt = false;
        PFN_xrVoidFunction native_fn = nullptr;
        {
            std::lock_guard<std::mutex> lk(G().mu);
            auto it = G().instances.find(instance);
            if (it == G().instances.end()) {
                return XR_ERROR_HANDLE_INVALID;
            }
            mm_enabled = it->second.multimodal_enabled;
            native_pt = it->second.native_meta_passthrough;
            if (native_pt) {
                native_fn = (std::strcmp(name, "xrResumeSimultaneousHandsAndControllersTrackingMETA") == 0)
                    ? reinterpret_cast<PFN_xrVoidFunction>(it->second.pfn_native_resume_mm)
                    : reinterpret_cast<PFN_xrVoidFunction>(it->second.pfn_native_pause_mm);
            }
        }
        if (!mm_enabled) {
            return XR_ERROR_FUNCTION_UNSUPPORTED;
        }
        if (native_pt) {
            if (!native_fn) return XR_ERROR_FUNCTION_UNSUPPORTED;
            *function = native_fn;
            return XR_SUCCESS;
        }
        if (std::strcmp(name, "xrResumeSimultaneousHandsAndControllersTrackingMETA") == 0) {
            *function = reinterpret_cast<PFN_xrVoidFunction>(&mm_xrResumeSimultaneousHandsAndControllersTrackingMETA);
        } else {
            *function = reinterpret_cast<PFN_xrVoidFunction>(&mm_xrPauseSimultaneousHandsAndControllersTrackingMETA);
        }
        return XR_SUCCESS;
    }

    if (std::strcmp(name, "xrGetHandMeshFB") == 0) {
        if (instance == XR_NULL_HANDLE) {
            return XR_ERROR_HANDLE_INVALID;
        }
        bool mesh_enabled = false;
        bool native_pt = false;
        PFN_xrVoidFunction native_fn = nullptr;
        {
            std::lock_guard<std::mutex> lk(G().mu);
            auto it = G().instances.find(instance);
            if (it == G().instances.end()) {
                return XR_ERROR_HANDLE_INVALID;
            }
            mesh_enabled = it->second.fb_mesh_enabled;
            native_pt = it->second.native_fb_mesh_passthrough;
            if (native_pt) {
                native_fn = reinterpret_cast<PFN_xrVoidFunction>(it->second.pfn_native_get_hand_mesh);
            }
        }
        if (!mesh_enabled) {
            return XR_ERROR_FUNCTION_UNSUPPORTED;
        }
        if (native_pt) {
            if (!native_fn) return XR_ERROR_FUNCTION_UNSUPPORTED;
            *function = native_fn;
            return XR_SUCCESS;
        }
        *function = reinterpret_cast<PFN_xrVoidFunction>(&mm_xrGetHandMeshFB);
        return XR_SUCCESS;
    }

    if (instance != XR_NULL_HANDLE &&
        (std::strcmp(name, "xrSetAppHandTrackingEnabledPico") == 0 ||
         std::strcmp(name, "xrGetActiveInputDeviceTypePico") == 0)) {
        bool allow_private = true;
        {
            std::lock_guard<std::mutex> lk(G().mu);
            auto it = G().instances.find(instance);
            if (it != G().instances.end() && it->second.multimodal_enabled &&
                !it->second.native_meta_passthrough && !it->second.app_requested_pico_ctrl_ext) {
                allow_private = false;
            }
        }
        if (!allow_private) {
            return XR_ERROR_FUNCTION_UNSUPPORTED;
        }
    }

    PFN_xrGetInstanceProcAddr gipa = nullptr;
    {
        std::lock_guard<std::mutex> lk(G().mu);
        gipa = G().real_gipa;
    }
    if (!gipa) {
        return XR_ERROR_RUNTIME_FAILURE;
    }

    PFN_xrVoidFunction real_fn = nullptr;
    const XrResult r = gipa(instance, name, &real_fn);
    if (!XR_SUCCEEDED(r) || real_fn == nullptr) {
        return r;
    }

    if (instance != XR_NULL_HANDLE) {
        if (std::strcmp(name, "xrDestroyInstance") == 0) {
            *function = reinterpret_cast<PFN_xrVoidFunction>(&mm_xrDestroyInstance);
            return XR_SUCCESS;
        }
        if (std::strcmp(name, "xrGetSystemProperties") == 0) {
            *function = reinterpret_cast<PFN_xrVoidFunction>(&mm_xrGetSystemProperties);
            return XR_SUCCESS;
        }
        if (std::strcmp(name, "xrCreateSession") == 0) {
            *function = reinterpret_cast<PFN_xrVoidFunction>(&mm_xrCreateSession);
            return XR_SUCCESS;
        }
        if (std::strcmp(name, "xrDestroySession") == 0) {
            *function = reinterpret_cast<PFN_xrVoidFunction>(&mm_xrDestroySession);
            return XR_SUCCESS;
        }
        if (std::strcmp(name, "xrPollEvent") == 0) {
            *function = reinterpret_cast<PFN_xrVoidFunction>(&mm_xrPollEvent);
            return XR_SUCCESS;
        }
        if (std::strcmp(name, "xrCreateActionSet") == 0) {
            *function = reinterpret_cast<PFN_xrVoidFunction>(&mm_xrCreateActionSet);
            return XR_SUCCESS;
        }
        if (std::strcmp(name, "xrDestroyActionSet") == 0) {
            *function = reinterpret_cast<PFN_xrVoidFunction>(&mm_xrDestroyActionSet);
            return XR_SUCCESS;
        }
        if (std::strcmp(name, "xrCreateAction") == 0) {
            *function = reinterpret_cast<PFN_xrVoidFunction>(&mm_xrCreateAction);
            return XR_SUCCESS;
        }
        if (std::strcmp(name, "xrDestroyAction") == 0) {
            *function = reinterpret_cast<PFN_xrVoidFunction>(&mm_xrDestroyAction);
            return XR_SUCCESS;
        }
        if (std::strcmp(name, "xrSuggestInteractionProfileBindings") == 0) {
            *function = reinterpret_cast<PFN_xrVoidFunction>(&mm_xrSuggestInteractionProfileBindings);
            return XR_SUCCESS;
        }
        if (std::strcmp(name, "xrAttachSessionActionSets") == 0) {
            *function = reinterpret_cast<PFN_xrVoidFunction>(&mm_xrAttachSessionActionSets);
            return XR_SUCCESS;
        }
        if (std::strcmp(name, "xrSyncActions") == 0) {
            *function = reinterpret_cast<PFN_xrVoidFunction>(&mm_xrSyncActions);
            return XR_SUCCESS;
        }
        if (std::strcmp(name, "xrGetActionStateBoolean") == 0) {
            *function = reinterpret_cast<PFN_xrVoidFunction>(&mm_xrGetActionStateBoolean);
            return XR_SUCCESS;
        }
        if (std::strcmp(name, "xrGetActionStateFloat") == 0) {
            *function = reinterpret_cast<PFN_xrVoidFunction>(&mm_xrGetActionStateFloat);
            return XR_SUCCESS;
        }
        if (std::strcmp(name, "xrEnumerateBoundSourcesForAction") == 0) {
            *function = reinterpret_cast<PFN_xrVoidFunction>(&mm_xrEnumerateBoundSourcesForAction);
            return XR_SUCCESS;
        }
        if (std::strcmp(name, "xrGetInputSourceLocalizedName") == 0) {
            *function = reinterpret_cast<PFN_xrVoidFunction>(&mm_xrGetInputSourceLocalizedName);
            return XR_SUCCESS;
        }
        if (std::strcmp(name, "xrCreateReferenceSpace") == 0) {
            *function = reinterpret_cast<PFN_xrVoidFunction>(&mm_xrCreateReferenceSpace);
            return XR_SUCCESS;
        }
        if (std::strcmp(name, "xrCreateActionSpace") == 0) {
            *function = reinterpret_cast<PFN_xrVoidFunction>(&mm_xrCreateActionSpace);
            return XR_SUCCESS;
        }
        if (std::strcmp(name, "xrDestroySpace") == 0) {
            *function = reinterpret_cast<PFN_xrVoidFunction>(&mm_xrDestroySpace);
            return XR_SUCCESS;
        }
        if (std::strcmp(name, "xrCreateHandTrackerEXT") == 0) {
            *function = reinterpret_cast<PFN_xrVoidFunction>(&mm_xrCreateHandTrackerEXT);
            return XR_SUCCESS;
        }
        if (std::strcmp(name, "xrDestroyHandTrackerEXT") == 0) {
            *function = reinterpret_cast<PFN_xrVoidFunction>(&mm_xrDestroyHandTrackerEXT);
            return XR_SUCCESS;
        }
        if (std::strcmp(name, "xrLocateHandJointsEXT") == 0) {
            *function = reinterpret_cast<PFN_xrVoidFunction>(&mm_xrLocateHandJointsEXT);
            return XR_SUCCESS;
        }
    }

    *function = real_fn;
    return XR_SUCCESS;
}

} // namespace pico_mm_xr
