// Drop-in replacement `libopenxr_forwardloader.so` for PICO 4 Pro (OS 5.13.7).
// Preserves PICO's exact DriverLoader JNI bridge into com.pico.xr.openxr_runtime (libpxrruntime.so)
// and wraps runtimeRequest->getInstanceProcAddr with standard XR_META_simultaneous_hands_and_controllers.
//
// Kill-switch: setprop persist.pxr.multimodal.enable 0  -> bypasses wrapper transparently.

#include "mm_layer.h"
#include "openxr_min.h"

#include <android/log.h>
#include <jni.h>
#include <sys/system_properties.h>

#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <thread>

#define FL_EXPORT __attribute__((visibility("default")))
#define FL_LOGI(...) __android_log_print(ANDROID_LOG_INFO,  "BD_ForwardLoader", __VA_ARGS__)
#define FL_LOGW(...) __android_log_print(ANDROID_LOG_WARN,  "BD_ForwardLoader", __VA_ARGS__)
#define FL_LOGE(...) __android_log_print(ANDROID_LOG_ERROR, "BD_ForwardLoader", __VA_ARGS__)

namespace {

constexpr const char* kRuntimePackage      = "com.pico.xr.openxr_runtime";
constexpr const char* kDriverLoaderClass   = "com.pico.xr.openxr_runtime.DriverLoader";
constexpr const char* kPropMultimodalEn    = "persist.pxr.multimodal.enable";
constexpr const char* kPropHandExtEn       = "persist.pxr.hand_ext.enable";
constexpr jint        kCtxIncludeIgnoreSec = 3; // Context.CONTEXT_INCLUDE_CODE (1) | CONTEXT_IGNORE_SECURITY (2)

enum class InitState : int {
    UNINIT = 0,
    INITIALIZING = 1,
    READY = 2,
};

struct LoaderState {
    std::mutex              mu;
    std::condition_variable cv;
    InitState               init_state = InitState::UNINIT;
    std::thread::id         init_owner_tid{};

    JavaVM*    vm = nullptr;
    jclass     driver_loader_cls = nullptr; // global ref
    jmethodID  mid_load_xr_runtime = nullptr;
    jmethodID  mid_get_proc_addr_runtime = nullptr;

