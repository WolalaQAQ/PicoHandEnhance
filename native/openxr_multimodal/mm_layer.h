#pragma once

#include <string>

#include "openxr_min.h"

namespace pico_mm_xr {

// Install the underlying runtime's xrGetInstanceProcAddr.
void set_real_gipa(PFN_xrGetInstanceProcAddr real_gipa);

// Reset all internal layer state (for unit tests).
void reset_layer_state_for_test();

// Optional config overrides for unit tests (when active, override sysprops).
struct TestConfigOverrides {
    bool        active = false;
    bool        suppress_held = true;
    float       suppress_on_m = 0.13f;
    float       suppress_off_m = 0.16f;
    int         active_input_prop = -1; // -1 = unknown, 0 = controller, 1 = hand
    bool        multimodal_ext_enabled = true;
    bool        hand_ext_enabled = true;
    bool        mg_override_active = false;
    std::string mg_prop_override;       // e.g. "1,2:1:5000,0:0:0"
    int64_t     now_mono_ms_override = 0;
    std::string locale_override;        // e.g. "zh-CN" or "en-US"
    std::string dominant_hand_override; // e.g. "left" or "right"
    std::string menu_gesture_override;  // e.g. "pico", "quest", or "off"
    bool        mesh_apk_override_active = false;
    std::string mesh_apk_path_override; // empty = unavailable, or path to synthetic/real APK
};
void set_test_config_overrides(const TestConfigOverrides& cfg);

// Wrapped xrGetInstanceProcAddr entry point exposed to OpenXR loaders.
XRAPI_ATTR XrResult XRAPI_CALL mm_xrGetInstanceProcAddr(
    XrInstance          instance,
    const char*         name,
    PFN_xrVoidFunction* function);

} // namespace pico_mm_xr
