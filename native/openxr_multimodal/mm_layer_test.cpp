#include "mm_layer.h"
#include "openxr_min.h"
#include "xrshell_hand_mesh.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

static_assert(XR_ERROR_FEATURE_UNSUPPORTED == -8, "XR_ERROR_FEATURE_UNSUPPORTED must match Khronos -8");

namespace {

int g_failures = 0;

#define CHECK(cond) do { \
    if (!(cond)) { \
        std::fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, #cond); \
        ++g_failures; \
    } \
} while (0)

// ============================================================================
// Mock PICO OpenXR Runtime
// ============================================================================
struct MockRuntime {
    uint64_t mark_mask = 0;
    int      set_app_ht_calls = 0;
    int      set_app_ht_true_calls = 0;
    int      set_app_ht_false_calls = 0;
    XrBool32 last_app_ht_val = XR_FALSE;
    int32_t  active_input_type = 1; // 1 = controller, 2 = hand
    bool     pico_ext_enabled = false;
    bool     include_native_fb_aim = true;
    bool     saw_unknown_sysprop_struct = false;
    bool     saw_unknown_ht_create_struct = false;
    bool     saw_unknown_locate_struct = false;
    bool     saw_mg_binding_in_runtime = false;
    int      suggest_calls = 0;
    uint32_t last_suggest_count = 0;
    XrResult sync_return = XR_SUCCESS;
    XrBool32 locate_active[2] = {XR_TRUE, XR_TRUE};
    XrPath   current_profile[2] = {10, 10};
    XrFlags64 mock_aim_status = 0x3;
    float    mock_aim_pinch[4] = {0.8f, 0.0f, 0.0f, 0.0f};
    bool     use_custom_joints = false;
    XrVector3f custom_joints[26] = {};
    XrVector3f ctrl_pos[2] = {{0.0f, 0.0f, 0.0f}, {0.5f, 0.0f, 0.0f}};
    XrFlags64  ctrl_flags[2] = {
        XR_SPACE_LOCATION_POSITION_VALID_BIT | XR_SPACE_LOCATION_POSITION_TRACKED_BIT,
        XR_SPACE_LOCATION_POSITION_VALID_BIT | XR_SPACE_LOCATION_POSITION_TRACKED_BIT,
    };
    XrVector3f hand_palm_pos[2] = {{0.02f, 0.0f, 0.0f}, {0.10f, 0.0f, 0.0f}};
    bool     emit_focus_event = false;

    std::unordered_map<XrPath, std::string> paths;
    std::unordered_map<std::string, XrPath> str_to_path;
    std::unordered_map<XrAction, std::vector<XrPath>> action_subactions;
    std::unordered_map<XrAction, std::vector<XrPath>> runtime_bound_sources;
    std::unordered_map<XrAction, XrActionStateBoolean> runtime_bool_state;
    std::unordered_map<XrAction, XrActionStateFloat> runtime_float_state;
    XrSpace  left_ctrl_space = 0;
    XrSpace  right_ctrl_space = 0;
    XrHandTrackerEXT left_ht = 0;
    XrHandTrackerEXT right_ht = 0;
    uint64_t next_handle = 0x1000;
} M;

void register_path(XrPath p, const char* s) {
    M.paths[p] = s;
    M.str_to_path[s] = p;
}

void reset_mock() {
    M = MockRuntime{};
    register_path(1,  "/interaction_profiles/bytedance/pico4_controller");
    register_path(2,  "/user/hand/left/input/grip/pose");
    register_path(3,  "/user/hand/right/input/grip/pose");
    register_path(4,  "/user/hand/left");
    register_path(5,  "/user/hand/right");
    register_path(10, "/interaction_profiles/ext/hand_interaction_ext");
    register_path(11, "/user/hand/left/input/pinch_ext/ready_ext");
    register_path(12, "/user/hand/right/input/pinch_ext/ready_ext");
    register_path(20, "/user/hand/left/input/swipe_left_meta/click");
    register_path(21, "/user/hand/left/input/swipe_right_meta/click");
    register_path(22, "/user/hand/left/input/swipe_forward_meta/click");
    register_path(23, "/user/hand/left/input/swipe_backward_meta/click");
    register_path(24, "/user/hand/left/input/tap_thumb_meta/click");
    register_path(25, "/user/hand/left/input/tap_thumb_meta");
    register_path(30, "/user/hand/right/input/swipe_left_meta/click");
    register_path(31, "/user/hand/right/input/swipe_right_meta/click");
    register_path(32, "/user/hand/right/input/swipe_forward_meta/click");
    register_path(33, "/user/hand/right/input/swipe_backward_meta/click");
    register_path(34, "/user/hand/right/input/tap_thumb_meta/click");
    register_path(35, "/user/hand/right/input/swipe_left_meta");
}