    PFN_xrInitializeLoaderKHR              real_init_loader = nullptr;
    PFN_xrNegotiateLoaderRuntimeInterface  real_negotiate = nullptr;
};

LoaderState& L() {
    static LoaderState s;
    return s;
}

bool check_and_clear_jni_exc(JNIEnv* env, const char* where) {
    if (env->ExceptionCheck()) {
        env->ExceptionDescribe();
        env->ExceptionClear();
        FL_LOGE("JNI exception during %s", where);
        return true;
    }
    return false;
}

class ScopedJniEnv {
public:
    explicit ScopedJniEnv(JavaVM* jvm) : vm_(jvm) {
        if (!vm_) return;
        const jint rc = vm_->GetEnv(reinterpret_cast<void**>(&env_), JNI_VERSION_1_6);
        if (rc == JNI_EDETACHED) {
            if (vm_->AttachCurrentThread(&env_, nullptr) == JNI_OK) {
                attached_ = true;
            } else {
                env_ = nullptr;
            }
        } else if (rc != JNI_OK) {
            env_ = nullptr;
        }
    }
    ~ScopedJniEnv() {
        if (attached_ && vm_) {
            vm_->DetachCurrentThread();
        }
    }
    JNIEnv* get() const { return env_; }
private:
    JavaVM* vm_ = nullptr;
    JNIEnv* env_ = nullptr;
    bool    attached_ = false;
};

class ScopedLocalFrame {
public:
    ScopedLocalFrame(JNIEnv* env, jint capacity) : env_(env) {
        if (env_ && env_->PushLocalFrame(capacity) == JNI_OK) {
            pushed_ = true;
        }
    }
    ~ScopedLocalFrame() {
        if (pushed_ && env_) {
            env_->PopLocalFrame(nullptr);
        }
    }
    bool ok() const { return pushed_; }
private:
    JNIEnv* env_ = nullptr;
    bool    pushed_ = false;
};

struct LoadedRuntimeRefs {
    jclass    driver_loader_cls = nullptr; // global ref
    jmethodID mid_load_xr_runtime = nullptr;
    jmethodID mid_get_proc_addr_runtime = nullptr;
    PFN_xrInitializeLoaderKHR             real_init_loader = nullptr;
    PFN_xrNegotiateLoaderRuntimeInterface real_negotiate = nullptr;
};

void* lookup_runtime_proc_unlocked(JNIEnv* env, jclass cls, jmethodID mid_get_proc, const char* sym_name) {
    if (!env || !cls || !mid_get_proc) return nullptr;
    if (check_and_clear_jni_exc(env, "pre-existing exception before getProcAddrRuntime")) {
        return nullptr;
    }
    ScopedLocalFrame frame(env, 8);
    if (!frame.ok()) {
        check_and_clear_jni_exc(env, "PushLocalFrame(getProcAddrRuntime)");
        return nullptr;
    }
    jstring jsym = env->NewStringUTF(sym_name);
    if (check_and_clear_jni_exc(env, "NewStringUTF(sym_name)") || !jsym) {
        return nullptr;
    }
    const jlong addr = env->CallStaticLongMethod(cls, mid_get_proc, jsym);
    if (check_and_clear_jni_exc(env, "DriverLoader.getProcAddrRuntime")) {
        return nullptr;
    }
    return reinterpret_cast<void*>(static_cast<uintptr_t>(addr));
}

// Performs ALL Android Context / ClassLoader / DriverLoader JNI work WITHOUT holding L().mu,
// preventing reentrant self-deadlock or cross-thread class-init mutex inversion.
bool load_runtime_unlocked(JNIEnv* env, jobject app_context, LoadedRuntimeRefs& out) {
    if (!env || !app_context) {
        FL_LOGE("load_runtime_unlocked: env=%p app_context=%p", env, app_context);
        return false;
    }
    if (check_and_clear_jni_exc(env, "pre-existing exception")) {
        return false;
    }

    ScopedLocalFrame frame(env, 32);
    if (!frame.ok()) {
        check_and_clear_jni_exc(env, "PushLocalFrame");
        return false;
    }

    jclass ctx_cls = env->GetObjectClass(app_context);
    if (check_and_clear_jni_exc(env, "GetObjectClass(appContext)") || !ctx_cls) {
        return false;
    }

    jobject base_ctx = app_context;
    jmethodID mid_get_app_ctx = env->GetMethodID(ctx_cls, "getApplicationContext", "()Landroid/content/Context;");
    if (!check_and_clear_jni_exc(env, "getMethodID(getApplicationContext)") && mid_get_app_ctx) {
        jobject app_ctx_local = env->CallObjectMethod(app_context, mid_get_app_ctx);
        if (!check_and_clear_jni_exc(env, "call getApplicationContext") && app_ctx_local) {
            base_ctx = app_ctx_local;
        }
    }

    jclass base_ctx_cls = env->GetObjectClass(base_ctx);
    if (check_and_clear_jni_exc(env, "GetObjectClass(baseCtx)") || !base_ctx_cls) {
        return false;
    }
    jmethodID mid_create_pkg = env->GetMethodID(
        base_ctx_cls, "createPackageContext", "(Ljava/lang/String;I)Landroid/content/Context;");
    if (check_and_clear_jni_exc(env, "getMethodID(createPackageContext)") || !mid_create_pkg) {
        return false;
    }

    jstring jpkg = env->NewStringUTF(kRuntimePackage);
    if (check_and_clear_jni_exc(env, "NewStringUTF(kRuntimePackage)") || !jpkg) {
        return false;
    }
    jobject runtime_ctx = env->CallObjectMethod(base_ctx, mid_create_pkg, jpkg, kCtxIncludeIgnoreSec);
    if (check_and_clear_jni_exc(env, "createPackageContext") || !runtime_ctx) {
        return false;
    }

    jclass rt_ctx_cls = env->GetObjectClass(runtime_ctx);
    if (check_and_clear_jni_exc(env, "GetObjectClass(runtimeCtx)") || !rt_ctx_cls) {
        return false;
    }
    jmethodID mid_get_cl = env->GetMethodID(rt_ctx_cls, "getClassLoader", "()Ljava/lang/ClassLoader;");
    if (check_and_clear_jni_exc(env, "getMethodID(getClassLoader)") || !mid_get_cl) {
        return false;
    }
    jobject class_loader = env->CallObjectMethod(runtime_ctx, mid_get_cl);
    if (check_and_clear_jni_exc(env, "getClassLoader") || !class_loader) {
        return false;
    }

    jclass cl_cls = env->GetObjectClass(class_loader);
    if (check_and_clear_jni_exc(env, "GetObjectClass(classLoader)") || !cl_cls) {
        return false;
    }
    jmethodID mid_load_cls = env->GetMethodID(cl_cls, "loadClass", "(Ljava/lang/String;)Ljava/lang/Class;");
    if (check_and_clear_jni_exc(env, "getMethodID(loadClass)") || !mid_load_cls) {
        return false;
    }
    jstring jcls_name = env->NewStringUTF(kDriverLoaderClass);
    if (check_and_clear_jni_exc(env, "NewStringUTF(DriverLoader)") || !jcls_name) {
        return false;
    }
    jobject loaded_cls_obj = env->CallObjectMethod(class_loader, mid_load_cls, jcls_name);
    if (check_and_clear_jni_exc(env, "loadClass(DriverLoader)") || !loaded_cls_obj) {
        return false;
    }

    jclass driver_cls = static_cast<jclass>(loaded_cls_obj);
    jmethodID mid_load_rt = env->GetStaticMethodID(driver_cls, "loadXrRuntime", "(I)V");
    if (check_and_clear_jni_exc(env, "GetStaticMethodID(loadXrRuntime)") || !mid_load_rt) {
        return false;
    }
    jmethodID mid_get_proc = env->GetStaticMethodID(driver_cls, "getProcAddrRuntime", "(Ljava/lang/String;)J");
    if (check_and_clear_jni_exc(env, "GetStaticMethodID(getProcAddrRuntime)") || !mid_get_proc) {
        return false;
    }

    // 0 -> "pxrruntime" (exact argument used by stock libopenxr_forwardloader.so)
    env->CallStaticVoidMethod(driver_cls, mid_load_rt, static_cast<jint>(0));
    if (check_and_clear_jni_exc(env, "DriverLoader.loadXrRuntime(0)")) {
        return false;
    }

    jclass global_cls = static_cast<jclass>(env->NewGlobalRef(driver_cls));
    if (check_and_clear_jni_exc(env, "NewGlobalRef(DriverLoader)") || !global_cls) {
        return false;
    }

    auto init_fn = reinterpret_cast<PFN_xrInitializeLoaderKHR>(
        lookup_runtime_proc_unlocked(env, global_cls, mid_get_proc, "InitializeLoaderKHR"));
    auto neg_fn = reinterpret_cast<PFN_xrNegotiateLoaderRuntimeInterface>(
        lookup_runtime_proc_unlocked(env, global_cls, mid_get_proc, "NegotiateLoaderRuntimeInterface"));
    if (!init_fn) {
        env->DeleteGlobalRef(global_cls);
        return false;
    }

    out.driver_loader_cls = global_cls;
    out.mid_load_xr_runtime = mid_load_rt;
    out.mid_get_proc_addr_runtime = mid_get_proc;
    out.real_init_loader = init_fn;
    out.real_negotiate = neg_fn;
    return true;
}

void release_global_refs() {
    JavaVM* jvm = nullptr;
    jclass cls = nullptr;
    {
        std::lock_guard<std::mutex> lk(L().mu);
        jvm = L().vm;
        cls = L().driver_loader_cls;
        L().driver_loader_cls = nullptr;
        L().mid_load_xr_runtime = nullptr;
        L().mid_get_proc_addr_runtime = nullptr;
        L().real_init_loader = nullptr;
        L().real_negotiate = nullptr;
        L().init_state = InitState::UNINIT;
    }
    if (jvm && cls) {
        ScopedJniEnv jenv(jvm);
        if (JNIEnv* env = jenv.get()) {
            env->DeleteGlobalRef(cls);
        }
    }
}

__attribute__((destructor))
void on_library_unload() {
    release_global_refs();
}

bool any_layer_feature_enabled() {
    char buf_mm[PROP_VALUE_MAX] = {};
    char buf_he[PROP_VALUE_MAX] = {};
    const int n_mm = __system_property_get(kPropMultimodalEn, buf_mm);
    const int n_he = __system_property_get(kPropHandExtEn, buf_he);
    const bool mm_en = !(n_mm > 0 && buf_mm[0] == '0' && buf_mm[1] == '\0');
    const bool he_en = !(n_he > 0 && buf_he[0] == '0' && buf_he[1] == '\0');
    return mm_en || he_en;
}

} // namespace