XRAPI_ATTR XRAPI_ATTR XrResult XRAPI_CALL mock_xrMarkApiClass(uint64_t mask) {
    M.mark_mask |= mask;
    return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL mock_xrEnumerateInstanceExtensionProperties(
    const char* layerName, uint32_t cap, uint32_t* countOut, XrExtensionProperties* props) {
    (void)layerName;
    std::vector<const char*> base;
    base.push_back("XR_EXT_hand_tracking");
    if (M.include_native_fb_aim) {
        base.push_back("XR_FB_hand_tracking_aim");
    }
    base.push_back("XR_EXT_hand_interaction");
    const uint32_t n = static_cast<uint32_t>(base.size());
    *countOut = n;
    if (cap == 0) return XR_SUCCESS;
    if (cap < n) return XR_ERROR_SIZE_INSUFFICIENT;
    for (uint32_t i = 0; i < n; ++i) {
        std::memset(props[i].extensionName, 0, XR_MAX_EXTENSION_NAME_SIZE);
        std::strncpy(props[i].extensionName, base[i], XR_MAX_EXTENSION_NAME_SIZE - 1);
        props[i].type = XR_TYPE_EXTENSION_PROPERTIES;
        props[i].extensionVersion = 1;
    }
    return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL mock_xrCreateInstance(const XrInstanceCreateInfo* ci, XrInstance* out) {
    M.pico_ext_enabled = false;
    for (uint32_t i = 0; i < ci->enabledExtensionCount; ++i) {
        const char* e = ci->enabledExtensionNames[i];
        if (std::strcmp(e, XR_META_SIMULTANEOUS_HANDS_AND_CONTROLLERS_EXTENSION_NAME) == 0 ||
            std::strcmp(e, XR_EXT_HAND_TRACKING_DATA_SOURCE_EXTENSION_NAME) == 0 ||
            std::strcmp(e, XR_META_HAND_TRACKING_MICROGESTURES_EXTENSION_NAME) == 0 ||
            std::strcmp(e, XR_FB_HAND_TRACKING_MESH_EXTENSION_NAME) == 0 ||
            (!M.include_native_fb_aim && std::strcmp(e, XR_FB_HAND_TRACKING_AIM_EXTENSION_NAME) == 0)) {
            return XR_ERROR_EXTENSION_NOT_PRESENT; // Real PICO runtime rejects unsupported extensions!
        }
        if (std::strcmp(e, XR_PICO_ANDROID_CONTROLLER_FUNCTION_EXT_ENABLE_NAME) == 0) {
            if ((M.mark_mask & 0x08ULL) == 0) {
                return XR_ERROR_EXTENSION_NOT_PRESENT;
            }
            M.pico_ext_enabled = true;
        }
    }
    *out = ++M.next_handle;
    return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL mock_xrDestroyInstance(XrInstance) { return XR_SUCCESS; }

XRAPI_ATTR XrResult XRAPI_CALL mock_xrGetSystemProperties(XrInstance, XrSystemId, XrSystemProperties* props) {
    for (auto* p = reinterpret_cast<XrBaseOutStructure*>(props->next); p; p = p->next) {
        if (p->type == XR_TYPE_SYSTEM_SIMULTANEOUS_HANDS_AND_CONTROLLERS_PROPERTIES_META) {
            M.saw_unknown_sysprop_struct = true;
        }
    }
    props->vendorId = 42;
    return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL mock_xrCreateSession(XrInstance, const void*, XrSession* out) {
    *out = ++M.next_handle;
    return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL mock_xrDestroySession(XrSession) { return XR_SUCCESS; }

XRAPI_ATTR XrResult XRAPI_CALL mock_xrPollEvent(XrInstance, XrEventDataBuffer* buf) {
    if (M.emit_focus_event) {
        M.emit_focus_event = false;
        auto* ev = reinterpret_cast<XrEventDataSessionStateChanged*>(buf);
        ev->type = XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED;
        ev->state = XR_SESSION_STATE_FOCUSED;
        ev->session = M.next_handle; // caller sets M.next_handle or uses last session
        return XR_SUCCESS;
    }
    return XR_EVENT_UNAVAILABLE;
}

XRAPI_ATTR XrResult XRAPI_CALL mock_xrStringToPath(XrInstance, const char* str, XrPath* out) {
    if (!str || !out) return XR_ERROR_VALIDATION_FAILURE;
    auto it = M.str_to_path.find(str);
    if (it != M.str_to_path.end()) {
        *out = it->second;
        return XR_SUCCESS;
    }
    XrPath p = static_cast<XrPath>(++M.next_handle);
    M.paths[p] = str;
    M.str_to_path[str] = p;
    *out = p;
    return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL mock_xrPathToString(XrInstance, XrPath path, uint32_t cap, uint32_t* out, char* buf) {
    auto it = M.paths.find(path);
    if (it == M.paths.end()) return XR_ERROR_VALIDATION_FAILURE;
    const uint32_t need = static_cast<uint32_t>(it->second.size() + 1);
    *out = need;
    if (cap == 0) return XR_SUCCESS;
    if (cap < need) return XR_ERROR_SIZE_INSUFFICIENT;
    std::memcpy(buf, it->second.c_str(), need);
    return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL mock_xrCreateActionSet(XrInstance, const XrActionSetCreateInfo*, XrActionSet* out) {
    *out = ++M.next_handle;
    return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL mock_xrDestroyActionSet(XrActionSet) { return XR_SUCCESS; }

XRAPI_ATTR XrResult XRAPI_CALL mock_xrCreateAction(XrActionSet, const XrActionCreateInfo* ci, XrAction* out) {
    *out = ++M.next_handle;
    if (ci && ci->countSubactionPaths > 0 && ci->subactionPaths) {
        M.action_subactions[*out].assign(ci->subactionPaths, ci->subactionPaths + ci->countSubactionPaths);
    }
    return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL mock_xrDestroyAction(XrAction) { return XR_SUCCESS; }

XRAPI_ATTR XrResult XRAPI_CALL mock_xrAttachSessionActionSets(XrSession, const XrSessionActionSetsAttachInfo*) {
    return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL mock_xrSyncActions(XrSession, const XrActionsSyncInfo*) {
    return M.sync_return;
}

bool mock_validate_subaction(XrAction action, XrPath sub) {
    if (sub == XR_NULL_PATH) return true;
    auto it = M.action_subactions.find(action);
    if (it == M.action_subactions.end()) return false;
    for (XrPath p : it->second) {
        if (p == sub) return true;
    }
    return false;
}

XRAPI_ATTR XrResult XRAPI_CALL mock_xrGetActionStateBoolean(XrSession, const XrActionStateGetInfo* gi, XrActionStateBoolean* st) {
    if (!gi || !st || !mock_validate_subaction(gi->action, gi->subactionPath)) {
        return XR_ERROR_PATH_UNSUPPORTED;
    }
    auto it = M.runtime_bool_state.find(gi->action);
    if (it != M.runtime_bool_state.end()) {
        *st = it->second;
        return XR_SUCCESS;
    }
    st->currentState = XR_FALSE;
    st->changedSinceLastSync = XR_FALSE;
    st->lastChangeTime = 0;
    st->isActive = XR_FALSE;
    return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL mock_xrGetActionStateFloat(XrSession, const XrActionStateGetInfo* gi, XrActionStateFloat* st) {
    if (!gi || !st || !mock_validate_subaction(gi->action, gi->subactionPath)) {
        return XR_ERROR_PATH_UNSUPPORTED;
    }
    auto it = M.runtime_float_state.find(gi->action);
    if (it != M.runtime_float_state.end()) {
        *st = it->second;
        return XR_SUCCESS;
    }
    st->currentState = 0.0f;
    st->changedSinceLastSync = XR_FALSE;
    st->lastChangeTime = 0;
    st->isActive = XR_FALSE;
    return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL mock_xrGetCurrentInteractionProfile(
    XrSession, XrPath topLevelUserPath, XrInteractionProfileState* state) {
    if (!state) return XR_ERROR_VALIDATION_FAILURE;
    if (topLevelUserPath == 4) {
        state->interactionProfile = M.current_profile[0];
        return XR_SUCCESS;
    }
    if (topLevelUserPath == 5) {
        state->interactionProfile = M.current_profile[1];
        return XR_SUCCESS;
    }
    return XR_ERROR_PATH_UNSUPPORTED;
}

XRAPI_ATTR XrResult XRAPI_CALL mock_xrEnumerateBoundSourcesForAction(
    XrSession, const XrBoundSourcesForActionEnumerateInfo* ei, uint32_t cap, uint32_t* out, XrPath* buf) {
    const auto it = M.runtime_bound_sources.find(ei->action);
    const uint32_t n = (it == M.runtime_bound_sources.end()) ? 0u : static_cast<uint32_t>(it->second.size());
    *out = n;
    if (cap == 0) return XR_SUCCESS;
    if (cap < n) return XR_ERROR_SIZE_INSUFFICIENT;
    for (uint32_t i = 0; i < n; ++i) buf[i] = it->second[i];
    return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL mock_xrGetInputSourceLocalizedName(
    XrSession, const XrInputSourceLocalizedNameGetInfo*, uint32_t, uint32_t*, char*) {
    return XR_ERROR_PATH_UNSUPPORTED;
}

XRAPI_ATTR XrResult XRAPI_CALL mock_xrSuggestBindings(XrInstance, const XrInteractionProfileSuggestedBinding* sb) {
    ++M.suggest_calls;
    M.last_suggest_count = sb ? sb->countSuggestedBindings : 0;
    if (sb && sb->interactionProfile == 10) {
        // Re-suggesting hand_interaction_ext replaces prior runtime bindings on that profile.
        M.runtime_bound_sources.clear();
    }
    if (sb && sb->suggestedBindings) {
        for (uint32_t i = 0; i < sb->countSuggestedBindings; ++i) {
            auto pit = M.paths.find(sb->suggestedBindings[i].binding);
            if (pit != M.paths.end() && pit->second.find("_meta") != std::string::npos) {
                M.saw_mg_binding_in_runtime = true;
                return XR_ERROR_PATH_UNSUPPORTED;
            }
            M.runtime_bound_sources[sb->suggestedBindings[i].action].push_back(sb->suggestedBindings[i].binding);
        }
    }
    return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL mock_xrCreateActionSpace(XrSession, const XrActionSpaceCreateInfo* ci, XrSpace* out) {
    *out = ++M.next_handle;
    if (ci->subactionPath == 4) M.left_ctrl_space = *out;
    if (ci->subactionPath == 5) M.right_ctrl_space = *out;
    return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL mock_xrDestroySpace(XrSpace) { return XR_SUCCESS; }

XRAPI_ATTR XrResult XRAPI_CALL mock_xrLocateSpace(XrSpace space, XrSpace, XrTime, XrSpaceLocation* loc) {
    int side = (space == M.left_ctrl_space) ? 0 : (space == M.right_ctrl_space) ? 1 : -1;
    if (side < 0) {
        loc->locationFlags = 0;
        return XR_SUCCESS;
    }
    loc->locationFlags = M.ctrl_flags[side];
    loc->pose.position = M.ctrl_pos[side];
    return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL mock_xrCreateHandTrackerEXT(XrSession, const XrHandTrackerCreateInfoEXT* ci, XrHandTrackerEXT* out) {
    for (const auto* p = reinterpret_cast<const XrBaseInStructure*>(ci->next); p; p = p->next) {
        if (p->type == XR_TYPE_HAND_TRACKING_DATA_SOURCE_INFO_EXT) {
            M.saw_unknown_ht_create_struct = true;
        }
    }
    *out = ++M.next_handle;
    if (ci->hand == XR_HAND_LEFT_EXT) M.left_ht = *out;
    if (ci->hand == XR_HAND_RIGHT_EXT) M.right_ht = *out;
    return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL mock_xrDestroyHandTrackerEXT(XrHandTrackerEXT) { return XR_SUCCESS; }

XRAPI_ATTR XrResult XRAPI_CALL mock_xrLocateHandJointsEXT(XrHandTrackerEXT ht, const XrHandJointsLocateInfoEXT*, XrHandJointLocationsEXT* locs) {
    int side = (ht == M.left_ht) ? 0 : 1;
    locs->isActive = M.locate_active[side];
    for (uint32_t i = 0; i < locs->jointCount; ++i) {
        locs->jointLocations[i].locationFlags = locs->isActive
            ? (XR_SPACE_LOCATION_POSITION_VALID_BIT | XR_SPACE_LOCATION_ORIENTATION_VALID_BIT)
            : 0;
        locs->jointLocations[i].pose.position =
            (M.use_custom_joints && i < 26) ? M.custom_joints[i] : M.hand_palm_pos[side];
    }
    for (auto* p = reinterpret_cast<XrBaseOutStructure*>(locs->next); p; p = p->next) {
        if (p->type == XR_TYPE_HAND_TRACKING_DATA_SOURCE_STATE_EXT ||
            p->type == XR_TYPE_HAND_TRACKING_SCALE_FB) {
            M.saw_unknown_locate_struct = true;
        } else if (p->type == XR_TYPE_HAND_TRACKING_AIM_STATE_FB) {
            auto* aim = reinterpret_cast<XrHandTrackingAimStateFB*>(p);
            aim->status = M.mock_aim_status;
            aim->pinchStrengthIndex = M.mock_aim_pinch[0];
            aim->pinchStrengthMiddle = M.mock_aim_pinch[1];
            aim->pinchStrengthRing = M.mock_aim_pinch[2];
            aim->pinchStrengthLittle = M.mock_aim_pinch[3];
        }
    }
    return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL mock_xrSetAppHandTrackingEnabledPico(XrInstance, XrBool32 enabled) {
    ++M.set_app_ht_calls;
    if (enabled) ++M.set_app_ht_true_calls;
    else ++M.set_app_ht_false_calls;
    M.last_app_ht_val = enabled;
    return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL mock_xrGetActiveInputDeviceTypePico(XrInstance, int32_t* activeType) {
    *activeType = M.active_input_type;
    return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL mock_gipa(XrInstance inst, const char* name, PFN_xrVoidFunction* fn) {
    *fn = nullptr;
    if (std::strcmp(name, "xrEnumerateInstanceExtensionProperties") == 0) { *fn = reinterpret_cast<PFN_xrVoidFunction>(&mock_xrEnumerateInstanceExtensionProperties); return XR_SUCCESS; }
    if (std::strcmp(name, "xrCreateInstance") == 0) { *fn = reinterpret_cast<PFN_xrVoidFunction>(&mock_xrCreateInstance); return XR_SUCCESS; }
    if (std::strcmp(name, "xrMarkApiClass") == 0) { *fn = reinterpret_cast<PFN_xrVoidFunction>(&mock_xrMarkApiClass); return XR_SUCCESS; }
    if (inst == XR_NULL_HANDLE) return XR_ERROR_FUNCTION_UNSUPPORTED;
    if (std::strcmp(name, "xrDestroyInstance") == 0) { *fn = reinterpret_cast<PFN_xrVoidFunction>(&mock_xrDestroyInstance); return XR_SUCCESS; }
    if (std::strcmp(name, "xrGetSystemProperties") == 0) { *fn = reinterpret_cast<PFN_xrVoidFunction>(&mock_xrGetSystemProperties); return XR_SUCCESS; }
    if (std::strcmp(name, "xrCreateSession") == 0) { *fn = reinterpret_cast<PFN_xrVoidFunction>(&mock_xrCreateSession); return XR_SUCCESS; }
    if (std::strcmp(name, "xrDestroySession") == 0) { *fn = reinterpret_cast<PFN_xrVoidFunction>(&mock_xrDestroySession); return XR_SUCCESS; }
    if (std::strcmp(name, "xrPollEvent") == 0) { *fn = reinterpret_cast<PFN_xrVoidFunction>(&mock_xrPollEvent); return XR_SUCCESS; }
    if (std::strcmp(name, "xrStringToPath") == 0) { *fn = reinterpret_cast<PFN_xrVoidFunction>(&mock_xrStringToPath); return XR_SUCCESS; }
    if (std::strcmp(name, "xrPathToString") == 0) { *fn = reinterpret_cast<PFN_xrVoidFunction>(&mock_xrPathToString); return XR_SUCCESS; }
    if (std::strcmp(name, "xrCreateActionSet") == 0) { *fn = reinterpret_cast<PFN_xrVoidFunction>(&mock_xrCreateActionSet); return XR_SUCCESS; }
    if (std::strcmp(name, "xrDestroyActionSet") == 0) { *fn = reinterpret_cast<PFN_xrVoidFunction>(&mock_xrDestroyActionSet); return XR_SUCCESS; }
    if (std::strcmp(name, "xrCreateAction") == 0) { *fn = reinterpret_cast<PFN_xrVoidFunction>(&mock_xrCreateAction); return XR_SUCCESS; }
    if (std::strcmp(name, "xrDestroyAction") == 0) { *fn = reinterpret_cast<PFN_xrVoidFunction>(&mock_xrDestroyAction); return XR_SUCCESS; }
    if (std::strcmp(name, "xrAttachSessionActionSets") == 0) { *fn = reinterpret_cast<PFN_xrVoidFunction>(&mock_xrAttachSessionActionSets); return XR_SUCCESS; }
    if (std::strcmp(name, "xrSyncActions") == 0) { *fn = reinterpret_cast<PFN_xrVoidFunction>(&mock_xrSyncActions); return XR_SUCCESS; }
    if (std::strcmp(name, "xrGetActionStateBoolean") == 0) { *fn = reinterpret_cast<PFN_xrVoidFunction>(&mock_xrGetActionStateBoolean); return XR_SUCCESS; }
    if (std::strcmp(name, "xrGetActionStateFloat") == 0) { *fn = reinterpret_cast<PFN_xrVoidFunction>(&mock_xrGetActionStateFloat); return XR_SUCCESS; }
    if (std::strcmp(name, "xrGetCurrentInteractionProfile") == 0) { *fn = reinterpret_cast<PFN_xrVoidFunction>(&mock_xrGetCurrentInteractionProfile); return XR_SUCCESS; }
    if (std::strcmp(name, "xrEnumerateBoundSourcesForAction") == 0) { *fn = reinterpret_cast<PFN_xrVoidFunction>(&mock_xrEnumerateBoundSourcesForAction); return XR_SUCCESS; }
    if (std::strcmp(name, "xrGetInputSourceLocalizedName") == 0) { *fn = reinterpret_cast<PFN_xrVoidFunction>(&mock_xrGetInputSourceLocalizedName); return XR_SUCCESS; }
    if (std::strcmp(name, "xrSuggestInteractionProfileBindings") == 0) { *fn = reinterpret_cast<PFN_xrVoidFunction>(&mock_xrSuggestBindings); return XR_SUCCESS; }
    if (std::strcmp(name, "xrCreateActionSpace") == 0) { *fn = reinterpret_cast<PFN_xrVoidFunction>(&mock_xrCreateActionSpace); return XR_SUCCESS; }
    if (std::strcmp(name, "xrDestroySpace") == 0) { *fn = reinterpret_cast<PFN_xrVoidFunction>(&mock_xrDestroySpace); return XR_SUCCESS; }
    if (std::strcmp(name, "xrLocateSpace") == 0) { *fn = reinterpret_cast<PFN_xrVoidFunction>(&mock_xrLocateSpace); return XR_SUCCESS; }
    if (std::strcmp(name, "xrCreateHandTrackerEXT") == 0) { *fn = reinterpret_cast<PFN_xrVoidFunction>(&mock_xrCreateHandTrackerEXT); return XR_SUCCESS; }
    if (std::strcmp(name, "xrDestroyHandTrackerEXT") == 0) { *fn = reinterpret_cast<PFN_xrVoidFunction>(&mock_xrDestroyHandTrackerEXT); return XR_SUCCESS; }
    if (std::strcmp(name, "xrLocateHandJointsEXT") == 0) { *fn = reinterpret_cast<PFN_xrVoidFunction>(&mock_xrLocateHandJointsEXT); return XR_SUCCESS; }
    if (std::strcmp(name, "xrSetAppHandTrackingEnabledPico") == 0 && M.pico_ext_enabled) { *fn = reinterpret_cast<PFN_xrVoidFunction>(&mock_xrSetAppHandTrackingEnabledPico); return XR_SUCCESS; }
    if (std::strcmp(name, "xrGetActiveInputDeviceTypePico") == 0 && M.pico_ext_enabled) { *fn = reinterpret_cast<PFN_xrVoidFunction>(&mock_xrGetActiveInputDeviceTypePico); return XR_SUCCESS; }
    return XR_ERROR_FUNCTION_UNSUPPORTED;
}

template <typename Fn>
Fn get_proc(XrInstance inst, const char* name) {
    PFN_xrVoidFunction fn = nullptr;
    if (pico_mm_xr::mm_xrGetInstanceProcAddr(inst, name, &fn) != XR_SUCCESS) return nullptr;
    return reinterpret_cast<Fn>(fn);
}

void test_extension_enum_and_gating() {
    reset_mock();
    pico_mm_xr::reset_layer_state_for_test();
    pico_mm_xr::set_real_gipa(&mock_gipa);
    // Keep mesh APK absent in this baseline test so extension count is deterministic across host & device.
    {
        pico_mm_xr::TestConfigOverrides ov;
        ov.active = true;
        ov.mesh_apk_override_active = true;
        ov.mesh_apk_path_override = "";
        pico_mm_xr::set_test_config_overrides(ov);
    }

    // 1. xrGetInstanceProcAddr("xrGetInstanceProcAddr") must return wrapper itself!
    auto self_gipa = get_proc<PFN_xrGetInstanceProcAddr>(XR_NULL_HANDLE, "xrGetInstanceProcAddr");
    CHECK(self_gipa == &pico_mm_xr::mm_xrGetInstanceProcAddr);

    // 2. Enumerate extensions advertises XR_META_simultaneous_hands_and_controllers v1 +
    //    XR_EXT_hand_tracking_data_source v1 + XR_META_hand_tracking_microgestures v1
    //    (without duplicating native XR_FB_hand_tracking_aim when already present in base).
    auto pfn_enum = get_proc<PFN_xrEnumerateInstanceExtensionProperties>(XR_NULL_HANDLE, "xrEnumerateInstanceExtensionProperties");
    CHECK(pfn_enum != nullptr);
    uint32_t count = 0;
    CHECK(pfn_enum(nullptr, 0, &count, nullptr) == XR_SUCCESS);
    CHECK(count == 6);

    // Insufficient buffer returns XR_ERROR_SIZE_INSUFFICIENT
    std::vector<XrExtensionProperties> small(5);
    CHECK(pfn_enum(nullptr, 5, &count, small.data()) == XR_ERROR_SIZE_INSUFFICIENT);
    CHECK(count == 6);

    std::vector<XrExtensionProperties> exts(6);
    for (auto& e : exts) e.type = XR_TYPE_EXTENSION_PROPERTIES;
    CHECK(pfn_enum(nullptr, 6, &count, exts.data()) == XR_SUCCESS);
    bool found_mm = false, found_ds = false, found_mg = false;
    int fb_aim_count = 0;
    for (const auto& e : exts) {
        if (std::strcmp(e.extensionName, XR_META_SIMULTANEOUS_HANDS_AND_CONTROLLERS_EXTENSION_NAME) == 0 &&
            e.extensionVersion == 1) {
            found_mm = true;
        }
        if (std::strcmp(e.extensionName, XR_EXT_HAND_TRACKING_DATA_SOURCE_EXTENSION_NAME) == 0 &&
            e.extensionVersion == 1) {
            found_ds = true;
        }
        if (std::strcmp(e.extensionName, XR_META_HAND_TRACKING_MICROGESTURES_EXTENSION_NAME) == 0 &&
            e.extensionVersion == 1) {
            found_mg = true;
        }
        if (std::strcmp(e.extensionName, XR_FB_HAND_TRACKING_AIM_EXTENSION_NAME) == 0) {
            ++fb_aim_count;
        }
    }
    CHECK(found_mm && found_ds && found_mg);
    CHECK(fb_aim_count == 1);

    // 3. Instance WITHOUT extension enabled must reject xrResume/Pause lookup & never call xrMarkApiClass
    auto pfn_create = get_proc<PFN_xrCreateInstance>(XR_NULL_HANDLE, "xrCreateInstance");
    const char* plain_exts[] = {"XR_EXT_hand_tracking"};
    XrInstanceCreateInfo ci{};
    ci.type = XR_TYPE_INSTANCE_CREATE_INFO;
    ci.enabledExtensionCount = 1;
    ci.enabledExtensionNames = plain_exts;
    XrInstance inst_plain = XR_NULL_HANDLE;
    CHECK(pfn_create(&ci, &inst_plain) == XR_SUCCESS);
    CHECK(M.mark_mask == 0);
    PFN_xrVoidFunction fn = nullptr;
    CHECK(pico_mm_xr::mm_xrGetInstanceProcAddr(inst_plain, "xrResumeSimultaneousHandsAndControllersTrackingMETA", &fn) == XR_ERROR_FUNCTION_UNSUPPORTED);
    CHECK(fn == nullptr);
    auto pfn_destroy = get_proc<PFN_xrDestroyInstance>(inst_plain, "xrDestroyInstance");
    CHECK(pfn_destroy(inst_plain) == XR_SUCCESS);
}

void test_multimodal_lifecycle_and_suppression() {
    reset_mock();
    pico_mm_xr::reset_layer_state_for_test();
    pico_mm_xr::set_real_gipa(&mock_gipa);
    pico_mm_xr::TestConfigOverrides ov;
    ov.active = true;
    ov.suppress_held = true;
    ov.suppress_on_m = 0.13f;
    ov.suppress_off_m = 0.16f;
    pico_mm_xr::set_test_config_overrides(ov);

    auto pfn_create = get_proc<PFN_xrCreateInstance>(XR_NULL_HANDLE, "xrCreateInstance");
    const char* mm_exts[] = {
        "XR_EXT_hand_tracking",
        XR_META_SIMULTANEOUS_HANDS_AND_CONTROLLERS_EXTENSION_NAME,
    };
    XrInstanceCreateInfo ci{};
    ci.type = XR_TYPE_INSTANCE_CREATE_INFO;
    ci.enabledExtensionCount = 2;
    ci.enabledExtensionNames = mm_exts;
    XrInstance inst = XR_NULL_HANDLE;
    CHECK(pfn_create(&ci, &inst) == XR_SUCCESS);
    CHECK((M.mark_mask & 0x08ULL) != 0);
    CHECK(M.pico_ext_enabled);

    // System properties: unlink/relink and report supportsSimultaneousHandsAndControllers == XR_TRUE
    auto pfn_gsp = get_proc<PFN_xrGetSystemProperties>(inst, "xrGetSystemProperties");
    XrSystemSimultaneousHandsAndControllersPropertiesMETA mm_prop{};
    mm_prop.type = XR_TYPE_SYSTEM_SIMULTANEOUS_HANDS_AND_CONTROLLERS_PROPERTIES_META;
    mm_prop.supportsSimultaneousHandsAndControllers = XR_FALSE;
    XrSystemProperties sys_props{};
    sys_props.type = XR_TYPE_SYSTEM_PROPERTIES;
    sys_props.next = &mm_prop;
    CHECK(pfn_gsp(inst, 1, &sys_props) == XR_SUCCESS);
    CHECK(!M.saw_unknown_sysprop_struct);
    CHECK(sys_props.next == &mm_prop);
    CHECK(sys_props.vendorId == 42);
    CHECK(mm_prop.supportsSimultaneousHandsAndControllers == XR_TRUE);

    // Session + Resume / Pause validation & idempotency
    auto pfn_cs = get_proc<PFN_xrCreateSession>(inst, "xrCreateSession");
    auto pfn_ds = get_proc<PFN_xrDestroySession>(inst, "xrDestroySession");
    auto pfn_res = get_proc<PFN_xrResumeSimultaneousHandsAndControllersTrackingMETA>(inst, "xrResumeSimultaneousHandsAndControllersTrackingMETA");
    auto pfn_pau = get_proc<PFN_xrPauseSimultaneousHandsAndControllersTrackingMETA>(inst, "xrPauseSimultaneousHandsAndControllersTrackingMETA");
    CHECK(pfn_res != nullptr && pfn_pau != nullptr);

    XrSession sess = XR_NULL_HANDLE;
    CHECK(pfn_cs(inst, nullptr, &sess) == XR_SUCCESS);

    // Bad struct type rejected
    XrSimultaneousHandsAndControllersTrackingResumeInfoMETA bad_ri{999, nullptr};
    CHECK(pfn_res(sess, &bad_ri) == XR_ERROR_VALIDATION_FAILURE);

    // Valid resume triggers SetAppHandTrackingEnabled(TRUE)
    XrSimultaneousHandsAndControllersTrackingResumeInfoMETA ri{
        XR_TYPE_SIMULTANEOUS_HANDS_AND_CONTROLLERS_TRACKING_RESUME_INFO_META, nullptr};
    CHECK(pfn_res(sess, &ri) == XR_SUCCESS);
    CHECK(M.set_app_ht_true_calls == 1);

    // Idempotent second resume returns XR_SUCCESS without redundant IPC
    CHECK(pfn_res(sess, &ri) == XR_SUCCESS);
    CHECK(M.set_app_ht_true_calls == 1);

    // Bind controller grip spaces + hand trackers
    auto pfn_sug = get_proc<PFN_xrSuggestInteractionProfileBindings>(inst, "xrSuggestInteractionProfileBindings");
    auto pfn_cas = get_proc<PFN_xrCreateActionSpace>(inst, "xrCreateActionSpace");
    auto pfn_cht = get_proc<PFN_xrCreateHandTrackerEXT>(inst, "xrCreateHandTrackerEXT");
    auto pfn_lht = get_proc<PFN_xrLocateHandJointsEXT>(inst, "xrLocateHandJointsEXT");

    XrActionSuggestedBinding bindings[2] = {{100, 2}, {101, 3}};
    XrInteractionProfileSuggestedBinding sb{XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING, nullptr, 1, 2, bindings};
    CHECK(pfn_sug(inst, &sb) == XR_SUCCESS);

    XrActionSpaceCreateInfo asci_l{XR_TYPE_ACTION_SPACE_CREATE_INFO, nullptr, 100, 4, {}};
    XrActionSpaceCreateInfo asci_r{XR_TYPE_ACTION_SPACE_CREATE_INFO, nullptr, 101, 5, {}};
    XrSpace sp_l = 0, sp_r = 0;
    CHECK(pfn_cas(sess, &asci_l, &sp_l) == XR_SUCCESS);
    CHECK(pfn_cas(sess, &asci_r, &sp_r) == XR_SUCCESS);

    XrHandTrackerCreateInfoEXT htci_l{XR_TYPE_HAND_TRACKER_CREATE_INFO_EXT, nullptr, XR_HAND_LEFT_EXT, 0};
    XrHandTrackerCreateInfoEXT htci_r{XR_TYPE_HAND_TRACKER_CREATE_INFO_EXT, nullptr, XR_HAND_RIGHT_EXT, 0};
    XrHandTrackerEXT ht_l = 0, ht_r = 0;
    CHECK(pfn_cht(sess, &htci_l, &ht_l) == XR_SUCCESS);
    CHECK(pfn_cht(sess, &htci_r, &ht_r) == XR_SUCCESS);

    // Left hand is 2 cm from left controller -> SUPPRESSED (isActive=FALSE, aim=0)
    // Right hand is 40 cm from right controller -> ACTIVE (isActive=TRUE, aim=0x3)
    XrHandJointLocationEXT joints[26]{};
    XrHandTrackingAimStateFB aim{};
    aim.type = XR_TYPE_HAND_TRACKING_AIM_STATE_FB;
    XrHandJointLocationsEXT locs{XR_TYPE_HAND_JOINT_LOCATIONS_EXT, &aim, XR_FALSE, 26, joints};
    XrHandJointsLocateInfoEXT li{XR_TYPE_HAND_JOINTS_LOCATE_INFO_EXT, nullptr, 1, 1000};

    CHECK(pfn_lht(ht_l, &li, &locs) == XR_SUCCESS);
    CHECK(locs.isActive == XR_FALSE);
    CHECK(joints[0].locationFlags == 0);
    CHECK(aim.status == 0);

    CHECK(pfn_lht(ht_r, &li, &locs) == XR_SUCCESS);
    CHECK(locs.isActive == XR_TRUE);
    CHECK(aim.status == 0x3);

    // Hysteresis test: move left hand to 14.5 cm (between 13 cm on and 16 cm off) -> stays suppressed
    M.hand_palm_pos[0] = {0.145f, 0.0f, 0.0f};
    CHECK(pfn_lht(ht_l, &li, &locs) == XR_SUCCESS);
    CHECK(locs.isActive == XR_FALSE);

    // Move left hand to 18 cm (> 16 cm) -> bare hand released!
    M.hand_palm_pos[0] = {0.18f, 0.0f, 0.0f};
    CHECK(pfn_lht(ht_l, &li, &locs) == XR_SUCCESS);
    CHECK(locs.isActive == XR_TRUE);

    // Re-suppress left hand at 2 cm, then disable suppress_held dynamically -> stale suppression cleared!
    M.hand_palm_pos[0] = {0.02f, 0.0f, 0.0f};
    CHECK(pfn_lht(ht_l, &li, &locs) == XR_SUCCESS);
    CHECK(locs.isActive == XR_FALSE);
    ov.suppress_held = false;
    pico_mm_xr::set_test_config_overrides(ov);
    CHECK(pfn_lht(ht_l, &li, &locs) == XR_SUCCESS);
    CHECK(locs.isActive == XR_TRUE);
    ov.suppress_held = true;
    pico_mm_xr::set_test_config_overrides(ov);

    // Pause in primary HAND mode (active_input_type == 2) must NOT stop hand tracking
    M.active_input_type = 2;
    XrSimultaneousHandsAndControllersTrackingPauseInfoMETA pi{
        XR_TYPE_SIMULTANEOUS_HANDS_AND_CONTROLLERS_TRACKING_PAUSE_INFO_META, nullptr};
    CHECK(pfn_pau(sess, &pi) == XR_SUCCESS);
    CHECK(M.set_app_ht_false_calls == 0);

    // Resume again, then Pause in CONTROLLER mode (active_input_type == 1) MUST stop hand tracking
    M.active_input_type = 1;
    CHECK(pfn_res(sess, &ri) == XR_SUCCESS);
    CHECK(M.set_app_ht_true_calls == 2);
    CHECK(pfn_pau(sess, &pi) == XR_SUCCESS);
    CHECK(M.set_app_ht_false_calls == 1);

    // Resume + DestroySession auto-pauses cleanly
    CHECK(pfn_res(sess, &ri) == XR_SUCCESS);
    CHECK(pfn_ds(sess) == XR_SUCCESS);
    CHECK(M.set_app_ht_false_calls == 2);

    auto pfn_di = get_proc<PFN_xrDestroyInstance>(inst, "xrDestroyInstance");
    CHECK(pfn_di(inst) == XR_SUCCESS);
}

void test_fb_aim_and_xrshell_compat() {
    reset_mock();
    M.include_native_fb_aim = false; // Realistic PICO OS 5.13.7 runtime (does NOT advertise XR_FB_hand_tracking_aim)
    pico_mm_xr::reset_layer_state_for_test();
    pico_mm_xr::set_real_gipa(&mock_gipa);
    {
        pico_mm_xr::TestConfigOverrides ov;
        ov.active = true;
        ov.mesh_apk_override_active = true;
        ov.mesh_apk_path_override = "";
        pico_mm_xr::set_test_config_overrides(ov);
    }

    auto pfn_enum = get_proc<PFN_xrEnumerateInstanceExtensionProperties>(XR_NULL_HANDLE, "xrEnumerateInstanceExtensionProperties");
    uint32_t count = 0;
    CHECK(pfn_enum(nullptr, 0, &count, nullptr) == XR_SUCCESS);
    CHECK(count == 6); // 2 native (hand_tracking, hand_interaction) + 4 synthetic
    std::vector<XrExtensionProperties> exts(count);
    for (auto& e : exts) e.type = XR_TYPE_EXTENSION_PROPERTIES;
    CHECK(pfn_enum(nullptr, count, &count, exts.data()) == XR_SUCCESS);
    bool found_aim_v2 = false;
    for (const auto& e : exts) {
        if (std::strcmp(e.extensionName, XR_FB_HAND_TRACKING_AIM_EXTENSION_NAME) == 0 &&
            e.extensionVersion == 2) {
            found_aim_v2 = true;
        }
    }
    CHECK(found_aim_v2);

    auto pfn_create = get_proc<PFN_xrCreateInstance>(XR_NULL_HANDLE, "xrCreateInstance");

    // Dependency enforcement: XR_FB_hand_tracking_aim without XR_EXT_hand_tracking -> XR_ERROR_EXTENSION_DEPENDENCY_NOT_ENABLED
    const char* bad_exts[] = {XR_FB_HAND_TRACKING_AIM_EXTENSION_NAME};
    XrInstanceCreateInfo bad_ci{};
    bad_ci.type = XR_TYPE_INSTANCE_CREATE_INFO;
    bad_ci.enabledExtensionCount = 1;
    bad_ci.enabledExtensionNames = bad_exts;
    XrInstance bad_inst = XR_NULL_HANDLE;
    CHECK(pfn_create(&bad_ci, &bad_inst) == XR_ERROR_EXTENSION_DEPENDENCY_NOT_ENABLED);

    // 1. XRShell compatibility: instance does NOT enable XR_FB_hand_tracking_aim, yet chains XrHandTrackingAimStateFB.
    //    PICO private status bits (0x0200 | 0x0400 | 0x0800 | 0x1000) MUST pass through untouched!
    const char* xrshell_exts[] = {XR_EXT_HAND_TRACKING_EXTENSION_NAME};
    XrInstanceCreateInfo xci{};
    xci.type = XR_TYPE_INSTANCE_CREATE_INFO;
    xci.enabledExtensionCount = 1;
    xci.enabledExtensionNames = xrshell_exts;
    XrInstance xinst = XR_NULL_HANDLE;
    CHECK(pfn_create(&xci, &xinst) == XR_SUCCESS);
    auto pfn_cs = get_proc<PFN_xrCreateSession>(xinst, "xrCreateSession");
    auto pfn_cht = get_proc<PFN_xrCreateHandTrackerEXT>(xinst, "xrCreateHandTrackerEXT");
    auto pfn_lht = get_proc<PFN_xrLocateHandJointsEXT>(xinst, "xrLocateHandJointsEXT");
    XrSession xsess = 0;
    CHECK(pfn_cs(xinst, nullptr, &xsess) == XR_SUCCESS);
    XrHandTrackerCreateInfoEXT ht_l_ci{XR_TYPE_HAND_TRACKER_CREATE_INFO_EXT, nullptr, XR_HAND_LEFT_EXT, 0};
    XrHandTrackerEXT xht_l = 0;
    CHECK(pfn_cht(xsess, &ht_l_ci, &xht_l) == XR_SUCCESS);

    M.mock_aim_status = 0x1E03ULL; // COMPUTED|VALID|0x200|0x400|0x800|0x1000
    XrHandJointLocationEXT joints[26]{};
    XrHandTrackingAimStateFB aim{};
    aim.type = XR_TYPE_HAND_TRACKING_AIM_STATE_FB;
    XrHandJointLocationsEXT locs{XR_TYPE_HAND_JOINT_LOCATIONS_EXT, &aim, XR_FALSE, 26, joints};
    XrHandJointsLocateInfoEXT li{XR_TYPE_HAND_JOINTS_LOCATE_INFO_EXT, nullptr, 1, 1000};
    CHECK(pfn_lht(xht_l, &li, &locs) == XR_SUCCESS);
    CHECK(aim.status == 0x1E03ULL); // Completely untouched for XRShell!
    CHECK(get_proc<PFN_xrDestroyInstance>(xinst, "xrDestroyInstance")(xinst) == XR_SUCCESS);

    // 2. Standard app enabling XR_FB_hand_tracking_aim:
    const char* aim_exts[] = {XR_EXT_HAND_TRACKING_EXTENSION_NAME, XR_FB_HAND_TRACKING_AIM_EXTENSION_NAME};
    XrInstanceCreateInfo aci{};
    aci.type = XR_TYPE_INSTANCE_CREATE_INFO;
    aci.enabledExtensionCount = 2;
    aci.enabledExtensionNames = aim_exts;
    XrInstance ainst = XR_NULL_HANDLE;
    CHECK(pfn_create(&aci, &ainst) == XR_SUCCESS);
    XrSession asess = 0;
    CHECK(get_proc<PFN_xrCreateSession>(ainst, "xrCreateSession")(ainst, nullptr, &asess) == XR_SUCCESS);
    XrHandTrackerEXT aht_l = 0, aht_r = 0;
    XrHandTrackerCreateInfoEXT ht_r_ci{XR_TYPE_HAND_TRACKER_CREATE_INFO_EXT, nullptr, XR_HAND_RIGHT_EXT, 0};
    CHECK(get_proc<PFN_xrCreateHandTrackerEXT>(ainst, "xrCreateHandTrackerEXT")(asess, &ht_l_ci, &aht_l) == XR_SUCCESS);
    CHECK(get_proc<PFN_xrCreateHandTrackerEXT>(ainst, "xrCreateHandTrackerEXT")(asess, &ht_r_ci, &aht_r) == XR_SUCCESS);
    auto pfn_alht = get_proc<PFN_xrLocateHandJointsEXT>(ainst, "xrLocateHandJointsEXT");

    // Quest path: private bits mapped to standard bits + private bits masked out; left hand sys+pinch -> MENU_PRESSED
    M.mock_aim_status = 0x1E0BULL; // COMPUTED|VALID|MIDDLE|0x200(idx)|0x400(sys)|0x800|0x1000
    M.mock_aim_pinch[0] = 0.9f; M.mock_aim_pinch[1] = 0.85f; M.mock_aim_pinch[2] = 0.1f; M.mock_aim_pinch[3] = 0.0f;
    CHECK(pfn_alht(aht_l, &li, &locs) == XR_SUCCESS);
    CHECK((aim.status & ~XR_HAND_TRACKING_AIM_SPEC_MASK_FB) == 0);
    CHECK((aim.status & XR_HAND_TRACKING_AIM_INDEX_PINCHING_BIT_FB) != 0);
    CHECK((aim.status & XR_HAND_TRACKING_AIM_MIDDLE_PINCHING_BIT_FB) != 0);
    CHECK((aim.status & XR_HAND_TRACKING_AIM_SYSTEM_GESTURE_BIT_FB) != 0);
    CHECK((aim.status & XR_HAND_TRACKING_AIM_MENU_PRESSED_BIT_FB) != 0);
    CHECK((aim.status & XR_HAND_TRACKING_AIM_DOMINANT_HAND_BIT_FB) == 0);
    CHECK(std::fabs(aim.pinchStrengthMiddle - 0.85f) < 1e-4f);

    // Right hand gets DOMINANT_HAND_BIT_FB and does NOT set MENU_PRESSED_BIT_FB
    CHECK(pfn_alht(aht_r, &li, &locs) == XR_SUCCESS);
    CHECK((aim.status & XR_HAND_TRACKING_AIM_DOMINANT_HAND_BIT_FB) != 0);
    CHECK((aim.status & XR_HAND_TRACKING_AIM_MENU_PRESSED_BIT_FB) == 0);

    // Dominant-hand override ("left"): left gets DOMINANT_HAND_BIT_FB (no MENU_PRESSED), right gets MENU_PRESSED (no DOMINANT)
    pico_mm_xr::TestConfigOverrides dom_ov;
    dom_ov.active = true;
    dom_ov.dominant_hand_override = "left";
    pico_mm_xr::set_test_config_overrides(dom_ov);
    CHECK(pfn_alht(aht_l, &li, &locs) == XR_SUCCESS);
    CHECK((aim.status & XR_HAND_TRACKING_AIM_DOMINANT_HAND_BIT_FB) != 0);
    CHECK((aim.status & XR_HAND_TRACKING_AIM_MENU_PRESSED_BIT_FB) == 0);
    CHECK(pfn_alht(aht_r, &li, &locs) == XR_SUCCESS);
    CHECK((aim.status & XR_HAND_TRACKING_AIM_DOMINANT_HAND_BIT_FB) == 0);
    CHECK((aim.status & XR_HAND_TRACKING_AIM_MENU_PRESSED_BIT_FB) != 0);
    pico_mm_xr::set_test_config_overrides(pico_mm_xr::TestConfigOverrides{});

    // Stock PICO engine geometric fallback (runtime leaves pinchStrength* = 0 and Pinches = 0).
    // Explicitly override mg_prop_override="0,..." & menu_gesture="pico" so on-device runs remain
    // deterministic even while Quest engine is live on the headset.
    pico_mm_xr::TestConfigOverrides q_ov;
    q_ov.active = true;
    q_ov.mg_override_active = true;
    q_ov.mg_prop_override = "0,0:0:0,0:0:0";
    q_ov.menu_gesture_override = "pico";
    pico_mm_xr::set_test_config_overrides(q_ov);
    M.mock_aim_status = 0x3ULL;
    M.mock_aim_pinch[0] = M.mock_aim_pinch[1] = M.mock_aim_pinch[2] = M.mock_aim_pinch[3] = 0.0f;
    M.use_custom_joints = true;
    for (int i = 0; i < 26; ++i) M.custom_joints[i] = {0.0f, 0.0f, 0.0f};
    M.custom_joints[XR_HAND_JOINT_WRIST_EXT] = {0.0f, 0.0f, 0.0f};
    M.custom_joints[XR_HAND_JOINT_MIDDLE_PROXIMAL_EXT] = {0.0f, 0.0f, -0.088f};
    M.custom_joints[XR_HAND_JOINT_THUMB_TIP_EXT] = {0.0f, 0.0f, -0.15f};
    M.custom_joints[XR_HAND_JOINT_INDEX_TIP_EXT] = {0.06f, 0.0f, -0.15f};  // open (6 cm)
    M.custom_joints[XR_HAND_JOINT_MIDDLE_TIP_EXT] = {0.01f, 0.0f, -0.15f}; // pinching (1 cm)
    M.custom_joints[XR_HAND_JOINT_RING_TIP_EXT] = {0.015f, 0.0f, -0.15f};  // pinching (1.5 cm)
    M.custom_joints[XR_HAND_JOINT_LITTLE_TIP_EXT] = {0.05f, 0.0f, -0.15f}; // open (5 cm)
    CHECK(pfn_alht(aht_r, &li, &locs) == XR_SUCCESS);
    CHECK((aim.status & XR_HAND_TRACKING_AIM_INDEX_PINCHING_BIT_FB) == 0);
    CHECK((aim.status & XR_HAND_TRACKING_AIM_MIDDLE_PINCHING_BIT_FB) != 0);
    CHECK((aim.status & XR_HAND_TRACKING_AIM_RING_PINCHING_BIT_FB) != 0);
    CHECK((aim.status & XR_HAND_TRACKING_AIM_LITTLE_PINCHING_BIT_FB) == 0);
    CHECK(aim.pinchStrengthMiddle > 0.99f);
    CHECK(aim.pinchStrengthRing > 0.99f);
    CHECK(aim.pinchStrengthIndex < 0.01f);

    // Quest engine active (pxr.quest_hand.mg active=1): intentional zero pinchStrength* (e.g.
    // Quest-style menu gesture suppressing dominant index pinch) must NOT trigger Stock fallback.
    q_ov.mg_prop_override = "1,0:0:0,0:0:0";
    pico_mm_xr::set_test_config_overrides(q_ov);
    M.mock_aim_status = 0x3ULL;
    M.mock_aim_pinch[0] = M.mock_aim_pinch[1] = M.mock_aim_pinch[2] = M.mock_aim_pinch[3] = 0.0f;
    M.custom_joints[XR_HAND_JOINT_INDEX_TIP_EXT] = {0.005f, 0.0f, -0.15f}; // geometrically touching
    CHECK(pfn_alht(aht_r, &li, &locs) == XR_SUCCESS);
    CHECK((aim.status & XR_HAND_TRACKING_AIM_INDEX_PINCHING_BIT_FB) == 0);
    CHECK((aim.status & XR_HAND_TRACKING_AIM_MIDDLE_PINCHING_BIT_FB) == 0);
    CHECK(aim.pinchStrengthIndex == 0.0f);
    CHECK(aim.pinchStrengthMiddle == 0.0f);

    // Switching back to Stock at deadband (2.5 cm): previous Stock fallback_pinch hysteresis must
    // have been cleared while Quest was active (must NOT stay latched as pinching).
    q_ov.mg_prop_override = "0,0:0:0,0:0:0";
    pico_mm_xr::set_test_config_overrides(q_ov);
    M.custom_joints[XR_HAND_JOINT_MIDDLE_TIP_EXT] = {0.025f, 0.0f, -0.15f};
    M.custom_joints[XR_HAND_JOINT_RING_TIP_EXT] = {0.025f, 0.0f, -0.15f};
    M.custom_joints[XR_HAND_JOINT_INDEX_TIP_EXT] = {0.06f, 0.0f, -0.15f};
    CHECK(pfn_alht(aht_r, &li, &locs) == XR_SUCCESS);
    CHECK((aim.status & XR_HAND_TRACKING_AIM_MIDDLE_PINCHING_BIT_FB) == 0);
    CHECK((aim.status & XR_HAND_TRACKING_AIM_RING_PINCHING_BIT_FB) == 0);

    // Stock engine + Quest Pinch menu gesture: suppressed dominant index pinch (raw 0x0200 == 0)
    // must NOT be geometrically resurrected, while middle pinch & non-dominant index pinch still work.
    q_ov.menu_gesture_override = "quest";
    pico_mm_xr::set_test_config_overrides(q_ov);
    M.mock_aim_status = 0x3ULL; // raw 0x0200 == 0 (menu gate suppressed index pinch)
    M.custom_joints[XR_HAND_JOINT_INDEX_TIP_EXT] = {0.005f, 0.0f, -0.15f};  // touching
    M.custom_joints[XR_HAND_JOINT_MIDDLE_TIP_EXT] = {0.008f, 0.0f, -0.15f}; // touching
    CHECK(pfn_alht(aht_r, &li, &locs) == XR_SUCCESS);
    CHECK((aim.status & XR_HAND_TRACKING_AIM_INDEX_PINCHING_BIT_FB) == 0);
    CHECK(aim.pinchStrengthIndex == 0.0f);
    CHECK((aim.status & XR_HAND_TRACKING_AIM_MIDDLE_PINCHING_BIT_FB) != 0);
    CHECK(aim.pinchStrengthMiddle > 0.99f);

    // Stock engine + Quest Pinch: real dominant palm-away index click (raw 0x0200 != 0) works normally
    M.mock_aim_status = 0x0203ULL;
    CHECK(pfn_alht(aht_r, &li, &locs) == XR_SUCCESS);
    CHECK((aim.status & XR_HAND_TRACKING_AIM_INDEX_PINCHING_BIT_FB) != 0);
    CHECK(aim.pinchStrengthIndex > 0.99f);

    // Stock engine + Quest Pinch: non-dominant hand (Left) keeps geometric index pinch & MENU_PRESSED
    M.mock_aim_status = 0x0403ULL; // SYSTEM_GESTURE (0x0400), no raw 0x0200 yet
    CHECK(pfn_alht(aht_l, &li, &locs) == XR_SUCCESS);
    CHECK((aim.status & XR_HAND_TRACKING_AIM_INDEX_PINCHING_BIT_FB) != 0);
    CHECK((aim.status & XR_HAND_TRACKING_AIM_MENU_PRESSED_BIT_FB) != 0);
    CHECK(aim.pinchStrengthIndex > 0.99f);
    pico_mm_xr::set_test_config_overrides(pico_mm_xr::TestConfigOverrides{});

    CHECK(get_proc<PFN_xrDestroyInstance>(ainst, "xrDestroyInstance")(ainst) == XR_SUCCESS);
}

void test_hand_tracking_data_source() {
    reset_mock();
    M.include_native_fb_aim = false;
    pico_mm_xr::reset_layer_state_for_test();
    pico_mm_xr::set_real_gipa(&mock_gipa);

    auto pfn_create = get_proc<PFN_xrCreateInstance>(XR_NULL_HANDLE, "xrCreateInstance");

    // Dependency check without XR_EXT_hand_tracking
    const char* bad_exts[] = {XR_EXT_HAND_TRACKING_DATA_SOURCE_EXTENSION_NAME};
    XrInstanceCreateInfo bad_ci{};
    bad_ci.type = XR_TYPE_INSTANCE_CREATE_INFO;
    bad_ci.enabledExtensionCount = 1;
    bad_ci.enabledExtensionNames = bad_exts;
    XrInstance bad_inst = XR_NULL_HANDLE;
    CHECK(pfn_create(&bad_ci, &bad_inst) == XR_ERROR_EXTENSION_DEPENDENCY_NOT_ENABLED);

    const char* ds_exts[] = {
        XR_EXT_HAND_TRACKING_EXTENSION_NAME,
        XR_EXT_HAND_TRACKING_DATA_SOURCE_EXTENSION_NAME,
    };
    XrInstanceCreateInfo ci{};
    ci.type = XR_TYPE_INSTANCE_CREATE_INFO;
    ci.enabledExtensionCount = 2;
    ci.enabledExtensionNames = ds_exts;
    XrInstance inst = XR_NULL_HANDLE;
    CHECK(pfn_create(&ci, &inst) == XR_SUCCESS);

    XrSession sess = 0;
    CHECK(get_proc<PFN_xrCreateSession>(inst, "xrCreateSession")(inst, nullptr, &sess) == XR_SUCCESS);
    auto pfn_cht = get_proc<PFN_xrCreateHandTrackerEXT>(inst, "xrCreateHandTrackerEXT");
    auto pfn_lht = get_proc<PFN_xrLocateHandJointsEXT>(inst, "xrLocateHandJointsEXT");

    // Controller-only data source must be rejected with XR_ERROR_FEATURE_UNSUPPORTED
    XrHandTrackingDataSourceEXT ctrl_only[1] = {XR_HAND_TRACKING_DATA_SOURCE_CONTROLLER_EXT};
    XrHandTrackingDataSourceInfoEXT ds_ctrl{XR_TYPE_HAND_TRACKING_DATA_SOURCE_INFO_EXT, nullptr, 1, ctrl_only};
    XrHandTrackerCreateInfoEXT ht_ci{XR_TYPE_HAND_TRACKER_CREATE_INFO_EXT, &ds_ctrl, XR_HAND_LEFT_EXT, 0};
    XrHandTrackerEXT ht = 0;
    CHECK(pfn_cht(sess, &ht_ci, &ht) == XR_ERROR_FEATURE_UNSUPPORTED);

    // Invalid count == 0 -> XR_ERROR_VALIDATION_FAILURE
    XrHandTrackingDataSourceInfoEXT ds_zero{XR_TYPE_HAND_TRACKING_DATA_SOURCE_INFO_EXT, nullptr, 0, ctrl_only};
    ht_ci.next = &ds_zero;
    CHECK(pfn_cht(sess, &ht_ci, &ht) == XR_ERROR_VALIDATION_FAILURE);

    // Invalid null array with count > 0 -> XR_ERROR_VALIDATION_FAILURE
    XrHandTrackingDataSourceInfoEXT ds_bad{XR_TYPE_HAND_TRACKING_DATA_SOURCE_INFO_EXT, nullptr, 1, nullptr};
    ht_ci.next = &ds_bad;
    CHECK(pfn_cht(sess, &ht_ci, &ht) == XR_ERROR_VALIDATION_FAILURE);

    // Duplicate entries -> XR_ERROR_VALIDATION_FAILURE
    XrHandTrackingDataSourceEXT dup[2] = {
        XR_HAND_TRACKING_DATA_SOURCE_UNOBSTRUCTED_EXT,
        XR_HAND_TRACKING_DATA_SOURCE_UNOBSTRUCTED_EXT,
    };
    XrHandTrackingDataSourceInfoEXT ds_dup{XR_TYPE_HAND_TRACKING_DATA_SOURCE_INFO_EXT, nullptr, 2, dup};
    ht_ci.next = &ds_dup;
    CHECK(pfn_cht(sess, &ht_ci, &ht) == XR_ERROR_VALIDATION_FAILURE);

    // Tracker created WITHOUT XrHandTrackingDataSourceInfoEXT must reject DataSourceStateEXT on locate
    ht_ci.next = nullptr;
    XrHandTrackerEXT ht_plain = 0;
    CHECK(pfn_cht(sess, &ht_ci, &ht_plain) == XR_SUCCESS);
    XrHandJointLocationEXT plain_joints[26]{};
    XrHandTrackingDataSourceStateEXT plain_ds{XR_TYPE_HAND_TRACKING_DATA_SOURCE_STATE_EXT, nullptr, XR_FALSE, 0};
    XrHandJointLocationsEXT plain_locs{XR_TYPE_HAND_JOINT_LOCATIONS_EXT, &plain_ds, XR_FALSE, 26, plain_joints};
    XrHandJointsLocateInfoEXT plain_li{XR_TYPE_HAND_JOINTS_LOCATE_INFO_EXT, nullptr, 1, 1000};
    CHECK(pfn_lht(ht_plain, &plain_li, &plain_locs) == XR_ERROR_VALIDATION_FAILURE);
    CHECK(plain_locs.next == &plain_ds);

    // Valid {UNOBSTRUCTED, CONTROLLER} succeeds and strips struct before calling underlying runtime
    XrHandTrackingDataSourceEXT both[2] = {
        XR_HAND_TRACKING_DATA_SOURCE_CONTROLLER_EXT,
        XR_HAND_TRACKING_DATA_SOURCE_UNOBSTRUCTED_EXT,
    };
    XrHandTrackingDataSourceInfoEXT ds_ok{XR_TYPE_HAND_TRACKING_DATA_SOURCE_INFO_EXT, nullptr, 2, both};
    ht_ci.next = &ds_ok;
    CHECK(pfn_cht(sess, &ht_ci, &ht) == XR_SUCCESS);
    CHECK(!M.saw_unknown_ht_create_struct);

    // xrLocateHandJointsEXT unlinks, re-links, and populates XrHandTrackingDataSourceStateEXT
    XrHandJointLocationEXT joints[26]{};
    XrHandTrackingDataSourceStateEXT ds_state{XR_TYPE_HAND_TRACKING_DATA_SOURCE_STATE_EXT, nullptr, XR_FALSE, 0};
    XrHandJointLocationsEXT locs{XR_TYPE_HAND_JOINT_LOCATIONS_EXT, &ds_state, XR_FALSE, 26, joints};
    XrHandJointsLocateInfoEXT li{XR_TYPE_HAND_JOINTS_LOCATE_INFO_EXT, nullptr, 1, 1000};
    CHECK(pfn_lht(ht, &li, &locs) == XR_SUCCESS);
    CHECK(!M.saw_unknown_locate_struct);
    CHECK(locs.next == &ds_state);
    CHECK(ds_state.isActive == XR_TRUE);
    CHECK(ds_state.dataSource == XR_HAND_TRACKING_DATA_SOURCE_UNOBSTRUCTED_EXT);

    // Out-of-FOV hand while optical Quest engine is active -> locations.isActive=FALSE, ds_state.isActive=TRUE
    pico_mm_xr::TestConfigOverrides ds_ov;
    ds_ov.active = true;
    ds_ov.mg_override_active = true;
    ds_ov.mg_prop_override = "1,0:0:0,0:0:0";
    pico_mm_xr::set_test_config_overrides(ds_ov);
    M.locate_active[0] = XR_FALSE;
    ds_state.isActive = XR_FALSE;
    CHECK(pfn_lht(ht, &li, &locs) == XR_SUCCESS);
    CHECK(locs.isActive == XR_FALSE);
    CHECK(ds_state.isActive == XR_TRUE);
    CHECK(ds_state.dataSource == XR_HAND_TRACKING_DATA_SOURCE_UNOBSTRUCTED_EXT);

    // Optical engine inactive + inactive joints -> ds_state.isActive=FALSE
    ds_ov.mg_prop_override = "0,0:0:0,0:0:0";
    pico_mm_xr::set_test_config_overrides(ds_ov);
    ds_state.isActive = XR_TRUE;
    CHECK(pfn_lht(ht, &li, &locs) == XR_SUCCESS);
    CHECK(ds_state.isActive == XR_FALSE);
    pico_mm_xr::set_test_config_overrides(pico_mm_xr::TestConfigOverrides{});

    CHECK(get_proc<PFN_xrDestroyInstance>(inst, "xrDestroyInstance")(inst) == XR_SUCCESS);

    // Also verify with multimodal enabled (pfn_get_active available): hand mode vs controller mode when out-of-FOV
    const char* ds_mm_exts[] = {
        XR_EXT_HAND_TRACKING_EXTENSION_NAME,
        XR_EXT_HAND_TRACKING_DATA_SOURCE_EXTENSION_NAME,
        XR_META_SIMULTANEOUS_HANDS_AND_CONTROLLERS_EXTENSION_NAME,
    };
    XrInstanceCreateInfo mm_ci{};
    mm_ci.type = XR_TYPE_INSTANCE_CREATE_INFO;
    mm_ci.enabledExtensionCount = 3;
    mm_ci.enabledExtensionNames = ds_mm_exts;
    XrInstance mm_inst = XR_NULL_HANDLE;
    CHECK(pfn_create(&mm_ci, &mm_inst) == XR_SUCCESS);
    XrSession mm_sess = 0;
    CHECK(get_proc<PFN_xrCreateSession>(mm_inst, "xrCreateSession")(mm_inst, nullptr, &mm_sess) == XR_SUCCESS);
    XrHandTrackerEXT mm_ht = 0;
    ht_ci.next = &ds_ok;
    CHECK(get_proc<PFN_xrCreateHandTrackerEXT>(mm_inst, "xrCreateHandTrackerEXT")(mm_sess, &ht_ci, &mm_ht) == XR_SUCCESS);
    auto pfn_mm_lht = get_proc<PFN_xrLocateHandJointsEXT>(mm_inst, "xrLocateHandJointsEXT");
    M.locate_active[0] = XR_FALSE;
    M.active_input_type = 2; // hand mode
    CHECK(pfn_mm_lht(mm_ht, &li, &locs) == XR_SUCCESS);
    CHECK(ds_state.isActive == XR_TRUE);
    M.active_input_type = 1; // controller mode (sim not resumed)
    CHECK(pfn_mm_lht(mm_ht, &li, &locs) == XR_SUCCESS);
    CHECK(ds_state.isActive == XR_FALSE);
    CHECK(get_proc<PFN_xrDestroyInstance>(mm_inst, "xrDestroyInstance")(mm_inst) == XR_SUCCESS);
}

void test_meta_microgestures() {
    reset_mock();
    M.include_native_fb_aim = false;
    pico_mm_xr::reset_layer_state_for_test();
    pico_mm_xr::set_real_gipa(&mock_gipa);

    pico_mm_xr::TestConfigOverrides ov;
    ov.active = true;
    ov.mg_override_active = true;
    ov.mg_prop_override = "1,5:1:1000,7:2:1000"; // Pre-existing historical events before session starts
    ov.now_mono_ms_override = 1050;
    pico_mm_xr::set_test_config_overrides(ov);

    auto pfn_create = get_proc<PFN_xrCreateInstance>(XR_NULL_HANDLE, "xrCreateInstance");

    // Dependency check without XR_EXT_hand_interaction
    const char* bad_exts[] = {XR_EXT_HAND_TRACKING_EXTENSION_NAME, XR_META_HAND_TRACKING_MICROGESTURES_EXTENSION_NAME};
    XrInstanceCreateInfo bad_ci{};
    bad_ci.type = XR_TYPE_INSTANCE_CREATE_INFO;
    bad_ci.enabledExtensionCount = 2;
    bad_ci.enabledExtensionNames = bad_exts;
    XrInstance bad_inst = XR_NULL_HANDLE;
    CHECK(pfn_create(&bad_ci, &bad_inst) == XR_ERROR_EXTENSION_DEPENDENCY_NOT_ENABLED);

    const char* mg_exts[] = {
        XR_EXT_HAND_TRACKING_EXTENSION_NAME,
        XR_EXT_HAND_INTERACTION_EXTENSION_NAME,
        XR_META_HAND_TRACKING_MICROGESTURES_EXTENSION_NAME,
    };
    XrInstanceCreateInfo ci{};
    ci.type = XR_TYPE_INSTANCE_CREATE_INFO;
    ci.enabledExtensionCount = 3;
    ci.enabledExtensionNames = mg_exts;
    XrInstance inst = XR_NULL_HANDLE;
    CHECK(pfn_create(&ci, &inst) == XR_SUCCESS);

    auto pfn_cs    = get_proc<PFN_xrCreateSession>(inst, "xrCreateSession");
    auto pfn_cas   = get_proc<PFN_xrCreateActionSet>(inst, "xrCreateActionSet");
    auto pfn_ca    = get_proc<PFN_xrCreateAction>(inst, "xrCreateAction");
    auto pfn_sug   = get_proc<PFN_xrSuggestInteractionProfileBindings>(inst, "xrSuggestInteractionProfileBindings");
    auto pfn_att   = get_proc<PFN_xrAttachSessionActionSets>(inst, "xrAttachSessionActionSets");
    auto pfn_sync  = get_proc<PFN_xrSyncActions>(inst, "xrSyncActions");
    auto pfn_getb  = get_proc<PFN_xrGetActionStateBoolean>(inst, "xrGetActionStateBoolean");
    auto pfn_getf  = get_proc<PFN_xrGetActionStateFloat>(inst, "xrGetActionStateFloat");
    auto pfn_enum_src = get_proc<PFN_xrEnumerateBoundSourcesForAction>(inst, "xrEnumerateBoundSourcesForAction");
    auto pfn_loc   = get_proc<PFN_xrGetInputSourceLocalizedName>(inst, "xrGetInputSourceLocalizedName");
    CHECK(pfn_getf != nullptr);

    XrSession sess = 0;
    CHECK(pfn_cs(inst, nullptr, &sess) == XR_SUCCESS);

    XrActionSetCreateInfo asci_lo{XR_TYPE_ACTION_SET_CREATE_INFO, nullptr, "lo", "Lo", 1};
    XrActionSetCreateInfo asci_hi{XR_TYPE_ACTION_SET_CREATE_INFO, nullptr, "hi", "Hi", 10};
    XrActionSet aset = 0, aset_hi = 0;
    CHECK(pfn_cas(inst, &asci_lo, &aset) == XR_SUCCESS);
    CHECK(pfn_cas(inst, &asci_hi, &aset_hi) == XR_SUCCESS);

    const XrPath hand_subs[2] = {4, 5};
    auto make_action = [&](XrActionSet set, XrActionType t) {
        XrActionCreateInfo aci{};
        aci.type = XR_TYPE_ACTION_CREATE_INFO;
        aci.actionType = t;
        aci.countSubactionPaths = 2;
        aci.subactionPaths = hand_subs;
        XrAction a = 0;
        CHECK(pfn_ca(set, &aci, &a) == XR_SUCCESS);
        return a;
    };
    XrAction a_swipe_l = make_action(aset, XR_ACTION_TYPE_BOOLEAN_INPUT);
    XrAction a_swipe_r = make_action(aset, XR_ACTION_TYPE_BOOLEAN_INPUT);
    XrAction a_swipe_f = make_action(aset, XR_ACTION_TYPE_BOOLEAN_INPUT);
    XrAction a_swipe_b = make_action(aset, XR_ACTION_TYPE_BOOLEAN_INPUT);
    XrAction a_tap     = make_action(aset, XR_ACTION_TYPE_BOOLEAN_INPUT);
    XrAction a_float   = make_action(aset, XR_ACTION_TYPE_FLOAT_INPUT);
    XrAction a_pose    = make_action(aset, XR_ACTION_TYPE_POSE_INPUT);
    XrAction a_hi_tap  = make_action(aset_hi, XR_ACTION_TYPE_BOOLEAN_INPUT);

    // Pose action bound to microgesture path must return XR_ERROR_ACTION_TYPE_MISMATCH
    XrActionSuggestedBinding bad_bind[1] = {{a_pose, 20}};
    XrInteractionProfileSuggestedBinding bad_sb{XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING, nullptr, 10, 1, bad_bind};
    CHECK(pfn_sug(inst, &bad_sb) == XR_ERROR_ACTION_TYPE_MISMATCH);

    // Suggest native hand binding first, then replace with gesture-only suggestion -> prior native hand binding cleared!
    XrActionSuggestedBinding native_only[1] = {{a_tap, 11}};
    XrInteractionProfileSuggestedBinding native_sb{XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING, nullptr, 10, 1, native_only};
    CHECK(pfn_sug(inst, &native_sb) == XR_SUCCESS);
    CHECK(M.runtime_bound_sources[a_tap].size() == 1);

    XrActionSuggestedBinding mg_only[1] = {{a_tap, 25}}; // parent path without /click
    XrInteractionProfileSuggestedBinding mg_only_sb{XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING, nullptr, 10, 1, mg_only};
    CHECK(pfn_sug(inst, &mg_only_sb) == XR_SUCCESS);
    CHECK(M.last_suggest_count == 0);
    CHECK(M.runtime_bound_sources[a_tap].empty());

    // Mixed standard + microgesture bindings (including float action & parent paths without /click):
    // strips all MG bindings, forwards only standard 11 (pinch_ext/ready_ext)
    XrActionSuggestedBinding mixed[] = {
        {a_tap,     11}, // standard pinch_ext/ready_ext on left
        {a_swipe_l, 20}, {a_swipe_r, 21}, {a_swipe_f, 22}, {a_swipe_b, 23}, {a_tap, 25}, // left MG (25 = parent path)
        {a_swipe_l, 35}, {a_swipe_r, 31}, {a_swipe_f, 32}, {a_swipe_b, 33}, {a_tap, 34}, // right MG (35 = parent path)
        {a_float,   34}, // float input on right tap_thumb_meta/click (valid per OpenXR spec!)
        {a_hi_tap,  34}, // higher-priority action set on right tap_thumb_meta/click
    };
    XrInteractionProfileSuggestedBinding sb{XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING, nullptr, 10, 13, mixed};
    CHECK(pfn_sug(inst, &sb) == XR_SUCCESS);
    CHECK(!M.saw_mg_binding_in_runtime);
    CHECK(M.last_suggest_count == 1);

    const XrActionSet attach_sets[2] = {aset, aset_hi};
    XrSessionActionSetsAttachInfo att_ci{XR_TYPE_SESSION_ACTION_SETS_ATTACH_INFO, nullptr, 2, attach_sets};
    CHECK(pfn_att(sess, &att_ci) == XR_SUCCESS);

    // Re-suggesting microgesture bindings after action sets are attached MUST return XR_ERROR_ACTIONSETS_ALREADY_ATTACHED
    CHECK(pfn_sug(inst, &mg_only_sb) == XR_ERROR_ACTIONSETS_ALREADY_ATTACHED);

    // Enumerate bound sources returns runtime (11) + canonicalized synthetic MG paths (24, 34)
    XrBoundSourcesForActionEnumerateInfo bsei{XR_TYPE_BOUND_SOURCES_FOR_ACTION_ENUMERATE_INFO, nullptr, a_tap};
    uint32_t src_n = 0;
    CHECK(pfn_enum_src(sess, &bsei, 0, &src_n, nullptr) == XR_SUCCESS);
    CHECK(src_n == 3);
    XrPath src_buf[3] = {};
    CHECK(pfn_enum_src(sess, &bsei, 3, &src_n, src_buf) == XR_SUCCESS);
    bool has_canon_left_tap = false, has_canon_right_tap = false;
    for (uint32_t i = 0; i < src_n; ++i) {
        if (src_buf[i] == 24) has_canon_left_tap = true;  // 25 canonicalized to 24 (.../click)
        if (src_buf[i] == 34) has_canon_right_tap = true;
    }
    CHECK(has_canon_left_tap && has_canon_right_tap);

    // Inactive hand profile on left hand excludes left MG source from xrEnumerateBoundSourcesForAction
    M.current_profile[0] = 1; // pico4_controller on left
    CHECK(pfn_enum_src(sess, &bsei, 0, &src_n, nullptr) == XR_SUCCESS);
    CHECK(src_n == 2); // runtime 11 + right MG 34 (left MG 24 excluded!)
    M.current_profile[0] = 10; // restore hand_interaction_ext on left

    // Localized name works in English (default override) and Chinese (zh-CN)
    ov.locale_override = "en-US";
    pico_mm_xr::set_test_config_overrides(ov);
    XrInputSourceLocalizedNameGetInfo lni{
        XR_TYPE_INPUT_SOURCE_LOCALIZED_NAME_GET_INFO, nullptr, 34,
        XR_INPUT_SOURCE_LOCALIZED_NAME_USER_PATH_BIT | XR_INPUT_SOURCE_LOCALIZED_NAME_COMPONENT_BIT};
    char name_buf[128] = {};
    uint32_t name_n = 0;
    CHECK(pfn_loc(sess, &lni, sizeof(name_buf), &name_n, name_buf) == XR_SUCCESS);
    CHECK(std::strcmp(name_buf, "Right Hand Thumb Tap") == 0);

    ov.locale_override = "zh-CN";
    pico_mm_xr::set_test_config_overrides(ov);
    std::memset(name_buf, 0, sizeof(name_buf));
    CHECK(pfn_loc(sess, &lni, sizeof(name_buf), &name_n, name_buf) == XR_SUCCESS);
    CHECK(std::strcmp(name_buf, "\xE5\x8F\xB3\xE6\x89\x8B \xE6\x8B\x87\xE6\x8C\x87\xE8\xBD\xBB\xE7\x82\xB9") == 0);

    XrActiveActionSet aas{aset, XR_NULL_PATH};
    XrActionsSyncInfo sync_ci{XR_TYPE_ACTIONS_SYNC_INFO, nullptr, 1, &aas};

    auto read_bool = [&](XrAction a, XrPath sub) {
        XrActionStateGetInfo gi{XR_TYPE_ACTION_STATE_GET_INFO, nullptr, a, sub};
        XrActionStateBoolean st{XR_TYPE_ACTION_STATE_BOOLEAN, nullptr, XR_FALSE, XR_FALSE, 0, XR_FALSE};
        CHECK(pfn_getb(sess, &gi, &st) == XR_SUCCESS);
        return st;
    };
    auto read_float = [&](XrAction a, XrPath sub) {
        XrActionStateGetInfo gi{XR_TYPE_ACTION_STATE_GET_INFO, nullptr, a, sub};
        XrActionStateFloat st{XR_TYPE_ACTION_STATE_FLOAT, nullptr, 0.0f, XR_FALSE, 0, XR_FALSE};
        CHECK(pfn_getf(sess, &gi, &st) == XR_SUCCESS);
        return st;
    };

    // Frame 1 (baseline sync): historical seq=5/7 MUST NOT fire spuriously!
    CHECK(pfn_sync(sess, &sync_ci) == XR_SUCCESS);
    auto st = read_bool(a_swipe_r, 4);
    CHECK(st.isActive == XR_TRUE && st.currentState == XR_FALSE && st.changedSinceLastSync == XR_FALSE);
    auto sf = read_float(a_float, 5);
    CHECK(sf.isActive == XR_TRUE && sf.currentState == 0.0f && sf.changedSinceLastSync == XR_FALSE);

    // Frame 2: Left hand emits class 1 (SwipeTip -> swipe_right_meta), Right hand emits class 1 (SwipeTip -> swipe_left_meta)!
    ov.mg_prop_override = "1,6:1:1100,8:1:1100";
    ov.now_mono_ms_override = 1120;
    pico_mm_xr::set_test_config_overrides(ov);
    CHECK(pfn_sync(sess, &sync_ci) == XR_SUCCESS);

    auto st_lr = read_bool(a_swipe_r, 4); // Left swipe_right -> TRUE!
    auto st_ll = read_bool(a_swipe_l, 4); // Left swipe_left -> FALSE
    auto st_rl = read_bool(a_swipe_l, 5); // Right swipe_left -> TRUE!
    auto st_rr = read_bool(a_swipe_r, 5); // Right swipe_right -> FALSE
    auto st_sl_any = read_bool(a_swipe_l, XR_NULL_PATH); // Combined swipe_left -> TRUE (from right!)
    CHECK(st_lr.isActive == XR_TRUE && st_lr.currentState == XR_TRUE && st_lr.changedSinceLastSync == XR_TRUE);
    CHECK(st_ll.currentState == XR_FALSE);
    CHECK(st_rl.isActive == XR_TRUE && st_rl.currentState == XR_TRUE && st_rl.changedSinceLastSync == XR_TRUE);
    CHECK(st_rr.currentState == XR_FALSE);
    CHECK(st_sl_any.isActive == XR_TRUE && st_sl_any.currentState == XR_TRUE && st_sl_any.changedSinceLastSync == XR_TRUE);

    // Frame 3: Left emits class 2 (SwipeKnuckle -> swipe_left_meta) while Right stops ->
    // Combined XR_NULL_PATH for a_swipe_l stays TRUE, so changedSinceLastSync MUST be FALSE (no spurious edge)!
    ov.mg_prop_override = "1,7:2:1140,8:1:1100";
    ov.now_mono_ms_override = 1150;
    pico_mm_xr::set_test_config_overrides(ov);
    CHECK(pfn_sync(sess, &sync_ci) == XR_SUCCESS);
    st_lr = read_bool(a_swipe_r, 4);
    CHECK(st_lr.currentState == XR_FALSE && st_lr.changedSinceLastSync == XR_TRUE);
    st_ll = read_bool(a_swipe_l, 4);
    CHECK(st_ll.currentState == XR_TRUE && st_ll.changedSinceLastSync == XR_TRUE);
    st_sl_any = read_bool(a_swipe_l, XR_NULL_PATH);
    CHECK(st_sl_any.currentState == XR_TRUE && st_sl_any.changedSinceLastSync == XR_FALSE);

    // Frame 4: Steady idle -> a_swipe_l falls to FALSE with changedSinceLastSync == TRUE
    ov.now_mono_ms_override = 1170;
    pico_mm_xr::set_test_config_overrides(ov);
    CHECK(pfn_sync(sess, &sync_ci) == XR_SUCCESS);
    st_lr = read_bool(a_swipe_r, 4);
    CHECK(st_lr.currentState == XR_FALSE && st_lr.changedSinceLastSync == XR_FALSE);
    st_sl_any = read_bool(a_swipe_l, XR_NULL_PATH);
    CHECK(st_sl_any.currentState == XR_FALSE && st_sl_any.changedSinceLastSync == XR_TRUE);

    // Frame 5: Right ThumbTap (class 5 -> tap_thumb_meta) with ONLY aset active -> a_tap & a_float both fire!
    ov.mg_prop_override = "1,7:2:1140,9:5:1200";
    ov.now_mono_ms_override = 1210;
    pico_mm_xr::set_test_config_overrides(ov);
    CHECK(pfn_sync(sess, &sync_ci) == XR_SUCCESS);
    CHECK(read_bool(a_tap, 5).currentState == XR_TRUE);
    sf = read_float(a_float, 5);
    CHECK(sf.isActive == XR_TRUE && std::fabs(sf.currentState - 1.0f) < 1e-4f && sf.changedSinceLastSync == XR_TRUE);

    // Frame 6: Both aset (prio 1) and aset_hi (prio 10) active -> right tap_thumb_meta suppressed on low-prio aset!
    XrActiveActionSet both_aas[2] = {{aset, XR_NULL_PATH}, {aset_hi, XR_NULL_PATH}};
    XrActionsSyncInfo both_sync{XR_TYPE_ACTIONS_SYNC_INFO, nullptr, 2, both_aas};
    ov.mg_prop_override = "1,7:2:1140,10:5:1230";
    ov.now_mono_ms_override = 1240;
    pico_mm_xr::set_test_config_overrides(ov);
    CHECK(pfn_sync(sess, &both_sync) == XR_SUCCESS);
    CHECK(read_bool(a_hi_tap, 5).isActive == XR_TRUE && read_bool(a_hi_tap, 5).currentState == XR_TRUE);
    auto st_lo_tap = read_bool(a_tap, 5);
    CHECK(st_lo_tap.isActive == XR_FALSE && st_lo_tap.currentState == XR_FALSE);
    sf = read_float(a_float, 5);
    CHECK(sf.isActive == XR_FALSE && sf.currentState == 0.0f);

    // Frame 7: Focus loss (XR_SESSION_NOT_FOCUSED) resets edge history even if app does NOT query state while unfocused!
    ov.mg_prop_override = "1,8:3:1260,10:5:1230"; // pulse swipe_f on left
    ov.now_mono_ms_override = 1270;
    pico_mm_xr::set_test_config_overrides(ov);
    CHECK(pfn_sync(sess, &sync_ci) == XR_SUCCESS);
    CHECK(read_bool(a_swipe_f, 4).currentState == XR_TRUE);

    M.sync_return = XR_SESSION_NOT_FOCUSED;
    ov.now_mono_ms_override = 1280;
    pico_mm_xr::set_test_config_overrides(ov);
    CHECK(pfn_sync(sess, &sync_ci) == XR_SESSION_NOT_FOCUSED);
    // Intentionally skip read_bool(a_swipe_f, 4) while unfocused!

    M.sync_return = XR_SUCCESS;
    ov.now_mono_ms_override = 1290;
    pico_mm_xr::set_test_config_overrides(ov);
    CHECK(pfn_sync(sess, &sync_ci) == XR_SUCCESS);
    auto st_after_unfocus = read_bool(a_swipe_f, 4);
    CHECK(st_after_unfocus.isActive == XR_TRUE && st_after_unfocus.currentState == XR_FALSE &&
          st_after_unfocus.changedSinceLastSync == XR_FALSE && st_after_unfocus.lastChangeTime == 0);

    // Frame 8: Controller profile active on left hand -> left MG inactive even with Quest engine active
    M.current_profile[0] = 1; // pico4_controller on left
    ov.mg_prop_override = "1,9:3:1300,10:5:1230";
    ov.now_mono_ms_override = 1305;
    pico_mm_xr::set_test_config_overrides(ov);
    CHECK(pfn_sync(sess, &sync_ci) == XR_SUCCESS);
    auto st_ctrl_left = read_bool(a_swipe_f, 4);
    CHECK(st_ctrl_left.isActive == XR_FALSE && st_ctrl_left.currentState == XR_FALSE);
    M.current_profile[0] = 10;

    // Frame 9: Stock engine active (0) -> isActive becomes XR_FALSE and events do not fire
    ov.mg_prop_override = "0,10:3:1320,11:4:1320";
    ov.now_mono_ms_override = 1325;
    pico_mm_xr::set_test_config_overrides(ov);
    CHECK(pfn_sync(sess, &sync_ci) == XR_SUCCESS);
    auto st_stock = read_bool(a_swipe_f, 4);
    CHECK(st_stock.isActive == XR_FALSE && st_stock.currentState == XR_FALSE);

    // Kill-switch test: hand_ext_enabled=false hides 3 hand extensions while keeping multimodal
    ov.hand_ext_enabled = false;
    ov.multimodal_ext_enabled = true;
    pico_mm_xr::set_test_config_overrides(ov);
    uint32_t kcount = 0;
    auto pfn_enum = get_proc<PFN_xrEnumerateInstanceExtensionProperties>(XR_NULL_HANDLE, "xrEnumerateInstanceExtensionProperties");
    CHECK(pfn_enum(nullptr, 0, &kcount, nullptr) == XR_SUCCESS);
    CHECK(kcount == 3); // 2 native + 1 multimodal only

    CHECK(get_proc<PFN_xrDestroyInstance>(inst, "xrDestroyInstance")(inst) == XR_SUCCESS);
}

// Helper to write a minimal valid uncompressed (STORED) ZIP archive for cross-platform mesh tests.
struct SynthZipEntry {
    std::string          name;
    std::vector<uint8_t> data;
};

void push_u16(std::vector<uint8_t>& b, uint16_t v) {
    b.push_back(static_cast<uint8_t>(v & 0xFF));
    b.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
}
void push_u32(std::vector<uint8_t>& b, uint32_t v) {
    b.push_back(static_cast<uint8_t>(v & 0xFF));
    b.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
    b.push_back(static_cast<uint8_t>((v >> 16) & 0xFF));
    b.push_back(static_cast<uint8_t>((v >> 24) & 0xFF));
}
void push_i32(std::vector<uint8_t>& b, int32_t v) {
    uint32_t u = 0;
    std::memcpy(&u, &v, sizeof(u));
    push_u32(b, u);
}
void push_f32(std::vector<uint8_t>& b, float v) {
    uint32_t u = 0;
    std::memcpy(&u, &v, sizeof(u));
    push_u32(b, u);
}

bool write_stored_zip(const std::string& path, const std::vector<SynthZipEntry>& entries) {
    std::vector<uint8_t> out;
    std::vector<uint32_t> local_offs;
    local_offs.reserve(entries.size());

    for (const auto& e : entries) {
        local_offs.push_back(static_cast<uint32_t>(out.size()));
        push_u32(out, 0x04034B50u); // local file header sig
        push_u16(out, 20);          // version needed
        push_u16(out, 0);           // flags
        push_u16(out, 0);           // method = STORED
        push_u16(out, 0);           // time
        push_u16(out, 0);           // date
        push_u32(out, 0);           // crc32 (unused by reader)
        push_u32(out, static_cast<uint32_t>(e.data.size()));
        push_u32(out, static_cast<uint32_t>(e.data.size()));
        push_u16(out, static_cast<uint16_t>(e.name.size()));
        push_u16(out, 0);           // extra len
        out.insert(out.end(), e.name.begin(), e.name.end());
        out.insert(out.end(), e.data.begin(), e.data.end());
    }

    const uint32_t cd_off = static_cast<uint32_t>(out.size());
    for (size_t i = 0; i < entries.size(); ++i) {
        const auto& e = entries[i];
        push_u32(out, 0x02014B50u); // central dir sig
        push_u16(out, 20);          // version made
        push_u16(out, 20);          // version needed
        push_u16(out, 0);           // flags
        push_u16(out, 0);           // method = STORED
        push_u16(out, 0);           // time
        push_u16(out, 0);           // date
        push_u32(out, 0);           // crc32
        push_u32(out, static_cast<uint32_t>(e.data.size()));
        push_u32(out, static_cast<uint32_t>(e.data.size()));
        push_u16(out, static_cast<uint16_t>(e.name.size()));
        push_u16(out, 0);           // extra
        push_u16(out, 0);           // comment
        push_u16(out, 0);           // disk start
        push_u16(out, 0);           // int attr
        push_u32(out, 0);           // ext attr
        push_u32(out, local_offs[i]);
        out.insert(out.end(), e.name.begin(), e.name.end());
    }
    const uint32_t cd_size = static_cast<uint32_t>(out.size()) - cd_off;

    push_u32(out, 0x06054B50u); // EOCD
    push_u16(out, 0);
    push_u16(out, 0);
    push_u16(out, static_cast<uint16_t>(entries.size()));
    push_u16(out, static_cast<uint16_t>(entries.size()));
    push_u32(out, cd_size);
    push_u32(out, cd_off);
    push_u16(out, 0);

    std::FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) return false;
    const bool ok = (std::fwrite(out.data(), 1, out.size(), f) == out.size());
    std::fclose(f);
    return ok;
}

std::string build_synthetic_hand_apk() {
    static constexpr const char* kNames[26] = {
        "palm", "wrist",
        "thumb_metacarpal", "thumb_proximal", "thumb_distal", "thumb_tip",
        "index_metacarpal", "index_proximal", "index_intermediate", "index_distal", "index_tip",
        "middle_metacarpal", "middle_proximal", "middle_intermediate", "middle_distal", "middle_tip",
        "ring_metacarpal", "ring_proximal", "ring_intermediate", "ring_distal", "ring_tip",
        "little_metacarpal", "little_proximal", "little_intermediate", "little_distal", "little_tip",
    };
    static constexpr int32_t kParents[26] = {
        1, -1, 1, 2, 3, 4,
        1, 6, 7, 8, 9,
        1, 11, 12, 13, 14,
        1, 16, 17, 18, 19,
        1, 21, 22, 23, 24,
    };

    std::vector<SynthZipEntry> entries;
    for (int side = 0; side < 2; ++side) {
        const std::string base = (side == 0)
            ? "assets/mesh/HAND_L_OpenXR.MESH/"
            : "assets/mesh/HAND_R_OpenXR.MESH/";
        const std::string pref = (side == 0) ? "left_" : "right_";

        // 2 triangles (6 unshared vertices -> 4 unique vertices after deduplication).
        std::vector<uint8_t> face, normal, uv, weight, skel;
        push_u32(face, 2);
        push_u32(face, 0);
        for (uint32_t i = 0; i < 6; ++i) push_u32(face, i);

        // 4 unique corners; tri 0 = (0,1,2), tri 1 = (0,2,3) -> 6 source vertices
        const float sign_x = (side == 0) ? -1.0f : 1.0f; // model space: left thumb -X -> output +X
        const float vpos[4][3] = {
            {0.0f, 0.0f, 0.01f},
            {sign_x * 0.04f, -0.05f, 0.01f},
            {0.0f, -0.18f, 0.01f},
            {-sign_x * 0.04f, -0.05f, -0.01f},
        };
        const int tri_v[6] = {0, 1, 2, 0, 2, 3};

        push_u32(normal, 6);
        push_u32(uv, 6);
        push_u32(weight, 6);
        for (int k = 0; k < 6; ++k) {
            const int vi = tri_v[k];
            push_f32(normal, 0.0f);
            push_f32(normal, 0.0f);
            push_f32(normal, 1.0f); // model +Z -> G -> output +Y

            push_f32(uv, static_cast<float>(vi) * 0.25f);
            push_f32(uv, 0.5f);

            push_f32(weight, vpos[vi][0]);
            push_f32(weight, vpos[vi][1]);
            push_f32(weight, vpos[vi][2]);
            weight.push_back(3); // 3 valid influences, 4th slot holds junk
            push_u16(weight, 1); push_f32(weight, 0.5f);  // wrist
            push_u16(weight, 0); push_f32(weight, 0.3f);  // palm
            push_u16(weight, 5); push_f32(weight, 0.2f);  // thumb_tip
            push_u16(weight, 999); push_f32(weight, 99.0f); // junk beyond n
        }

        // Skeleton: 13-byte header + 26 * 204-byte records + 4-byte trailer.
        // Model-space wrist bind rows so G @ (LOCAL_TO_JOINT @ axes)^T == Identity:
        //   row 0 = ( +0.01,  0,     0    ) -> L2J(-1) -> (-1, 0, 0) -> G -> (+1, 0, 0)
        //   row 1 = (  0,     0,    +0.01 ) -> L2J(+1) -> ( 0, 0,+1) -> G -> ( 0,+1, 0)
        //   row 2 = (  0,    -0.01,  0    ) -> L2J(-1) -> ( 0,+1, 0) -> G -> ( 0, 0,+1)
        push_u32(skel, 26);
        push_u32(skel, 1);
        push_u32(skel, 2);
        skel.push_back(1);
        for (uint32_t j = 0; j < 26; ++j) {
            std::string bname = pref + kNames[j];
            for (size_t c = 0; c < 32; ++c) {
                uint16_t ch = (c < bname.size()) ? static_cast<uint8_t>(bname[c]) : 0;
                push_u16(skel, ch);
            }
            push_i32(skel, kParents[j]);
            push_u32(skel, 0);
            push_u32(skel, j + 100);
            const float bx = (j == 5) ? (sign_x * 0.05f) : 0.0f;
            const float by = (j == 1) ? 0.0f : -0.01f * static_cast<float>(j);
            const float bz = 0.0f;
            const float bind[16] = {
                0.01f, 0.0f,  0.0f,  0.0f,
                0.0f,  0.0f,  0.01f, 0.0f,
                0.0f, -0.01f, 0.0f,  0.0f,
                bx,    by,    bz,    1.0f,
            };
            for (float f : bind) push_f32(skel, f);
            for (int m = 0; m < 16; ++m) push_f32(skel, (m % 5 == 0) ? 1.0f : 0.0f);
        }
        push_f32(skel, 1.0f);

        entries.push_back({base + "face", std::move(face)});
        entries.push_back({base + "normal", std::move(normal)});
        entries.push_back({base + "uv_0", std::move(uv)});
        entries.push_back({base + "weight", std::move(weight)});
        entries.push_back({base + "skeleton/skeleton", std::move(skel)});
    }

#ifdef __ANDROID__
    const std::string path = "/data/local/tmp/phe_synth_mesh_test.apk";
#elif defined(_WIN32)
    const char* tmp = std::getenv("TEMP");
    const std::string path = std::string(tmp ? tmp : ".") + "\\phe_synth_mesh_test.apk";
#else
    const std::string path = "/tmp/phe_synth_mesh_test.apk";
#endif
    CHECK(write_stored_zip(path, entries));
    return path;
}

void test_fb_hand_tracking_mesh() {
    reset_mock();
    pico_mm_xr::reset_layer_state_for_test();
    pico_mm_xr::set_real_gipa(&mock_gipa);

    const std::string synth_apk = build_synthetic_hand_apk();
    pico_mm_xr::TestConfigOverrides ov;
    ov.active = true;
    ov.hand_ext_enabled = true;
    ov.mesh_apk_override_active = true;
    ov.mesh_apk_path_override = synth_apk;
    pico_mm_xr::set_test_config_overrides(ov);

    // 1. Enumeration advertises XR_FB_hand_tracking_mesh v3 when mesh APK is available.
    auto pfn_enum = get_proc<PFN_xrEnumerateInstanceExtensionProperties>(XR_NULL_HANDLE, "xrEnumerateInstanceExtensionProperties");
    uint32_t count = 0;
    CHECK(pfn_enum(nullptr, 0, &count, nullptr) == XR_SUCCESS);
    std::vector<XrExtensionProperties> exts(count);
    for (auto& e : exts) e.type = XR_TYPE_EXTENSION_PROPERTIES;
    CHECK(pfn_enum(nullptr, count, &count, exts.data()) == XR_SUCCESS);
    bool found_mesh_v3 = false;
    for (const auto& e : exts) {
        if (std::strcmp(e.extensionName, XR_FB_HAND_TRACKING_MESH_EXTENSION_NAME) == 0 &&
            e.extensionVersion == XR_FB_hand_tracking_mesh_SPEC_VERSION) {
            found_mesh_v3 = true;
        }
    }
    CHECK(found_mesh_v3);

    // 2. Dependency enforcement: XR_FB_hand_tracking_mesh without XR_EXT_hand_tracking -> DEPENDENCY_NOT_ENABLED.
    auto pfn_create = get_proc<PFN_xrCreateInstance>(XR_NULL_HANDLE, "xrCreateInstance");
    const char* bad_exts[] = {XR_FB_HAND_TRACKING_MESH_EXTENSION_NAME};
    XrInstanceCreateInfo bad_ci{};
    bad_ci.type = XR_TYPE_INSTANCE_CREATE_INFO;
    bad_ci.enabledExtensionCount = 1;
    bad_ci.enabledExtensionNames = bad_exts;
    XrInstance bad_inst = XR_NULL_HANDLE;
    CHECK(pfn_create(&bad_ci, &bad_inst) == XR_ERROR_EXTENSION_DEPENDENCY_NOT_ENABLED);

    // 3. Instance WITHOUT XR_FB_hand_tracking_mesh rejects xrGetHandMeshFB lookup.
    const char* plain_exts[] = {XR_EXT_HAND_TRACKING_EXTENSION_NAME};
    XrInstanceCreateInfo plain_ci{};
    plain_ci.type = XR_TYPE_INSTANCE_CREATE_INFO;
    plain_ci.enabledExtensionCount = 1;
    plain_ci.enabledExtensionNames = plain_exts;
    XrInstance plain_inst = XR_NULL_HANDLE;
    CHECK(pfn_create(&plain_ci, &plain_inst) == XR_SUCCESS);
    PFN_xrVoidFunction fn = nullptr;
    CHECK(pico_mm_xr::mm_xrGetInstanceProcAddr(plain_inst, "xrGetHandMeshFB", &fn) == XR_ERROR_FUNCTION_UNSUPPORTED);
    CHECK(fn == nullptr);
    CHECK(get_proc<PFN_xrDestroyInstance>(plain_inst, "xrDestroyInstance")(plain_inst) == XR_SUCCESS);

    // 4. Instance WITH XR_EXT_hand_tracking + XR_FB_hand_tracking_mesh succeeds and strips extension downstream.
    const char* mesh_exts[] = {XR_EXT_HAND_TRACKING_EXTENSION_NAME, XR_FB_HAND_TRACKING_MESH_EXTENSION_NAME};
    XrInstanceCreateInfo mci{};
    mci.type = XR_TYPE_INSTANCE_CREATE_INFO;
    mci.enabledExtensionCount = 2;
    mci.enabledExtensionNames = mesh_exts;
    XrInstance inst = XR_NULL_HANDLE;
    CHECK(pfn_create(&mci, &inst) == XR_SUCCESS);

    auto pfn_mesh = get_proc<PFN_xrGetHandMeshFB>(inst, "xrGetHandMeshFB");
    CHECK(pfn_mesh != nullptr);
    auto pfn_cs = get_proc<PFN_xrCreateSession>(inst, "xrCreateSession");
    auto pfn_cht = get_proc<PFN_xrCreateHandTrackerEXT>(inst, "xrCreateHandTrackerEXT");
    auto pfn_lht = get_proc<PFN_xrLocateHandJointsEXT>(inst, "xrLocateHandJointsEXT");

    XrSession sess = XR_NULL_HANDLE;
    CHECK(pfn_cs(inst, nullptr, &sess) == XR_SUCCESS);
    XrHandTrackerEXT ht_l = XR_NULL_HANDLE, ht_r = XR_NULL_HANDLE;
    XrHandTrackerCreateInfoEXT htci{XR_TYPE_HAND_TRACKER_CREATE_INFO_EXT, nullptr, XR_HAND_LEFT_EXT, 0};
    CHECK(pfn_cht(sess, &htci, &ht_l) == XR_SUCCESS);
    htci.hand = XR_HAND_RIGHT_EXT;
    CHECK(pfn_cht(sess, &htci, &ht_r) == XR_SUCCESS);

    // 5. Two-call idiom & validation checks.
    XrHandTrackingMeshFB m{};
    m.type = XR_TYPE_HAND_TRACKING_MESH_FB;
    CHECK(pfn_mesh(ht_l, &m) == XR_SUCCESS);
    CHECK(m.jointCountOutput == 26);
    CHECK(m.vertexCountOutput == 4);
    CHECK(m.indexCountOutput == 6);

    // Bad type -> VALIDATION_FAILURE
    XrHandTrackingMeshFB bad_m = m;
    bad_m.type = XR_TYPE_SYSTEM_PROPERTIES;
    CHECK(pfn_mesh(ht_l, &bad_m) == XR_ERROR_VALIDATION_FAILURE);

    // Insufficient vertex capacity -> SIZE_INSUFFICIENT
    XrHandTrackingMeshFB small_m{};
    small_m.type = XR_TYPE_HAND_TRACKING_MESH_FB;
    small_m.vertexCapacityInput = 2;
    CHECK(pfn_mesh(ht_l, &small_m) == XR_ERROR_SIZE_INSUFFICIENT);
    CHECK(small_m.vertexCountOutput == 4);

    // Non-zero capacity with null buffer -> VALIDATION_FAILURE
    XrHandTrackingMeshFB null_m{};
    null_m.type = XR_TYPE_HAND_TRACKING_MESH_FB;
    null_m.indexCapacityInput = 6;
    null_m.indices = nullptr;
    CHECK(pfn_mesh(ht_l, &null_m) == XR_ERROR_VALIDATION_FAILURE);

    // Full valid copy for both left and right hands.
    for (int side = 0; side < 2; ++side) {
        std::vector<XrPosef> poses(26);
        std::vector<float> radii(26);
        std::vector<XrHandJointEXT> parents(26);
        std::vector<XrVector3f> pos(4), nrm(4);
        std::vector<XrVector2f> uvs(4);
        std::vector<XrVector4sFB> bi(4);
        std::vector<XrVector4f> bw(4);
        std::vector<int16_t> idx(6);

        XrHandTrackingMeshFB fm{};
        fm.type = XR_TYPE_HAND_TRACKING_MESH_FB;
        fm.jointCapacityInput = 26;
        fm.jointBindPoses = poses.data();
        fm.jointRadii = radii.data();
        fm.jointParents = parents.data();
        fm.vertexCapacityInput = 4;
        fm.vertexPositions = pos.data();
        fm.vertexNormals = nrm.data();
        fm.vertexUVs = uvs.data();
        fm.vertexBlendIndices = bi.data();
        fm.vertexBlendWeights = bw.data();
        fm.indexCapacityInput = 6;
        fm.indices = idx.data();

        CHECK(pfn_mesh(side == 0 ? ht_l : ht_r, &fm) == XR_SUCCESS);
        CHECK(parents[XR_HAND_JOINT_WRIST_EXT] == XR_HAND_JOINT_MAX_ENUM_EXT);
        CHECK(parents[XR_HAND_JOINT_PALM_EXT] == static_cast<XrHandJointEXT>(XR_HAND_JOINT_WRIST_EXT));
        // Wrist bind pose == identity
        const XrPosef& wp = poses[XR_HAND_JOINT_WRIST_EXT];
        CHECK(std::fabs(wp.orientation.x) < 1e-4f && std::fabs(wp.orientation.y) < 1e-4f &&
              std::fabs(wp.orientation.z) < 1e-4f && std::fabs(wp.orientation.w - 1.0f) < 1e-4f);
        CHECK(std::fabs(wp.position.x) < 1e-5f && std::fabs(wp.position.y) < 1e-5f &&
              std::fabs(wp.position.z) < 1e-5f);
        // Thumb tip on +X for left, -X for right
        const float tx = poses[XR_HAND_JOINT_THUMB_TIP_EXT].position.x;
        CHECK(side == 0 ? (tx > 0.04f) : (tx < -0.04f));
        // Normals transformed (+Z -> +Y) and weights sum to 1 across 3 influences
        CHECK(std::fabs(nrm[0].y - 1.0f) < 1e-4f);
        CHECK(bi[0].x == 1 && bi[0].y == 0 && bi[0].z == 5 && bi[0].w == 0);
        const float wsum = bw[0].x + bw[0].y + bw[0].z + bw[0].w;
        CHECK(std::fabs(wsum - 1.0f) < 1e-5f && std::fabs(bw[0].z - 0.2f) < 1e-5f);
        CHECK(idx[0] == 0 && idx[1] == 1 && idx[2] == 2 && idx[3] == 0 && idx[4] == 2 && idx[5] == 3);
    }

    // 6. XrHandTrackingScaleFB in xrLocateHandJointsEXT: unlinked before runtime, relinked & filled after.
    M.saw_unknown_locate_struct = false;
    XrHandJointLocationEXT joints[26] = {};
    XrHandTrackingScaleFB scale{};
    scale.type = XR_TYPE_HAND_TRACKING_SCALE_FB;
    scale.overrideHandScale = XR_FALSE;
    scale.overrideValueInput = 1.25f;
    XrHandJointLocationsEXT locs{XR_TYPE_HAND_JOINT_LOCATIONS_EXT, &scale, XR_FALSE, 26, joints};
    XrHandJointsLocateInfoEXT li{XR_TYPE_HAND_JOINTS_LOCATE_INFO_EXT, nullptr, 1, 1000};
    CHECK(pfn_lht(ht_l, &li, &locs) == XR_SUCCESS);
    CHECK(!M.saw_unknown_locate_struct);
    CHECK(locs.next == &scale);
    CHECK(std::fabs(scale.sensorOutput - 1.0f) < 1e-5f);
    CHECK(std::fabs(scale.currentOutput - 1.0f) < 1e-5f);

    scale.overrideHandScale = XR_TRUE;
    scale.overrideValueInput = 1.25f;
    CHECK(pfn_lht(ht_l, &li, &locs) == XR_SUCCESS);
    CHECK(!M.saw_unknown_locate_struct);
    CHECK(std::fabs(scale.sensorOutput - 1.0f) < 1e-5f);
    CHECK(std::fabs(scale.currentOutput - 1.25f) < 1e-5f);

    // 7. Kill-switch hides XR_FB_hand_tracking_mesh and rejects xrCreateInstance.
    ov.hand_ext_enabled = false;
    pico_mm_xr::set_test_config_overrides(ov);
    XrInstance kill_inst = XR_NULL_HANDLE;
    CHECK(pfn_create(&mci, &kill_inst) == XR_ERROR_EXTENSION_NOT_PRESENT);

    CHECK(get_proc<PFN_xrDestroyInstance>(inst, "xrDestroyInstance")(inst) == XR_SUCCESS);
    std::remove(synth_apk.c_str());

#ifdef __ANDROID__
    // 8. On-device live verification against real /system/priv-app/XRShell/XRShell.apk (if present).
    if (std::FILE* probe = std::fopen(pico_mm_xr::kDefaultXrshellApkPath, "rb")) {
        std::fclose(probe);
        pico_mm_xr::HandMeshSet real_set;
        CHECK(pico_mm_xr::load_xrshell_hand_meshes_from_apk(pico_mm_xr::kDefaultXrshellApkPath, real_set));
        CHECK(real_set.loaded);
        for (int side = 0; side < 2; ++side) {
            const auto& hm = real_set.hand[side];
            CHECK(hm.valid());
            CHECK(hm.joint_bind_poses.size() == 26);
            CHECK(hm.vertex_positions.size() == 1361);
            CHECK(hm.indices.size() == 8154);
            CHECK(hm.joint_parents[XR_HAND_JOINT_WRIST_EXT] == XR_HAND_JOINT_MAX_ENUM_EXT);
            const XrPosef& wp = hm.joint_bind_poses[XR_HAND_JOINT_WRIST_EXT];
            CHECK(std::fabs(wp.orientation.x) < 1e-4f && std::fabs(wp.orientation.y) < 1e-4f &&
                  std::fabs(wp.orientation.z) < 1e-4f && std::fabs(wp.orientation.w - 1.0f) < 1e-4f);
            CHECK(std::fabs(wp.position.x) < 1e-5f && std::fabs(wp.position.y) < 1e-5f &&
                  std::fabs(wp.position.z) < 1e-5f);
            const float thumb_x = hm.joint_bind_poses[XR_HAND_JOINT_THUMB_TIP_EXT].position.x;
            CHECK(side == 0 ? (thumb_x > 0.02f) : (thumb_x < -0.02f));
            for (float r : hm.joint_radii) {
                CHECK(std::isfinite(r) && r > 0.003f && r < 0.035f);
            }
            for (size_t v = 0; v < hm.vertex_positions.size(); ++v) {
                const auto& w = hm.vertex_blend_weights[v];
                const float ws = w.x + w.y + w.z + w.w;
                CHECK(std::isfinite(ws) && std::fabs(ws - 1.0f) < 1e-4f);
                const auto& n = hm.vertex_normals[v];
                const float nl = std::sqrt(n.x * n.x + n.y * n.y + n.z * n.z);
                CHECK(std::isfinite(nl) && std::fabs(nl - 1.0f) < 1e-3f);
            }
            for (int16_t idx_val : hm.indices) {
                CHECK(idx_val >= 0 && idx_val < static_cast<int16_t>(hm.vertex_positions.size()));
            }
        }
        std::printf("LIVE XRShell.apk hand mesh verified: L=%zu v/%zu tri, R=%zu v/%zu tri\n",
                    real_set.hand[0].vertex_positions.size(), real_set.hand[0].indices.size() / 3,
                    real_set.hand[1].vertex_positions.size(), real_set.hand[1].indices.size() / 3);
    }
#endif
}

} // namespace

int main() {
    test_extension_enum_and_gating();
    test_multimodal_lifecycle_and_suppression();
    test_fb_aim_and_xrshell_compat();
    test_hand_tracking_data_source();
    test_meta_microgestures();
    test_fb_hand_tracking_mesh();
    if (g_failures == 0) {
        std::printf("ALL mm_layer_test CHECKS PASSED!\n");
        return 0;
    }
    std::fprintf(stderr, "mm_layer_test FAILED with %d errors\n", g_failures);
    return 1;
}