extern "C" {

// Exported global `vm` symbol matching stock libopenxr_forwardloader.so ABI.
FL_EXPORT JavaVM* vm = nullptr;

FL_EXPORT jint JNI_OnLoad(JavaVM* jvm, void* /*reserved*/) {
    std::lock_guard<std::mutex> lk(L().mu);
    L().vm = jvm;
    vm = jvm;
    return JNI_VERSION_1_6;
}

FL_EXPORT void JNI_OnUnload(JavaVM* /*jvm*/, void* /*reserved*/) {
    release_global_refs();
}

FL_EXPORT XRAPI_ATTR XrResult XRAPI_CALL xrInitializeLoaderKHR(const XrLoaderInitInfoBaseHeaderKHR* loaderInitInfo) {
    if (!loaderInitInfo) {
        return XR_ERROR_VALIDATION_FAILURE;
    }

    PFN_xrInitializeLoaderKHR real_init = nullptr;
    {
        std::unique_lock<std::mutex> lk(L().mu);
        if (L().init_state == InitState::INITIALIZING) {
            if (L().init_owner_tid == std::this_thread::get_id()) {
                FL_LOGE("xrInitializeLoaderKHR: recursive re-entry on initializing thread");
                return XR_ERROR_RUNTIME_FAILURE;
            }
            L().cv.wait(lk, [] { return L().init_state != InitState::INITIALIZING; });
        }
        if (L().init_state == InitState::READY && L().real_init_loader) {
            real_init = L().real_init_loader;
        }
    }
    if (real_init) {
        return real_init(loaderInitInfo);
    }

    if (loaderInitInfo->type != XR_TYPE_LOADER_INIT_INFO_ANDROID_KHR) {
        FL_LOGE("xrInitializeLoaderKHR unexpected type=%d", loaderInitInfo->type);
        return XR_ERROR_VALIDATION_FAILURE;
    }

    const auto* android_info = reinterpret_cast<const XrLoaderInitInfoAndroidKHR*>(loaderInitInfo);
    JavaVM* jvm = static_cast<JavaVM*>(android_info->applicationVM);
    jobject app_ctx = static_cast<jobject>(android_info->applicationContext);
    FL_LOGI("xrInitializeLoaderKHR (MM) vm=%p appContext=%p", jvm, app_ctx);

    if (!jvm || !app_ctx) {
        return XR_ERROR_VALIDATION_FAILURE;
    }

    bool do_init = false;
    {
        std::unique_lock<std::mutex> lk(L().mu);
        while (L().init_state == InitState::INITIALIZING) {
            if (L().init_owner_tid == std::this_thread::get_id()) {
                FL_LOGE("xrInitializeLoaderKHR: recursive re-entry on initializing thread");
                return XR_ERROR_RUNTIME_FAILURE;
            }
            L().cv.wait(lk);
        }
        if (L().init_state == InitState::READY && L().real_init_loader) {
            real_init = L().real_init_loader;
        } else {
            L().init_state = InitState::INITIALIZING;
            L().init_owner_tid = std::this_thread::get_id();
            L().vm = jvm;
            vm = jvm;
            do_init = true;
        }
    }

    if (do_init) {
        ScopedJniEnv jenv(jvm);
        JNIEnv* env = jenv.get();
        LoadedRuntimeRefs refs{};
        const bool ok = env && load_runtime_unlocked(env, app_ctx, refs);

        std::lock_guard<std::mutex> lk(L().mu);
        if (ok) {
            L().driver_loader_cls = refs.driver_loader_cls;
            L().mid_load_xr_runtime = refs.mid_load_xr_runtime;
            L().mid_get_proc_addr_runtime = refs.mid_get_proc_addr_runtime;
            L().real_init_loader = refs.real_init_loader;
            L().real_negotiate = refs.real_negotiate;
            L().init_state = InitState::READY;
            real_init = refs.real_init_loader;
        } else {
            L().init_state = InitState::UNINIT;
        }
        L().init_owner_tid = std::thread::id{};
        L().cv.notify_all();

        if (!ok) {
            FL_LOGE("xrInitializeLoaderKHR: failed to load com.pico.xr.openxr_runtime");
            return XR_ERROR_VALIDATION_FAILURE;
        }
    }

    if (!real_init) {
        FL_LOGE("xrInitializeLoaderKHR: getProcAddrRuntime(InitializeLoaderKHR) returned null");
        return XR_ERROR_VALIDATION_FAILURE;
    }

    const XrResult rc = real_init(loaderInitInfo);
    if (rc < 0) {
        FL_LOGE("xrInitializeLoaderKHR: runtime call failed rc=%d", rc);
    }
    return (rc < 0) ? rc : XR_SUCCESS;
}

FL_EXPORT XRAPI_ATTR XrResult XRAPI_CALL xrNegotiateLoaderRuntimeInterface(
    const XrNegotiateLoaderInfo* loaderInfo,
    XrNegotiateRuntimeRequest*   runtimeRequest) {
    JavaVM* jvm = nullptr;
    jclass cls_ref = nullptr;
    jmethodID mid_get_proc = nullptr;
    PFN_xrNegotiateLoaderRuntimeInterface real_neg = nullptr;
    {
        std::unique_lock<std::mutex> lk(L().mu);
        while (L().init_state == InitState::INITIALIZING) {
            if (L().init_owner_tid == std::this_thread::get_id()) {
                FL_LOGE("xrNegotiateLoaderRuntimeInterface: recursive re-entry during loader init");
                return XR_ERROR_INITIALIZATION_FAILED;
            }
            L().cv.wait(lk);
        }
        jvm = L().vm;
        real_neg = L().real_negotiate;
        cls_ref = L().driver_loader_cls;
        mid_get_proc = L().mid_get_proc_addr_runtime;
    }

    if (!real_neg) {
        if (!jvm || !cls_ref || !mid_get_proc) {
            FL_LOGE("xrNegotiateLoaderRuntimeInterface called before xrInitializeLoaderKHR");
            return XR_ERROR_INITIALIZATION_FAILED;
        }
        ScopedJniEnv jenv(jvm);
        JNIEnv* env = jenv.get();
        if (!env) {
            FL_LOGE("xrNegotiateLoaderRuntimeInterface: failed to get JNIEnv");
            return XR_ERROR_INITIALIZATION_FAILED;
        }
        auto fn = reinterpret_cast<PFN_xrNegotiateLoaderRuntimeInterface>(
            lookup_runtime_proc_unlocked(env, cls_ref, mid_get_proc, "NegotiateLoaderRuntimeInterface"));
        if (fn) {
            std::lock_guard<std::mutex> lk(L().mu);
            if (!L().real_negotiate) {
                L().real_negotiate = fn;
            }
            real_neg = L().real_negotiate;
        }
    }

    if (!real_neg) {
        FL_LOGE("xrNegotiateLoaderRuntimeInterface: NegotiateLoaderRuntimeInterface symbol null");
        return XR_ERROR_INITIALIZATION_FAILED;
    }

    const XrResult rc = real_neg(loaderInfo, runtimeRequest);
    if (rc < 0) {
        FL_LOGE("xrNegotiateLoaderRuntimeInterface: runtime call failed rc=%d", rc);
        return rc;
    }

    if (runtimeRequest && runtimeRequest->getInstanceProcAddr) {
        pico_mm_xr::set_real_gipa(runtimeRequest->getInstanceProcAddr);
        if (any_layer_feature_enabled()) {
            runtimeRequest->getInstanceProcAddr = &pico_mm_xr::mm_xrGetInstanceProcAddr;
            FL_LOGI("xrNegotiateLoaderRuntimeInterface: PicoHandEnhance OpenXR layer ACTIVE");
        } else {
            FL_LOGI("xrNegotiateLoaderRuntimeInterface: OpenXR layer disabled via %s=0 and %s=0",
                    kPropMultimodalEn, kPropHandExtEn);
        }
    }
    return rc;
}

} // extern "C"
