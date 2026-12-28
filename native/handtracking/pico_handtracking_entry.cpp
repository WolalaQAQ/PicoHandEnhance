// Drop-in replacement `libHandTracking.so` entry layer for PICO 4 Pro (OS 5.13.7),
// featuring a zero-restart Dual-Engine 1-Frame Hot-Switch Router:
//   - Quest 2 v2.10.0 (DETV62 + DPEV30MG) on native Hexagon HTA (default: persist.pxr.quest_hand.enable != "0")
//   - Stock PICO engine via lazy-loaded `libHandTracking_orig.so` (persist.pxr.quest_hand.enable == "0")
//
// Exports all 6 verified extern "C" symbols from pico_handtracking_abi.h:
//   1. initializeHandTrackingProcess
//   2. shutdownHandTrackingProcess
//   3. inputImageForHandTrackingProcess
//   4. handStateCallbackRegister
//   5. setParam
//   6. getHandStateNewAxis

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <android/log.h>
#include <cerrno>
#include <dlfcn.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <sys/stat.h>
#include <sys/system_properties.h>
#include <unistd.h>

#include "math3d.h"
#include "menu_gesture_gate.h"
#include "pico_handtracking_abi.h"
#include "qrec_format.h"
#include "quest_engine.h"

#define HT_EXPORT __attribute__((visibility("default")))
#define HT_LOGI(...) __android_log_print(ANDROID_LOG_INFO, "QuestHandTracking", __VA_ARGS__)
#define HT_LOGW(...) __android_log_print(ANDROID_LOG_WARN, "QuestHandTracking", __VA_ARGS__)
#define HT_LOGE(...) __android_log_print(ANDROID_LOG_ERROR, "QuestHandTracking", __VA_ARGS__)

// P1-4: Enforce libc++ SSO invariant (<= 22 bytes) on authoritative ABI string constants.
static_assert(std::char_traits<char>::length(pico_hand_shm::kShmName) <= 22, "Tianti SHM name must fit libc++ SSO");
static_assert(sizeof("high_frequency") - 1 <= 22, "high_frequency param key must fit libc++ SSO");

namespace {

constexpr const char* kPropEnable            = "persist.pxr.quest_hand.enable";
constexpr const char* kPropDetInterval       = "persist.pxr.quest_hand.det_interval";
constexpr const char* kPropMenuGesture       = "persist.pxr.quest_hand.menu_gesture";
constexpr const char* kPropDominantHand      = "persist.pxr.hand_ext.dominant_hand";
constexpr const char* kPropReset             = "persist.pxr.quest_hand.reset";
constexpr const char* kPropRetry             = "persist.pxr.quest_hand.retry";
constexpr const char* kPropDebug             = "persist.pxr.quest_hand.debug";
constexpr const char* kPropActiveInputDevice = "pvr.active.input_device";
constexpr const char* kPropMicrogestureState = "pxr.quest_hand.mg";

enum class EngineMode : int {
    STOCK = 0,
    QUEST = 1,
};

thread_local int g_in_hand_callback_depth = 0;

struct ScopedCallbackDepth {
    ScopedCallbackDepth() { ++g_in_hand_callback_depth; }
    ~ScopedCallbackDepth() { --g_in_hand_callback_depth; }
};

bool file_readable(const std::string& p) {
    std::ifstream f(p, std::ios::binary);
    return f.good();
}

// Trusted-parent component walk: walks from '/' with O_DIRECTORY|O_NOFOLLOW, verifies every
// ancestor is owned by root (0), Android system (1000), or effective UID (plus shell=2000 ONLY
// for explicit test env override QUEST_HAND_CACHE_DIR), creates leaf if needed, verifies leaf
// ownership strictly matches effective UID, probes writability on that exact fd, and returns it.
int open_dir_trusted_writable(const std::string& dir, bool allow_shell_ancestor = false) {
    if (dir.empty() || dir[0] != '/') return -1;
    std::vector<std::string> parts;
    size_t pos = 0;
    while (pos < dir.size()) {
        while (pos < dir.size() && dir[pos] == '/') ++pos;
        if (pos >= dir.size()) break;
        const size_t next = dir.find('/', pos);
        const std::string comp = (next == std::string::npos) ? dir.substr(pos) : dir.substr(pos, next - pos);
        if (comp.empty() || comp == "." || comp == "..") return -1;
        parts.push_back(comp);
        if (next == std::string::npos) break;
        pos = next + 1;
    }
    if (parts.empty()) return -1;

    const uid_t me = ::geteuid();
    // Use O_PATH on ancestor directories so SELinux domains with search+getattr (but not dir read,
    // such as u:r:pvrtrackingservice:s0 on rootfs / system_data_file) can walk safely without AVC denials.
    int cur_fd = ::open("/", O_PATH | O_DIRECTORY | O_CLOEXEC);
    if (cur_fd < 0) return -1;

    for (size_t i = 0; i < parts.size(); ++i) {
        const bool is_leaf = (i + 1 == parts.size());
        const char* name = parts[i].c_str();
        if (is_leaf) {
            (void)::mkdirat(cur_fd, name, 0775);
        }
        const int flags = is_leaf
            ? (O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)
            : (O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        const int next_fd = ::openat(cur_fd, name, flags);
        ::close(cur_fd);
        if (next_fd < 0) return -1;

        struct stat st {};
        if (::fstat(next_fd, &st) != 0 || !S_ISDIR(st.st_mode)) {
            ::close(next_fd);
            return -1;
        }
        if (is_leaf) {
            if (st.st_uid != me) {
                ::close(next_fd);
                return -1;
            }
        } else {
            const bool trusted_ancestor =
                (st.st_uid == 0 || st.st_uid == 1000 || st.st_uid == me ||
                 (allow_shell_ancestor && st.st_uid == 2000));
            if (!trusted_ancestor) {
                ::close(next_fd);
                return -1;
            }
        }
        cur_fd = next_fd;
    }

    static std::atomic<uint64_t> probe_seq{0};
    const std::string probe = ".qht_write_probe_" + std::to_string(static_cast<long>(::getpid())) +
                              "_" + std::to_string(probe_seq.fetch_add(1, std::memory_order_relaxed));
    const int fd = ::openat(cur_fd, probe.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) {
        ::close(cur_fd);
        return -1;
    }
    const char one = '1';
    const bool ok = (::write(fd, &one, 1) == 1);
    const bool closed_ok = (::close(fd) == 0);
    (void)::unlinkat(cur_fd, probe.c_str(), 0);
    if (!ok || !closed_ok) {
        ::close(cur_fd);
        return -1;
    }
    return cur_fd;
}

std::string read_proc_self_starttime() {
    const int fd = ::open("/proc/self/stat", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return {};
    char buf[4096] = {};
    const ssize_t n = ::read(fd, buf, sizeof(buf) - 1);
    ::close(fd);
    if (n <= 0) return {};
    buf[n] = '\0';
    const char* rparen = std::strrchr(buf, ')');
    if (!rparen) return {};
    const char* p = rparen + 1;
    for (int field = 3; field <= 22; ++field) {
        while (*p == ' ' || *p == '\t') ++p;
        if (*p == '\0') return {};
        const char* start = p;
        while (*p != '\0' && *p != ' ' && *p != '\t' && *p != '\n' && *p != '\r') ++p;
        if (field == 22) {
            return std::string(start, static_cast<size_t>(p - start));
        }
    }
    return {};
}

std::string resolve_model_dir() {
    if (const char* env = std::getenv("QUEST_HAND_MODEL_DIR")) {
        if (env[0] != '\0' && file_readable(std::string(env) + "/quest_dpe30_cpu.qbin")) {
            return env;
        }
    }
    const char* candidates[] = {
        "/system/etc/pxr/handtracking/quest",
        "/data/misc/pvr/quest_hand",
        "/data/local/tmp/quest_hand",
        "/vendor/etc/pvr/quest_hand",
        "/system/etc/pvr/quest_hand",
        "/data/misc/user/0/quest_hand",
    };
    for (const char* dir : candidates) {
        if (file_readable(std::string(dir) + "/quest_dpe30_cpu.qbin")) {
            return dir;
        }
    }
    return "/data/local/tmp/quest_hand";
}

// P0-4 / P1-3: Separate writable cache_dir from read-only model_dir and retain the validated
// directory fd for the entire runtime lifetime so later cache & status I/O never re-resolves paths.
int resolve_cache_dir_fd(const std::string& model_dir, std::string& out_dir) {
    if (const char* env = std::getenv("QUEST_HAND_CACHE_DIR")) {
        if (env[0] != '\0') {
            const int fd = open_dir_trusted_writable(env, /*allow_shell_ancestor=*/true);
            if (fd >= 0) {
                out_dir = env;
                return fd;
            }
        }
    }
    const char* candidates[] = {
        "/data/misc/pxr/tracking/quest_hand_cache",
        "/data/misc/pvr/quest_hand_cache",
    };
    for (const char* dir : candidates) {
        const int fd = open_dir_trusted_writable(dir);
        if (fd >= 0) {
            out_dir = dir;
            return fd;
        }
    }
    out_dir = model_dir;
    return -1;
}

std::string read_sysprop(const char* key) {
    char buf[PROP_VALUE_MAX] = {};
    int len = __system_property_get(key, buf);
    if (len <= 0) return {};
    return std::string(buf, static_cast<size_t>(len));
}

std::string read_mode_file_override() {
    const char* path = std::getenv("QUEST_HAND_MODE_FILE");
    if (!path || path[0] == '\0') return {};
    std::ifstream ifs(path);
    if (!ifs.is_open()) return {};
    std::string line;
    if (!std::getline(ifs, line)) return {};
    while (!line.empty() && (line.back() == '\r' || line.back() == '\n' || line.back() == ' ' || line.back() == '\t')) {
        line.pop_back();
    }
    return line;
}

void pin_worker_to_big_cores() {
    // Respect the process cpuset (e.g. pvrtrackingservice on XR2 is often confined to 0-3,7
    // where 4-6 are reserved for the VR compositor and 7 is the Prime Cortex-A77 core).
    cpu_set_t allowed;
    CPU_ZERO(&allowed);
    if (sched_getaffinity(0, sizeof(allowed), &allowed) == 0) {
        cpu_set_t big;
        CPU_ZERO(&big);
        int count = 0;
        for (int cpu = 4; cpu <= 7; ++cpu) {
            if (CPU_ISSET(cpu, &allowed)) {
                CPU_SET(cpu, &big);
                ++count;
            }
        }
        if (count > 0) {
            if (sched_setaffinity(0, sizeof(big), &big) != 0) {
                HT_LOGW("sched_setaffinity(big cores) failed (non-fatal)");
            }
        }
    }
    struct sched_param sp{};
    sp.sched_priority = 18;
    if (pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp) != 0) {
        HT_LOGW("pthread_setschedparam(SCHED_FIFO, 18) failed (non-fatal)");
    }
}

struct FrameSlot {
    bool          valid = false;
    uint64_t      gen = 0;
    int64_t       qtime = 0;
    int64_t       frame_num = 0;
    uint32_t      cam_ids[4] = {0, 1, 2, 3};
    algo_result_t prev_pose{};
    algo_result_t next_pose{};
    six_dof_t     pose_offset{};
    uint8_t       imgs[4][pvr::kCameraFrameBytes];
};

// Bounded async raw dataset recorder (zero disk I/O on camera/worker threads).
class QrecRecorder {
public:
    ~QrecRecorder() { stop(); }

    bool start(const std::string& tag) {
        stop();
        std::string safe;
        for (char c : tag) {
            if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                (c >= '0' && c <= '9') || c == '_' || c == '-') {
                safe.push_back(c);
            }
        }
        if (safe.empty()) return false;

        const char* dirs[] = {
            "/data/misc/pxr/tracking/quest_hand_rec",
            "/data/misc/pvr/quest_hand_cache",
        };
        std::string chosen;
        int dfd = -1;
        for (const char* d : dirs) {
            dfd = open_dir_trusted_writable(d);
            if (dfd >= 0) {
                chosen = d;
                break;
            }
        }
        if (dfd < 0) {
            HT_LOGE("REC failed: no trusted writable directory for tag=%s", safe.c_str());
            return false;
        }

        int fd = -1;
        std::string fname;
        for (int attempt = 0; attempt < 64; ++attempt) {
            fname = (attempt == 0) ? (safe + ".qrec")
                                   : (safe + "_" + std::to_string(attempt) + ".qrec");
            fd = ::openat(dfd, fname.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644);
            if (fd >= 0) break;
            if (errno != EEXIST) break;
        }
        ::close(dfd);
        path_ = chosen + "/" + fname;
        if (fd < 0) {
            HT_LOGE("REC failed: exclusive openat(%s) errno=%d", path_.c_str(), errno);
            return false;
        }
        fp_ = ::fdopen(fd, "wb");
        if (!fp_) {
            ::close(fd);
            HT_LOGE("REC failed: fdopen(%s) errno=%d", path_.c_str(), errno);
            return false;
        }
        qrec::FileHeader hdr{};
        hdr.frame_hdr_size = static_cast<uint32_t>(sizeof(qrec::FrameHeader));
        if (std::fwrite(&hdr, sizeof(hdr), 1, fp_) != 1) {
            std::fclose(fp_);
            fp_ = nullptr;
            HT_LOGE("REC failed: header write failed for %s", path_.c_str());
            return false;
        }

        {
            std::lock_guard<std::mutex> lk(mu_);
            stop_req_ = false;
            written_ = 0;
            dropped_.store(0, std::memory_order_relaxed);
            enqueued_ = 0;
            free_list_.clear();
            write_q_.clear();
            for (int i = 0; i < 24; ++i) {
                free_list_.push_back(std::make_unique<RecItem>());
            }
        }
        active_.store(true, std::memory_order_release);
        writer_ = std::thread(&QrecRecorder::writer_loop, this);
        HT_LOGI("REC START path=%s max_frames=%u", path_.c_str(), qrec::kMaxFramesDefault);
        return true;
    }

    void submit(uint64_t frame_idx, const FrameSlot& slot) {
        if (!active_.load(std::memory_order_acquire)) return;
        std::unique_ptr<RecItem> item;
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (stop_req_ || enqueued_ >= qrec::kMaxFramesDefault) return;
            if (free_list_.empty()) {
                dropped_.fetch_add(1, std::memory_order_relaxed);
                return;
            }
            item = std::move(free_list_.back());
            free_list_.pop_back();
            ++enqueued_;
        }
        item->hdr.frame_idx = frame_idx;
        item->hdr.qtime = slot.qtime;
        item->hdr.frame_num = slot.frame_num;
        std::memcpy(item->hdr.cam_ids, slot.cam_ids, sizeof(slot.cam_ids));
        item->hdr.prev_pose = slot.prev_pose;
        item->hdr.next_pose = slot.next_pose;
        item->hdr.pose_offset = slot.pose_offset;
        std::memcpy(item->imgs, slot.imgs, sizeof(item->imgs));

        {
            std::lock_guard<std::mutex> lk(mu_);
            write_q_.push_back(std::move(item));
        }
        cv_.notify_one();
    }

    void stop() {
        const bool was_active = active_.exchange(false, std::memory_order_acq_rel);
        {
            std::lock_guard<std::mutex> lk(mu_);
            stop_req_ = true;
        }
        cv_.notify_all();
        if (writer_.joinable()) {
            writer_.join();
        }
        if (fp_) {
            std::fflush(fp_);
            std::fclose(fp_);
            fp_ = nullptr;
        }
        {
            std::lock_guard<std::mutex> lk(mu_);
            free_list_.clear();
            write_q_.clear();
        }
        if (was_active) {
            HT_LOGI("REC STOP path=%s written=%u dropped=%u",
                    path_.c_str(), written_, dropped_.load(std::memory_order_relaxed));
        }
    }

    bool is_active() const { return active_.load(std::memory_order_acquire); }

private:
    struct RecItem {
        qrec::FrameHeader hdr{};
        uint8_t imgs[4][pvr::kCameraFrameBytes];
    };

    void writer_loop() {
        while (true) {
            std::unique_ptr<RecItem> item;
            {
                std::unique_lock<std::mutex> lk(mu_);
                cv_.wait(lk, [&] { return stop_req_ || !write_q_.empty(); });
                if (write_q_.empty()) {
                    if (stop_req_) break;
                    continue;
                }
                item = std::move(write_q_.front());
                write_q_.erase(write_q_.begin());
            }
            if (fp_ && item) {
                const bool ok1 = (std::fwrite(&item->hdr, sizeof(item->hdr), 1, fp_) == 1);
                const bool ok2 = ok1 && (std::fwrite(item->imgs, sizeof(item->imgs), 1, fp_) == 1);
                if (ok2) {
                    ++written_;
                    if ((written_ % 30u) == 0u) {
                        HT_LOGI("REC PROGRESS written=%u dropped=%u path=%s",
                                written_, dropped_.load(std::memory_order_relaxed), path_.c_str());
                    }
                } else {
                    HT_LOGE("REC write error at frame=%u errno=%d", written_, errno);
                    active_.store(false, std::memory_order_release);
                }
            }
            {
                std::lock_guard<std::mutex> lk(mu_);
                if (!stop_req_) {
                    free_list_.push_back(std::move(item));
                }
            }
        }
    }

    std::atomic<bool> active_{false};
    std::mutex mu_;
    std::condition_variable cv_;
    bool stop_req_ = false;
    FILE* fp_ = nullptr;
    std::string path_;
    uint32_t written_ = 0;
    std::atomic<uint32_t> dropped_{0};
    uint32_t enqueued_ = 0;
    std::vector<std::unique_ptr<RecItem>> free_list_;
    std::vector<std::unique_ptr<RecItem>> write_q_;
    std::thread writer_;
};

// Async non-blocking publisher for discrete Quest MGV30MG microgesture events -> pxr.quest_hand.mg.
// Verified under stock SELinux Enforcing: pvrtrackingservice owns system_prop:set and all OpenXR
// clients (untrusted_app / system_app, 64-bit & 32-bit) read system_prop lock-free via Bionic shm.
class MgPropPublisher {
public:
    ~MgPropPublisher() { stop(); }

    void start() {
        std::lock_guard<std::mutex> lk(mu_);
        if (running_) return;
        stop_req_ = false;
        running_ = true;
        thread_ = std::thread(&MgPropPublisher::loop, this);
    }

    // Call before start() during initialize() so it never overlaps with loop() and preserves
    // monotonic microgesture sequences across same-process stop/restart cycles.
    void publish_initial_active(bool engine_active) {
        MicrogestureEvent left{};
        MicrogestureEvent right{};
        {
            std::lock_guard<std::mutex> lk(mu_);
            last_active_ = engine_active;
            left = last_left_;
            right = last_right_;
            has_last_ = true;
            pending_ = false;
        }
        char buf[PROP_VALUE_MAX] = {};
        std::snprintf(buf, sizeof(buf), "%d,%llu:%d:%lld,%llu:%d:%lld",
                      engine_active ? 1 : 0,
                      static_cast<unsigned long long>(left.seq),
                      left.mg_class,
                      static_cast<long long>(left.timestamp_ms),
                      static_cast<unsigned long long>(right.seq),
                      right.mg_class,
                      static_cast<long long>(right.timestamp_ms));
        (void)__system_property_set(kPropMicrogestureState, buf);
    }

    void set_engine_active(bool engine_active) {
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (has_last_ && last_active_ == engine_active) {
                return;
            }
            last_active_ = engine_active;
            has_last_ = true;
            pending_ = true;
            if (!running_) {
                stop_req_ = false;
                running_ = true;
                thread_ = std::thread(&MgPropPublisher::loop, this);
            }
        }
        cv_.notify_one();
    }

    void publish_events(const MicrogestureEvent& left, const MicrogestureEvent& right) {
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (has_last_ &&
                last_active_ &&
                last_left_.seq == left.seq &&
                last_right_.seq == right.seq) {
                return;
            }
            last_active_ = true;
            last_left_ = left;
            last_right_ = right;
            has_last_ = true;
            pending_ = true;
            if (!running_) {
                stop_req_ = false;
                running_ = true;
                thread_ = std::thread(&MgPropPublisher::loop, this);
            }
        }
        cv_.notify_one();
    }

    void stop() {
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (!running_) return;
            last_active_ = false;
            has_last_ = true;
            pending_ = true;
            stop_req_ = true;
        }
        cv_.notify_all();
        if (thread_.joinable()) {
            thread_.join();
        }
        std::lock_guard<std::mutex> lk(mu_);
        running_ = false;
    }

private:
    void loop() {
        while (true) {
            bool active = false;
            MicrogestureEvent left{};
            MicrogestureEvent right{};
            bool do_write = false;
            bool should_exit = false;
            {
                std::unique_lock<std::mutex> lk(mu_);
                cv_.wait(lk, [&] { return stop_req_ || pending_; });
                if (pending_) {
                    active = last_active_;
                    left = last_left_;
                    right = last_right_;
                    pending_ = false;
                    do_write = true;
                }
                should_exit = stop_req_ && !pending_;
            }
            if (do_write) {
                char buf[PROP_VALUE_MAX] = {};
                std::snprintf(buf, sizeof(buf), "%d,%llu:%d:%lld,%llu:%d:%lld",
                              active ? 1 : 0,
                              static_cast<unsigned long long>(left.seq),
                              left.mg_class,
                              static_cast<long long>(left.timestamp_ms),
                              static_cast<unsigned long long>(right.seq),
                              right.mg_class,
                              static_cast<long long>(right.timestamp_ms));
                (void)__system_property_set(kPropMicrogestureState, buf);
            }
            if (should_exit) {
                break;
            }
        }
    }

    std::mutex mu_;
    std::condition_variable cv_;
    bool running_ = false;
    bool stop_req_ = false;
    bool pending_ = false;
    bool has_last_ = false;
    bool last_active_ = false;
    MicrogestureEvent last_left_{};
    MicrogestureEvent last_right_{};
    std::thread thread_;
};

bool write_status_file_atomic_fd(int dfd, const char* base, const std::string& content) {
    if (dfd < 0 || !base || base[0] == '\0') return false;

    static std::atomic<uint64_t> seq{0};
    const long pid = static_cast<long>(::getpid());
    int fd = -1;
    std::string tmp_name;
    for (int attempt = 0; attempt < 8; ++attempt) {
        tmp_name = std::string(".") + base + ".tmp." + std::to_string(pid) + "." +
                   std::to_string(seq.fetch_add(1, std::memory_order_relaxed));
        fd = ::openat(dfd, tmp_name.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644);
        if (fd >= 0) break;
        if (errno != EEXIST) {
            return false;
        }
    }
    if (fd < 0) {
        return false;
    }
    (void)::fchmod(fd, 0644);
    size_t off = 0;
    bool ok = true;
    while (off < content.size()) {
        ssize_t n = ::write(fd, content.data() + off, content.size() - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            ok = false;
            break;
        }
        off += static_cast<size_t>(n);
    }
    const int crc = ::close(fd);
    if (!ok || crc != 0) {
        (void)::unlinkat(dfd, tmp_name.c_str(), 0);
        return false;
    }
    if (::renameat(dfd, tmp_name.c_str(), dfd, base) != 0) {
        (void)::unlinkat(dfd, tmp_name.c_str(), 0);
        return false;
    }
    return true;
}

// Lazy-loaded async proxy for Stock PICO libHandTracking_orig.so (1-frame hot-switch & recovery backend).
// All blocking dlopen/dlsym/SNPE/DLC initialization runs on a dedicated background thread so
// pvrtrackingservice's SLAM camera thread (processFrame-0) never stalls.
class StockEngineProxy {
public:
    enum class State : int {
        UNINIT = 0,
        INITIALIZING = 1,
        READY = 2,
        FAILED = 3,
    };

    using FnInit = int (*)();
    using FnShutdown = int (*)();
    using FnInput = int (*)(std::vector<pvr::alg_frame_item_t>&, algo_result_t&, algo_result_t&, six_dof_t&, int64_t&);
    using FnRegCb = bool (*)(HandStateCallback);
    using FnSetParam = int (*)(const std::string&, void*);
    using DoneCallback = void (*)(void*);

    ~StockEngineProxy() {
        shutdown();
    }

    State state() const {
        return static_cast<State>(state_.load(std::memory_order_acquire));
    }

    bool is_initialized() const {
        return state() == State::READY;
    }

    bool is_initializing() const {
        return state() == State::INITIALIZING;
    }

    bool is_failed() const {
        return state() == State::FAILED;
    }

    // Seed authoritative high_frequency at runtime initialize() before async Stock init can start.
    void set_initial_high_freq(bool high_freq) {
        std::lock_guard<std::mutex> lk(mu_);
        latest_high_freq_ = high_freq;
    }

    // Clear latched FAILED state without blocking the camera thread on init_thread_.join().
    // Any finished/finishing failed init thread is parked in retired_init_threads_ for worker/shutdown reaping.
    bool reset_failed() {
        std::lock_guard<std::mutex> lk(mu_);
        if (state() == State::FAILED && !shutting_down_) {
            if (init_thread_.joinable()) {
                retired_init_threads_.push_back(std::move(init_thread_));
            }
            state_.store(static_cast<int>(State::UNINIT), std::memory_order_release);
            cv_.notify_all();
            return true;
        }
        return false;
    }

    // Reap retired failed-init threads off the camera hot path (called from worker_loop / shutdown).
    void reap_retired_threads() {
        std::vector<std::thread> to_join;
        {
            std::lock_guard<std::mutex> lk(mu_);
            to_join.swap(retired_init_threads_);
        }
        for (auto& t : to_join) {
            if (t.joinable()) t.join();
        }
    }

    // Non-blocking (< 5 us on steady-state fast path): transitions UNINIT -> INITIALIZING and
    // launches background init_thread_. Does NOT overwrite latest_high_freq_ (setParam is authoritative).
    bool request_async_init(HandStateCallback trampoline,
                            DoneCallback on_done = nullptr,
                            void* on_done_ctx = nullptr) {
        if (state() != State::UNINIT) {
            return false;
        }
        std::lock_guard<std::mutex> lk(mu_);
        if (state() != State::UNINIT || shutting_down_) {
            return false;
        }
        if (init_thread_.joinable()) {
            retired_init_threads_.push_back(std::move(init_thread_));
        }
        state_.store(static_cast<int>(State::INITIALIZING), std::memory_order_release);
        init_thread_ = std::thread(&StockEngineProxy::init_worker, this,
                                   trampoline, on_done, on_done_ctx);
        return true;
    }

    // Synchronous helper for cold initialize() / worker fallback (NEVER call on processFrame-0).
    bool ensure_initialized(HandStateCallback trampoline,
                            DoneCallback on_done = nullptr,
                            void* on_done_ctx = nullptr) {
        request_async_init(trampoline, on_done, on_done_ctx);
        std::unique_lock<std::mutex> lk(mu_);
        cv_.wait(lk, [&] { return state() != State::INITIALIZING; });
        return state() == State::READY;
    }

    int input_image(std::vector<pvr::alg_frame_item_t>& frames,
                    algo_result_t& prev_pose,
                    algo_result_t& next_pose,
                    six_dof_t& pose_offset,
                    int64_t& unused_flag) {
        if (state() != State::READY) return 0;
        // fn_input_ is published before state_ transitions to READY with release semantics,
        // and runtime shutdown waits for all in-flight inputs to drain before calling shutdown().
        FnInput fn = fn_input_;
        return fn ? fn(frames, prev_pose, next_pose, pose_offset, unused_flag) : 0;
    }

    // Authoritative writer for latest_high_freq_; invokes vendor fn_set_param_ OUTSIDE mu_
    // with in-flight admission tracking so callback-reentrant setParam never deadlocks shutdown().
    void forward_set_param(const std::string& key, void* value) {
        FnSetParam fn = nullptr;
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (key == "high_frequency" && value != nullptr) {
                latest_high_freq_ = (*static_cast<const int*>(value) != 0);
            }
            if (state() == State::READY && !shutting_down_ && !closing_ && fn_set_param_) {
                fn = fn_set_param_;
                ++in_flight_set_param_;
            }
        }
        if (fn) {
            fn(key, value);
            std::lock_guard<std::mutex> lk(mu_);
            if (--in_flight_set_param_ == 0 && closing_) {
                cv_.notify_all();
            }
        }
    }

    void shutdown() {
        std::thread thread_to_join;
        std::vector<std::thread> retired_to_join;
        {
            std::lock_guard<std::mutex> lk(mu_);
            shutting_down_ = true;
            closing_ = true;
            if (init_thread_.joinable()) {
                thread_to_join = std::move(init_thread_);
            }
            retired_to_join.swap(retired_init_threads_);
        }
        // Always join any in-flight/retired init threads before touching Stock shutdown.
        if (thread_to_join.joinable()) {
            thread_to_join.join();
        }
        for (auto& t : retired_to_join) {
            if (t.joinable()) t.join();
        }
        FnShutdown fn_sd = nullptr;
        {
            std::unique_lock<std::mutex> lk(mu_);
            cv_.wait(lk, [&] { return in_flight_set_param_ == 0; });
            if (state() == State::READY && fn_shutdown_) {
                fn_sd = fn_shutdown_;
            }
            // Transition to UNINIT before releasing mu_ so no new calls enter while fn_shutdown_ runs.
            state_.store(static_cast<int>(State::UNINIT), std::memory_order_release);
        }
        // Invoke vendor shutdown OUTSIDE mu_ so a vendor waiting on an active callback that calls
        // setParam cannot deadlock on StockEngineProxy::mu_.
        if (fn_sd) {
            fn_sd();
            HT_LOGI("Stock proxy shut down cleanly");
        }
        {
            std::lock_guard<std::mutex> lk(mu_);
            shutting_down_ = false;
            closing_ = false;
            cv_.notify_all();
        }
    }

private:
    void init_worker(HandStateCallback trampoline, DoneCallback on_done, void* on_done_ctx) {
        bool have_symbols = false;
        FnInit fn_init = nullptr;
        FnShutdown fn_shutdown = nullptr;
        FnRegCb fn_reg_cb = nullptr;
        FnSetParam fn_set_param = nullptr;
        std::string loaded_path;

        {
            std::lock_guard<std::mutex> lk(mu_);
            have_symbols = symbols_ready_;
            if (have_symbols) {
                fn_init = fn_init_;
                fn_shutdown = fn_shutdown_;
                fn_reg_cb = fn_reg_cb_;
                fn_set_param = fn_set_param_;
                loaded_path = loaded_path_;
            }
        }

        if (!have_symbols) {
            const char* env_so = std::getenv("QUEST_HAND_ORIG_SO");
            const std::string path = (env_so && env_so[0] != '\0')
                                         ? std::string(env_so)
                                         : std::string("/system/lib64/libHandTracking_orig.so");

            void* tmp_handle = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
            if (!tmp_handle) {
                const char* err = dlerror();
                HT_LOGW("Stock proxy dlopen(%s) failed: %s",
                        path.c_str(), err ? err : "unknown");
                finish_init(State::FAILED, on_done, on_done_ctx);
                return;
            }

            FnInit tmp_init = reinterpret_cast<FnInit>(dlsym(tmp_handle, "initializeHandTrackingProcess"));
            FnShutdown tmp_shutdown = reinterpret_cast<FnShutdown>(dlsym(tmp_handle, "shutdownHandTrackingProcess"));
            FnInput tmp_input = reinterpret_cast<FnInput>(dlsym(tmp_handle, "inputImageForHandTrackingProcess"));
            FnRegCb tmp_reg_cb = reinterpret_cast<FnRegCb>(dlsym(tmp_handle, "handStateCallbackRegister"));
            FnSetParam tmp_set_param = reinterpret_cast<FnSetParam>(dlsym(tmp_handle, "setParam"));

            if (!tmp_init || !tmp_shutdown || !tmp_input || !tmp_reg_cb || !tmp_set_param) {
                HT_LOGE("Stock proxy missing required symbols in %s", path.c_str());
                dlclose(tmp_handle);
                finish_init(State::FAILED, on_done, on_done_ctx);
                return;
            }

            // Publish complete symbol table atomically only after all required symbols resolve.
            {
                std::lock_guard<std::mutex> lk(mu_);
                handle_ = tmp_handle;
                fn_init_ = tmp_init;
                fn_shutdown_ = tmp_shutdown;
                fn_input_ = tmp_input;
                fn_reg_cb_ = tmp_reg_cb;
                fn_set_param_ = tmp_set_param;
                loaded_path_ = path;
                symbols_ready_ = true;
            }
            fn_init = tmp_init;
            fn_shutdown = tmp_shutdown;
            fn_reg_cb = tmp_reg_cb;
            fn_set_param = tmp_set_param;
            loaded_path = path;
        }

        const int rc = fn_init();
        if (rc != 0) {
            HT_LOGE("Stock proxy initializeHandTrackingProcess() failed rc=%d", rc);
            finish_init(State::FAILED, on_done, on_done_ctx);
            return;
        }
        if (!fn_reg_cb(trampoline)) {
            HT_LOGE("Stock proxy handStateCallbackRegister() returned false; rolling back Stock init");
            fn_shutdown();
            finish_init(State::FAILED, on_done, on_done_ctx);
            return;
        }
        // Serialize final high_frequency consumption with READY publication under mu_ so a
        // concurrent forward_set_param() either lands before READY (consumed here) or after READY.
        bool should_notify = false;
        int hf_val = 0;
        {
            std::lock_guard<std::mutex> lk(mu_);
            hf_val = latest_high_freq_ ? 1 : 0;
            const std::string hf_key = "high_frequency";
            fn_set_param(hf_key, &hf_val);
            state_.store(static_cast<int>(State::READY), std::memory_order_release);
            should_notify = !shutting_down_;
            cv_.notify_all();
        }
        HT_LOGI("Stock proxy initialized asynchronously (%s, high_frequency=%d)",
                loaded_path.c_str(), hf_val);
        if (should_notify && on_done) {
            on_done(on_done_ctx);
        }
    }

    void finish_init(State final_state, DoneCallback on_done, void* on_done_ctx) {
        bool should_notify = false;
        {
            std::lock_guard<std::mutex> lk(mu_);
            state_.store(static_cast<int>(final_state), std::memory_order_release);
            should_notify = !shutting_down_;
            cv_.notify_all();
        }
        if (should_notify && on_done) {
            on_done(on_done_ctx);
        }
    }

    std::mutex mu_;
    std::condition_variable cv_;
    std::thread init_thread_;
    std::vector<std::thread> retired_init_threads_;
    std::atomic<int> state_{static_cast<int>(State::UNINIT)};
    bool latest_high_freq_ = true;
    int in_flight_set_param_ = 0;
    bool shutting_down_ = false;
    bool closing_ = false;

    void* handle_ = nullptr;
    std::string loaded_path_;
    bool symbols_ready_ = false;

    FnInit fn_init_ = nullptr;
    FnShutdown fn_shutdown_ = nullptr;
    FnInput fn_input_ = nullptr;
    FnRegCb fn_reg_cb_ = nullptr;
    FnSetParam fn_set_param_ = nullptr;
};

class QuestHandTrackingRuntime {
public:
    static void stock_callback_trampoline(SkeletonType& type, HandState& state);
    ~QuestHandTrackingRuntime() {
        shutdown();
        std::thread leftover;
        {
            std::lock_guard<std::mutex> lk(lifecycle_mu_);
            if (teardown_thread_.joinable()) {
                leftover = std::move(teardown_thread_);
            }
        }
        if (leftover.joinable()) {
            leftover.join();
        }
        std::lock_guard<std::mutex> slk(status_mu_);
        if (cache_dir_fd_ >= 0) {
            ::close(cache_dir_fd_);
            cache_dir_fd_ = -1;
        }
    }

    static void stock_init_done_trampoline(void* ctx) {
        if (ctx) {
            static_cast<QuestHandTrackingRuntime*>(ctx)->on_stock_init_done();
        }
    }

    int initialize() {
        // Never wait on STOPPING/teardown from inside a host callback (deadlocks teardown waiting
        // on this callback or worker thread to return). Return retryable -EBUSY immediately.
        if (g_in_hand_callback_depth > 0) {
            HT_LOGW("initializeHandTrackingProcess called reentrantly from hand callback; returning -EBUSY");
            return -EBUSY;
        }
        std::unique_lock<std::mutex> lk(lifecycle_mu_);
        while (lifecycle_state_ == LifecycleState::STOPPING || teardown_thread_.joinable()) {
            if (lifecycle_state_ == LifecycleState::STOPPING) {
                lifecycle_cv_.wait(lk);
            } else if (teardown_thread_.joinable()) {
                std::thread t = std::move(teardown_thread_);
                lk.unlock();
                t.join();
                lk.lock();
            }
        }
        if (lifecycle_state_ == LifecycleState::RUNNING) {
            HT_LOGI("initializeHandTrackingProcess: already initialized");
            return 0;
        }

        if (process_start_time_.empty()) {
            process_start_time_ = read_proc_self_starttime();
        }

        // Reset cached det_interval and ack tokens so poll_control_properties(true) starts clean.
        {
            std::lock_guard<std::mutex> plk(prop_mu_);
            last_det_interval_ = -1;
            last_reset_applied_.clear();
            pending_reset_token_.clear();
            last_retry_applied_.clear();
        }

        const EngineMode initial_mode = poll_control_properties(/*is_init=*/true);
        const int effective_det_interval = [&]() {
            std::lock_guard<std::mutex> plk(prop_mu_);
            return last_det_interval_ > 0 ? last_det_interval_ : 3;
        }();

        QuestEngineConfig cfg;
        cfg.model_dir = resolve_model_dir();
        {
            std::lock_guard<std::mutex> slk(status_mu_);
            if (cache_dir_fd_ >= 0) {
                ::close(cache_dir_fd_);
                cache_dir_fd_ = -1;
            }
            cache_dir_fd_ = resolve_cache_dir_fd(cfg.model_dir, cfg.cache_dir);
            cfg.cache_dir_fd = cache_dir_fd_;
        }
        cfg.hta_power_level = 0; // TURBO_PLUS
        cfg.hta_prealloc_groups = 4;
        cfg.det_interval_tracked = effective_det_interval;

        stock_.set_initial_high_freq(high_freq_.load(std::memory_order_relaxed));

        std::string err;
        bool q_ok = engine_.init(cfg, &err);
        if (q_ok) {
            engine_.set_high_frequency(high_freq_.load(std::memory_order_relaxed));
            engine_.set_det_interval(effective_det_interval);

            // Heap-allocate NamedSharedMemoryHolder so destruction uses virtual deleting dtor (D0Ev).
            waterdrop::NamedSharedMemoryParams shm_params{};
            shm_params.name = pico_hand_shm::kShmName;
            shm_params.is_owner = true;
            shm_params.memory_size = pico_hand_shm::kShmAllocSizeBytes;
            shm_params.timeout_secs_to_reconstruct = pico_hand_shm::kShmTimeoutSecsReconstruct;
            shm_params.timeout_ms_to_lock = pico_hand_shm::kShmTimeoutMsLock;
            shm_params.max_timeout_cnt_to_reconstruct = pico_hand_shm::kShmMaxTimeoutCnt;
            shm_params.ipc_shared = pico_hand_shm::kShmIpcShared;

            shm_holder_ = std::make_unique<waterdrop::NamedSharedMemoryHolder>(shm_params);
            if (!shm_holder_->Init()) {
                HT_LOGW("Tianti SHM '%s' Init() returned false (will retry lazily on TryLockMemory)",
                        pico_hand_shm::kShmName);
            }

            {
                std::lock_guard<std::mutex> mlk(mailbox_mu_);
                mailbox_slot_ = std::make_unique<FrameSlot>();
                worker_slot_ = std::make_unique<FrameSlot>();
                stop_flag_.store(false, std::memory_order_release);
            }
        } else {
            HT_LOGE("QuestEngine::init(%s) failed: %s (will try Stock recovery)",
                    cfg.model_dir.c_str(), err.c_str());
        }
        quest_ready_.store(q_ok, std::memory_order_release);
        quest_degraded_.store(false, std::memory_order_release);

        EngineMode start_mode = EngineMode::QUEST;
        if (initial_mode == EngineMode::STOCK || !q_ok) {
            if (stock_.ensure_initialized(&QuestHandTrackingRuntime::stock_callback_trampoline)) {
                start_mode = EngineMode::STOCK;
            } else if (!q_ok) {
                // Reset Stock proxy from FAILED -> UNINIT so a same-process retry can re-attempt init.
                stock_.shutdown();
                {
                    std::lock_guard<std::mutex> slk(status_mu_);
                    if (cache_dir_fd_ >= 0) {
                        ::close(cache_dir_fd_);
                        cache_dir_fd_ = -1;
                    }
                }
                HT_LOGE("Both QuestEngine and Stock proxy failed to initialize!");
                return -1;
            } else {
                HT_LOGW("Requested STOCK mode at init, but Stock proxy failed; staying on QUEST");
                start_mode = EngineMode::QUEST;
            }
        }

        input_frame_count_.store(0, std::memory_order_relaxed);
        desired_mode_.store(static_cast<int>(initial_mode), std::memory_order_relaxed);
        {
            std::lock_guard<std::mutex> glk(menu_gate_mu_);
            menu_router_.reset();
        }
        {
            std::lock_guard<std::mutex> elk(emit_mu_);
            switch_pending_ = false;
            pending_target_mode_ = start_mode;
            pending_stock_min_qtime_ns_ = 0;
            switch_gen_.fetch_add(1, std::memory_order_acq_rel);
            stock_min_qtime_ns_ = 0;
            active_mode_.store(static_cast<int>(start_mode), std::memory_order_release);
        }

        // Synchronously publish initial Quest/Stock engine state BEFORE starting mg_pub_ / worker_
        // so OpenXR clients (mm_layer.cpp) observe the active backend immediately on cold startup
        // without overlapping loop() or resetting monotonic microgesture sequences.
        mg_pub_.publish_initial_active(q_ok && start_mode == EngineMode::QUEST);
        if (q_ok) {
            mg_pub_.start();
            worker_active_.store(true, std::memory_order_release);
            worker_ = std::thread(&QuestHandTrackingRuntime::worker_loop, this);
        }

        {
            std::lock_guard<std::mutex> alk(admission_mu_);
            admitting_ = true;
        }
        initialized_.store(true, std::memory_order_release);
        lifecycle_state_ = LifecycleState::RUNNING;
        publish_runtime_status();

        HT_LOGI("Initialized Dual-Engine Router (quest_ready=%d, stock_ready=%d, active=%s, models=%s, cache=%s, calib=%s)",
                q_ok ? 1 : 0,
                stock_.is_initialized() ? 1 : 0,
                start_mode == EngineMode::STOCK ? "STOCK" : "QUEST",
                cfg.model_dir.c_str(),
                cfg.cache_dir.c_str(),
                q_ok ? engine_.rig().loaded_calib_dir.c_str() : "n/a");
        return 0;
    }

    int shutdown() {
        std::unique_lock<std::mutex> lk(lifecycle_mu_);
        // Guard against reentrant shutdown invoked synchronously from inside EITHER Quest worker
        // or Stock callback thread: dispatch full teardown onto a dedicated thread so the callback
        // returns without deadlocking while initialize()/shutdown() callers wait on STOPPING -> STOPPED.
        if (g_in_hand_callback_depth > 0) {
            if (lifecycle_state_ == LifecycleState::RUNNING) {
                lifecycle_state_ = LifecycleState::STOPPING;
                {
                    std::lock_guard<std::mutex> alk(admission_mu_);
                    admitting_ = false;
                    initialized_.store(false, std::memory_order_release);
                }
                {
                    std::lock_guard<std::mutex> mlk(mailbox_mu_);
                    stop_flag_.store(true, std::memory_order_release);
                }
                mailbox_cv_.notify_all();
                if (teardown_thread_.joinable()) {
                    // Any prior teardown finished before RUNNING was entered; detach defensively only if self.
                    if (teardown_thread_.get_id() == std::this_thread::get_id()) {
                        teardown_thread_.detach();
                    } else {
                        teardown_thread_.join();
                    }
                }
                teardown_thread_ = std::thread(&QuestHandTrackingRuntime::complete_shutdown_async, this);
                HT_LOGW("Reentrant shutdown() called from callback thread; dispatched async full teardown");
            }
            return 0;
        }

        while (lifecycle_state_ == LifecycleState::STOPPING || teardown_thread_.joinable()) {
            if (lifecycle_state_ == LifecycleState::STOPPING) {
                lifecycle_cv_.wait(lk);
            } else if (teardown_thread_.joinable()) {
                std::thread t = std::move(teardown_thread_);
                lk.unlock();
                t.join();
                lk.lock();
            }
        }
        if (lifecycle_state_ == LifecycleState::STOPPED) {
            return 0;
        }
        lifecycle_state_ = LifecycleState::STOPPING;
        lk.unlock();

        do_teardown();

        lk.lock();
        lifecycle_state_ = LifecycleState::STOPPED;
        lifecycle_cv_.notify_all();
        return 0;
    }

    bool register_callback(HandStateCallback cb) {
        std::unique_lock<std::mutex> lk(cb_mu_);
        callback_ = cb;
        const uint64_t new_gen = ++cb_gen_;
        // Lifetime barrier for external callers: wait until every in-flight invocation from any
        // prior generation (< new_gen) finishes before returning. Reentrant callers invalidate immediately.
        if (g_in_hand_callback_depth == 0) {
            cb_cv_.wait(lk, [&] {
                for (uint64_t g : cb_inflight_gens_) {
                    if (g < new_gen) return false;
                }
                return true;
            });
        }
        return true;
    }

    int set_param(const std::string& key, void* value) {
        if (key == "high_frequency" && value != nullptr) {
            const int enabled = *static_cast<const int*>(value);
            high_freq_.store(enabled != 0, std::memory_order_relaxed);
            if (quest_ready_.load(std::memory_order_acquire)) {
                engine_.set_high_frequency(enabled != 0);
            }
            HT_LOGI("setParam(high_frequency=%d)", enabled);
        }
        stock_.forward_set_param(key, value);
        return 0;
    }

    void on_stock_callback(SkeletonType& type, HandState& state) {
        HandStateCallback cb = nullptr;
        uint64_t stock_cb_gen = 0;
        uint64_t cur_switch_gen = 0;
        {
            std::lock_guard<std::mutex> elk(emit_mu_);
            if (!initialized_.load(std::memory_order_acquire) ||
                switch_pending_ ||
                active_mode_.load(std::memory_order_acquire) != static_cast<int>(EngineMode::STOCK)) {
                return;
            }
            if (stock_min_qtime_ns_ > 0 &&
                (state.SampleTimeStamp <= 0 || state.SampleTimeStamp < stock_min_qtime_ns_)) {
                return;
            }
            cur_switch_gen = switch_gen_.load(std::memory_order_acquire);
            {
                std::lock_guard<std::mutex> lk(cb_mu_);
                cb = callback_;
                if (!cb) return;
                stock_cb_gen = cb_gen_;
                cb_inflight_gens_.push_back(stock_cb_gen);
            }
            ++emit_in_flight_;
        }
        EmitGuard emit_guard{this};
        struct CbInFlightGuard {
            QuestHandTrackingRuntime* self;
            uint64_t gen;
            ~CbInFlightGuard() {
                std::lock_guard<std::mutex> lk(self->cb_mu_);
                auto it = std::find(self->cb_inflight_gens_.begin(), self->cb_inflight_gens_.end(), gen);
                if (it != self->cb_inflight_gens_.end()) {
                    self->cb_inflight_gens_.erase(it);
                }
                self->cb_cv_.notify_all();
            }
        } cb_guard{this, stock_cb_gen};

        // Filter on a local stack copy when a non-PICO menu gesture mode is active so we never
        // mutate Stock libHandTracking_orig.so's internal static HandState buffer in place.
        const auto mg_mode = static_cast<qmenu::MenuGestureMode>(menu_gesture_mode_.load(std::memory_order_relaxed));
        const int hand_idx = (type == SkeletonType::HandLeft) ? 0
                           : (type == SkeletonType::HandRight) ? 1 : -1;
        HandState filtered_copy;
        HandState* out_state = &state;
        if (mg_mode != qmenu::MenuGestureMode::PICO && hand_idx >= 0) {
            filtered_copy = state;
            apply_menu_gesture_filter(hand_idx, cur_switch_gen, filtered_copy);
            out_state = &filtered_copy;
        }

        if (debug_log_.load(std::memory_order_relaxed)) {
            const uint64_t sc = stock_cb_count_.fetch_add(1, std::memory_order_relaxed);
            if ((sc % 30u) == 0u || (sc % 30u) == 1u) {
                const auto& wp = out_state->BonePose[1].pose;
                const auto& tp = out_state->BonePose[10].pose.Position;
                const auto& rp = out_state->RootPose.pose;
                HT_LOGI("DBG STOCK h=%d st=0x%x wrist=(%.3f,%.3f,%.3f) q=(%.3f,%.3f,%.3f,%.3f) idx_tip=(%.3f,%.3f,%.3f) root=(%.3f,%.3f,%.3f) ptr=(%.3f,%.3f,%.3f)",
                        static_cast<int>(type), static_cast<int>(out_state->Status),
                        wp.Position.x, wp.Position.y, wp.Position.z,
                        wp.Orientation.x, wp.Orientation.y, wp.Orientation.z, wp.Orientation.w,
                        tp.x, tp.y, tp.z,
                        rp.Position.x, rp.Position.y, rp.Position.z,
                        out_state->PointerPose.Position.x, out_state->PointerPose.Position.y, out_state->PointerPose.Position.z);
            }
        }
        // Invoke host callback with ZERO internal locks held (eliminates reentrant deadlock).
        ScopedCallbackDepth cb_depth;
        cb(type, *out_state);
    }

    int enqueue_frame(std::vector<pvr::alg_frame_item_t>& frames,
                      algo_result_t& prev_pose,
                      algo_result_t& next_pose,
                      six_dof_t& pose_offset,
                      int64_t& unused_flag) {
        {
            std::lock_guard<std::mutex> alk(admission_mu_);
            if (!admitting_) return 0;
            ++in_flight_inputs_;
        }
        struct InFlightGuard {
            QuestHandTrackingRuntime* self;
            ~InFlightGuard() {
                std::lock_guard<std::mutex> alk(self->admission_mu_);
                if (--self->in_flight_inputs_ == 0 && !self->admitting_) {
                    self->admission_cv_.notify_all();
                }
            }
        } guard{this};

        if (frames.size() < pvr::kCameraCount) {
            return 0;
        }

        // Poll control properties every frame (lock-free Bionic sysprop shared memory, < 2 us).
        const uint64_t fidx = input_frame_count_.fetch_add(1, std::memory_order_relaxed);
        const EngineMode prev_desired = static_cast<EngineMode>(desired_mode_.load(std::memory_order_relaxed));
        const EngineMode desired = poll_control_properties(/*is_init=*/false);
        desired_mode_.store(static_cast<int>(desired), std::memory_order_release);
        if (desired != prev_desired) {
            // Explicit user toggle STOCK -> QUEST clears any latched Quest fault degradation.
            if (prev_desired == EngineMode::STOCK && desired == EngineMode::QUEST) {
                if (quest_degraded_.exchange(false, std::memory_order_acq_rel)) {
                    HT_LOGI("Cleared Quest fault-degraded latch via explicit STOCK -> QUEST toggle");
                }
            }
            request_status_publish();
        }
        if (debug_log_.load(std::memory_order_relaxed) && (fidx % 60u) == 0u) {
            HT_LOGI("DBG INPUT cams=[%u,%u,%u,%u] pose_off=(%.3f,%.3f,%.3f) q_wxyz=(%.3f,%.3f,%.3f,%.3f)",
                    static_cast<unsigned>(frames[0].camera_id), static_cast<unsigned>(frames[1].camera_id),
                    static_cast<unsigned>(frames[2].camera_id), static_cast<unsigned>(frames[3].camera_id),
                    pose_offset.x, pose_offset.y, pose_offset.z,
                    pose_offset.rw, pose_offset.rx, pose_offset.ry, pose_offset.rz);
        }

        // 1-Frame Hot-Switch Router: QUEST <-> STOCK with generation-fenced handoff.
        // Stock lazy initialization runs strictly asynchronously so processFrame-0 never stalls.
        const bool q_ready = quest_ready_.load(std::memory_order_acquire);
        const bool q_degraded = quest_degraded_.load(std::memory_order_acquire);
        if (desired == EngineMode::STOCK || !q_ready || q_degraded) {
            if (stock_.request_async_init(&QuestHandTrackingRuntime::stock_callback_trampoline,
                                          &QuestHandTrackingRuntime::stock_init_done_trampoline,
                                          this)) {
                HT_LOGI("Started async Stock proxy initialization (frame=%llu, q_ready=%d, degraded=%d)",
                        static_cast<unsigned long long>(fidx), q_ready ? 1 : 0, q_degraded ? 1 : 0);
                request_status_publish();
            }
            if (stock_.is_initialized()) {
                bool ready_for_stock = false;
                bool switched_now = false;
                const int64_t stock_min_ns = (frames[0].qtime > 0) ? frames[0].qtime : 0;
                {
                    std::lock_guard<std::mutex> elk(emit_mu_);
                    if (active_mode_.load(std::memory_order_acquire) != static_cast<int>(EngineMode::STOCK) ||
                        switch_pending_) {
                        switched_now = request_mode_switch_locked(EngineMode::STOCK, stock_min_ns);
                    }
                    ready_for_stock = (!switch_pending_ &&
                                       active_mode_.load(std::memory_order_acquire) == static_cast<int>(EngineMode::STOCK));
                }
                if (switched_now) {
                    request_status_publish();
                    if (controller_mode_active_.load(std::memory_order_relaxed)) {
                        HT_LOGW("Hot-switched active engine: QUEST -> STOCK in controller mode (frame=%llu; note Stock engine manages its own SHM)",
                                static_cast<unsigned long long>(fidx));
                    } else {
                        HT_LOGI("Hot-switched active engine: QUEST -> STOCK (frame=%llu)",
                                static_cast<unsigned long long>(fidx));
                    }
                }
                if (!ready_for_stock) {
                    // An in-flight Quest callback batch is still returning; drop this 1 transitional frame
                    // so processFrame-0 never blocks and Stock/Quest callbacks never interleave.
                    return 0;
                }
                return stock_.input_image(frames, prev_pose, next_pose, pose_offset, unused_flag);
            }
            if (!q_ready) {
                return 0;
            }
            // Stock is still INITIALIZING (or FAILED): keep forwarding frames into Quest's
            // non-blocking mailbox so hands stay responsive with zero gap and SLAM never stalls.
        } else {
            bool ready_for_quest = false;
            bool switched_now = false;
            {
                std::lock_guard<std::mutex> elk(emit_mu_);
                const bool need_quest_switch =
                    (active_mode_.load(std::memory_order_acquire) != static_cast<int>(EngineMode::QUEST) ||
                     switch_pending_);
                if (need_quest_switch) {
                    // Request reset BEFORE publishing QUEST mode & new generation so the very first
                    // post-switch Quest frame always consumes clean temporal state (while keeping hand scale).
                    if (active_mode_.load(std::memory_order_acquire) != static_cast<int>(EngineMode::QUEST)) {
                        engine_.request_reset(/*reset_scale=*/false);
                    }
                    switched_now = request_mode_switch_locked(EngineMode::QUEST, 0);
                }
                ready_for_quest = (!switch_pending_ &&
                                   active_mode_.load(std::memory_order_acquire) == static_cast<int>(EngineMode::QUEST));
            }
            if (switched_now) {
                request_status_publish();
                HT_LOGI("Hot-switched active engine: STOCK -> QUEST (frame=%llu)",
                        static_cast<unsigned long long>(fidx));
            }
            if (!ready_for_quest) {
                return 0;
            }
        }

        // Strict geometry & buffer-size gate before copying into fixed 640x480 Gray8 slot.
        for (uint32_t i = 0; i < pvr::kCameraCount; ++i) {
            if (!frames[i].data ||
                frames[i].size < pvr::kCameraFrameBytes ||
                frames[i].width != pvr::kCameraWidth ||
                frames[i].height != pvr::kCameraHeight ||
                frames[i].format == 32u) {
                return 0;
            }
        }

        const uint64_t cur_gen = switch_gen_.load(std::memory_order_acquire);
        {
            // Keep-latest 1-slot mailbox: fast memcpy (<0.3 ms) so camera callback thread never stalls.
            std::lock_guard<std::mutex> lk(mailbox_mu_);
            if (!initialized_.load(std::memory_order_acquire) || !mailbox_slot_) return 0;
            mailbox_slot_->gen = cur_gen;
            mailbox_slot_->qtime = frames[0].qtime;
            mailbox_slot_->frame_num = frames[0].frame_num;
            mailbox_slot_->prev_pose = prev_pose;
            mailbox_slot_->next_pose = next_pose;
            mailbox_slot_->pose_offset = pose_offset;
            for (uint32_t i = 0; i < pvr::kCameraCount; ++i) {
                mailbox_slot_->cam_ids[i] = frames[i].camera_id;
                std::memcpy(mailbox_slot_->imgs[i], frames[i].data, pvr::kCameraFrameBytes);
            }
            mailbox_slot_->valid = true;
        }
        mailbox_cv_.notify_one();
        return 0;
    }

private:
    enum class LifecycleState : int {
        STOPPED = 0,
        RUNNING = 1,
        STOPPING = 2,
    };

    struct EmitGuard {
        QuestHandTrackingRuntime* self;
        ~EmitGuard() {
            bool committed = false;
            bool pending_cleared = false;
            EngineMode committed_mode = EngineMode::QUEST;
            {
                std::lock_guard<std::mutex> elk(self->emit_mu_);
                if (--self->emit_in_flight_ == 0) {
                    if (self->switch_pending_ && self->initialized_.load(std::memory_order_acquire)) {
                        self->switch_pending_ = false;
                        pending_cleared = true;
                        if (self->active_mode_.load(std::memory_order_acquire) !=
                            static_cast<int>(self->pending_target_mode_)) {
                            // Request temporal reset BEFORE publishing QUEST generation so the first
                            // post-switch frame cannot race ahead with stale RNN/filter state.
                            if (self->pending_target_mode_ == EngineMode::QUEST) {
                                self->engine_.request_reset(/*reset_scale=*/false);
                            }
                            self->switch_gen_.fetch_add(1, std::memory_order_acq_rel);
                            self->stock_min_qtime_ns_ = self->pending_stock_min_qtime_ns_;
                            self->active_mode_.store(static_cast<int>(self->pending_target_mode_),
                                                     std::memory_order_release);
                            self->mg_pub_.set_engine_active(self->pending_target_mode_ == EngineMode::QUEST);
                            committed = true;
                            committed_mode = self->pending_target_mode_;
                        }
                    }
                    self->emit_cv_.notify_all();
                }
            }
            if (committed) {
                self->request_status_publish();
                HT_LOGI("Committed deferred hot-switch after callback drain: active=%s",
                        committed_mode == EngineMode::STOCK ? "STOCK" : "QUEST");
            } else if (pending_cleared) {
                self->request_status_publish();
            }
        }
    };

    // Caller must hold emit_mu_. Returns true iff mode switched immediately (emit_in_flight_ == 0).
    bool request_mode_switch_locked(EngineMode target, int64_t min_qtime_ns) {
        const int cur = active_mode_.load(std::memory_order_acquire);
        if (cur == static_cast<int>(target) && !switch_pending_) {
            return false;
        }
        if (emit_in_flight_ == 0) {
            switch_pending_ = false;
            if (cur != static_cast<int>(target)) {
                switch_gen_.fetch_add(1, std::memory_order_acq_rel);
                stock_min_qtime_ns_ = (target == EngineMode::STOCK) ? min_qtime_ns : 0;
                active_mode_.store(static_cast<int>(target), std::memory_order_release);
                mg_pub_.set_engine_active(target == EngineMode::QUEST);
                return true;
            }
            return false;
        }
        switch_pending_ = true;
        pending_target_mode_ = target;
        pending_stock_min_qtime_ns_ = (target == EngineMode::STOCK) ? min_qtime_ns : 0;
        return false;
    }

    void do_teardown() {
        // 1. Close admission FIRST and wait for all in-flight enqueue_frame/Stock calls to drain
        //    WITHOUT holding cb_mu_ or emit_mu_, eliminating any shutdown-vs-input race.
        {
            std::unique_lock<std::mutex> alk(admission_mu_);
            admitting_ = false;
            initialized_.store(false, std::memory_order_release);
            admission_cv_.wait(alk, [&] { return in_flight_inputs_ == 0; });
        }

        // 2. Stop & join Quest worker before tearing down slots/SHM/engines.
        {
            std::lock_guard<std::mutex> mlk(mailbox_mu_);
            worker_active_.store(false, std::memory_order_release);
            stop_flag_.store(true, std::memory_order_release);
        }
        mailbox_cv_.notify_all();
        if (worker_.joinable()) {
            worker_.join();
        }
        recorder_.stop();
        mg_pub_.stop();
        {
            std::lock_guard<std::mutex> mlk(mailbox_mu_);
            mailbox_slot_.reset();
            worker_slot_.reset();
        }

        // 3. Shut down Stock (stops any Stock callback thread) and drain any in-flight callbacks.
        stock_.shutdown();
        {
            std::unique_lock<std::mutex> elk(emit_mu_);
            emit_cv_.wait(elk, [&] { return emit_in_flight_ == 0; });
            switch_pending_ = false;
            switch_gen_.fetch_add(1, std::memory_order_acq_rel);
            stock_min_qtime_ns_ = 0;
            active_mode_.store(static_cast<int>(EngineMode::QUEST), std::memory_order_release);
        }
        shm_holder_.reset();
        if (quest_ready_.exchange(false, std::memory_order_acq_rel)) {
            engine_.shutdown();
        }
        quest_degraded_.store(false, std::memory_order_release);
        publish_runtime_status(/*stopped=*/true);
        {
            std::lock_guard<std::mutex> slk(status_mu_);
            if (cache_dir_fd_ >= 0) {
                ::close(cache_dir_fd_);
                cache_dir_fd_ = -1;
            }
        }
        HT_LOGI("Quest Dual-Engine HandTracking shut down cleanly");
    }

    void complete_shutdown_async() {
        do_teardown();
        std::lock_guard<std::mutex> lk(lifecycle_mu_);
        lifecycle_state_ = LifecycleState::STOPPED;
        lifecycle_cv_.notify_all();
    }

    void on_stock_init_done() {
        if (!initialized_.load(std::memory_order_acquire)) {
            return;
        }
        publish_runtime_status();
    }

    void request_recorder_tag(const std::string& tag) {
        {
            std::lock_guard<std::mutex> rlk(rec_ctrl_mu_);
            desired_rec_tag_ = tag;
            rec_change_pending_.store(true, std::memory_order_release);
        }
        {
            // Brief lock on mailbox_mu_ guarantees worker_loop cannot miss the wakeup.
            std::lock_guard<std::mutex> mlk(mailbox_mu_);
        }
        mailbox_cv_.notify_one();
    }

    void request_status_publish() {
        if (!initialized_.load(std::memory_order_acquire)) {
            return;
        }
        bool route_to_worker = false;
        {
            std::lock_guard<std::mutex> mlk(mailbox_mu_);
            if (worker_active_.load(std::memory_order_acquire) &&
                !stop_flag_.load(std::memory_order_acquire)) {
                status_dirty_.store(true, std::memory_order_release);
                route_to_worker = true;
            }
        }
        if (route_to_worker) {
            mailbox_cv_.notify_one();
        } else if (initialized_.load(std::memory_order_acquire)) {
            publish_runtime_status();
        }
    }

    void publish_runtime_status(bool stopped = false) {
        std::lock_guard<std::mutex> slk(status_mu_);
        if (cache_dir_fd_ < 0) return;
        bool is_stock = false;
        uint64_t gen = 0;
        {
            std::lock_guard<std::mutex> elk(emit_mu_);
            is_stock = (active_mode_.load(std::memory_order_acquire) == static_cast<int>(EngineMode::STOCK));
            gen = switch_gen_.load(std::memory_order_acquire);
        }
        int det_iv = 3;
        std::string reset_applied;
        std::string retry_applied;
        {
            std::lock_guard<std::mutex> plk(prop_mu_);
            det_iv = last_det_interval_ > 0 ? last_det_interval_ : 3;
            reset_applied = last_reset_applied_;
            retry_applied = last_retry_applied_;
        }
        const bool desired_stock =
            (desired_mode_.load(std::memory_order_acquire) == static_cast<int>(EngineMode::STOCK));
        const auto cur_menu_mode =
            static_cast<qmenu::MenuGestureMode>(menu_gesture_mode_.load(std::memory_order_relaxed));
        const uint64_t seq = status_seq_.fetch_add(1, std::memory_order_acq_rel) + 1;
        std::string text = std::string("active=") + (is_stock ? "STOCK" : "QUEST") +
                           "\ndesired=" + (desired_stock ? "STOCK" : "QUEST") +
                           "\nstate=" + (stopped ? "STOPPED" : "RUNNING") +
                           "\npid=" + std::to_string(static_cast<long>(::getpid())) +
                           "\nstart_time=" + process_start_time_ +
                           "\nstatus_seq=" + std::to_string(seq) +
                           "\nquest_ready=" + (quest_ready_.load(std::memory_order_acquire) ? "1" : "0") +
                           "\nquest_degraded=" + (quest_degraded_.load(std::memory_order_acquire) ? "1" : "0") +
                           "\nstock_ready=" + (stock_.is_initialized() ? "1" : "0") +
                           "\nstock_initializing=" + (stock_.is_initializing() ? "1" : "0") +
                           "\nstock_failed=" + (stock_.is_failed() ? "1" : "0") +
                           "\ndet_interval=" + std::to_string(det_iv) +
                           "\nmenu_gesture=" + qmenu::mode_to_string(cur_menu_mode) +
                           "\nswitch_gen=" + std::to_string(gen) +
                           "\nlast_reset_applied=" + reset_applied +
                           "\nlast_retry_applied=" + retry_applied +
                           "\ncontroller_mode=" + (controller_mode_active_.load(std::memory_order_relaxed) ? "1" : "0") + "\n";
        write_status_file_atomic_fd(cache_dir_fd_, "runtime_status.txt", text);
    }

    EngineMode poll_control_properties(bool is_init) {
        bool status_changed = false;
        bool rec_changed = false;
        bool do_stock_retry = false;
        bool q_retry_cleared = false;
        bool menu_cfg_changed = false;
        std::string retry_token_log;
        std::string next_rec_tag;
        EngineMode mode = EngineMode::QUEST;
        {
            std::lock_guard<std::mutex> lk(prop_mu_);

            // 1. Hot-switch enable: QUEST_HAND_MODE_FILE override -> persist.pxr.quest_hand.enable
            std::string en = read_mode_file_override();
            if (en.empty()) {
                en = read_sysprop(kPropEnable);
            }
            mode = (en == "0") ? EngineMode::STOCK : EngineMode::QUEST;

            // 2. FastHands DETV62 interval ("1".."6", default 3)
            const std::string det_str = read_sysprop(kPropDetInterval);
            const int v = det_str.empty() ? 3 : std::clamp(std::atoi(det_str.c_str()), 1, 6);
            if (v != last_det_interval_) {
                last_det_interval_ = v;
                if (quest_ready_.load(std::memory_order_acquire)) {
                    engine_.set_det_interval(v);
                }
                if (!is_init) {
                    status_changed = true;
                    HT_LOGI("Updated %s=%d", kPropDetInterval, v);
                }
            }

            // 2b. System menu gesture policy ("pico" | "quest" | "off", default "pico")
            //     and dominant hand ("left" | "right" | "" -> default right, shared with OpenXR AIM).
            const std::string mg_str = read_sysprop(kPropMenuGesture);
            const qmenu::MenuGestureMode next_mg_mode = qmenu::parse_mode_string(mg_str.c_str());
            const int prev_mg_mode =
                menu_gesture_mode_.exchange(static_cast<int>(next_mg_mode), std::memory_order_relaxed);
            if (!is_init && prev_mg_mode != static_cast<int>(next_mg_mode)) {
                status_changed = true;
                menu_cfg_changed = true;
                HT_LOGI("Updated %s=%s", kPropMenuGesture, qmenu::mode_to_string(next_mg_mode));
            }
            const std::string dom_str = read_sysprop(kPropDominantHand);
            const int next_dom = qmenu::parse_dominant_side_string(dom_str.c_str());
            const int prev_dom = dominant_side_.exchange(next_dom, std::memory_order_relaxed);
            if (!is_init && prev_dom != next_dom) {
                menu_cfg_changed = true;
                HT_LOGI("Updated %s=%s (dominant_side=%d)",
                        kPropDominantHand, dom_str.empty() ? "auto(right)" : dom_str.c_str(), next_dom);
            }

            // 3. Temporal & scale calibration reset trigger (fires whenever string value changes).
            //    Ack token is committed by worker_loop() ONLY after Quest actually consumes the reset.
            const std::string reset_str = read_sysprop(kPropReset);
            if (is_init) {
                last_reset_val_ = reset_str;
            } else if (!reset_str.empty() && reset_str != last_reset_val_) {
                last_reset_val_ = reset_str;
                quest_degraded_.store(false, std::memory_order_release);
                if (quest_ready_.load(std::memory_order_acquire)) {
                    pending_reset_token_ = reset_str;
                    engine_.request_reset(/*reset_scale=*/true);
                }
                status_changed = true;
                HT_LOGI("Temporal & scale reset queued (%s=%s)", kPropReset, reset_str.c_str());
            }

            // 3b. Explicit backend retry trigger (clears latched quest_degraded_ & stock FAILED without restart).
            //     If Quest failed initial cold load (quest_ready_ == false) and user wants QUEST, do NOT falsely
            //     acknowledge retry as if Quest reloaded; a lifecycle restart is required to reload Quest models.
            const std::string retry_str = read_sysprop(kPropRetry);
            if (is_init) {
                last_retry_val_ = retry_str;
            } else if (!retry_str.empty() && retry_str != last_retry_val_) {
                last_retry_val_ = retry_str;
                const bool q_ready_now = quest_ready_.load(std::memory_order_acquire);
                q_retry_cleared = quest_degraded_.exchange(false, std::memory_order_acq_rel);
                do_stock_retry = true;
                retry_token_log = retry_str;
                if (q_ready_now || mode == EngineMode::STOCK || stock_.is_failed()) {
                    last_retry_applied_ = retry_str;
                } else {
                    HT_LOGW("Retry requested (%s=%s) while Quest initial load failed; lifecycle restart required",
                            kPropRetry, retry_str.c_str());
                }
                status_changed = true;
            }

            // 4. Diagnostic pose logging & A/B overrides
            const std::string dbg_str = read_sysprop(kPropDebug);
            debug_log_.store(dbg_str == "1", std::memory_order_relaxed);
            const std::string active_inp = read_sysprop(kPropActiveInputDevice);
            const bool is_ctrl_mode = (active_inp == "0");
            const bool prev_ctrl_mode = controller_mode_active_.exchange(is_ctrl_mode, std::memory_order_relaxed);
            if (is_ctrl_mode && (is_init || !prev_ctrl_mode)) {
                // Zero any stale HandDetectToSlam payload once on entering controller mode.
                shm_clear_req_gen_.fetch_add(1, std::memory_order_acq_rel);
            }
            if (!is_init && is_ctrl_mode != prev_ctrl_mode) {
                status_changed = true;
                HT_LOGI("Active input mode changed: %s (HandDetectToSlam exposure write %s)",
                        is_ctrl_mode ? "CONTROLLER_MULTIMODAL" : "HAND_PRIMARY",
                        is_ctrl_mode ? "cleared & suppressed" : "enabled");
            }
            const std::string cm_str = read_sysprop("persist.pxr.quest_hand.crop_mode");
            const int cm = cm_str.empty() ? 0 : std::atoi(cm_str.c_str());
            const bool no_rnn = (read_sysprop("persist.pxr.quest_hand.no_rnn") == "1");
            const std::string dump_str = read_sysprop("persist.pxr.quest_hand.dump_crop");
            bool req_dump = false;
            if (!is_init && !dump_str.empty() && dump_str != last_dump_val_) {
                last_dump_val_ = dump_str;
                req_dump = true;
            } else if (is_init) {
                last_dump_val_ = dump_str;
            }
            const std::string rec_str = read_sysprop("persist.pxr.quest_hand.record");
            if (is_init) {
                last_rec_val_ = rec_str;
            } else if (rec_str != last_rec_val_) {
                last_rec_val_ = rec_str;
                rec_changed = true;
                next_rec_tag = (rec_str == "0") ? std::string() : rec_str;
            }
            if (quest_ready_.load(std::memory_order_acquire)) {
                engine_.set_debug_overrides(cm, no_rnn, req_dump);
            }
        }
        if (menu_cfg_changed) {
            std::lock_guard<std::mutex> glk(menu_gate_mu_);
            menu_router_.reset();
        }
        if (do_stock_retry) {
            const bool s_cleared = stock_.reset_failed();
            HT_LOGI("Explicit backend retry triggered (%s=%s, quest_degraded_cleared=%d, stock_failed_cleared=%d)",
                    kPropRetry, retry_token_log.c_str(), q_retry_cleared ? 1 : 0, s_cleared ? 1 : 0);
        }
        if (is_init) {
            std::lock_guard<std::mutex> rlk(rec_ctrl_mu_);
            desired_rec_tag_.clear();
            rec_change_pending_.store(false, std::memory_order_release);
        } else if (rec_changed) {
            // Defer recorder start/stop (fopen/join/fclose) off processFrame-0 onto worker_loop().
            request_recorder_tag(next_rec_tag);
        }
        if (status_changed) {
            if (is_init) {
                publish_runtime_status();
            } else {
                request_status_publish();
            }
        }
        return mode;
    }

    void apply_menu_gesture_filter(int hand_idx, uint64_t gen, HandState& st) {
        const auto mode = static_cast<qmenu::MenuGestureMode>(menu_gesture_mode_.load(std::memory_order_relaxed));
        const int dom = dominant_side_.load(std::memory_order_relaxed);
        std::lock_guard<std::mutex> glk(menu_gate_mu_);
        menu_router_.apply(hand_idx, mode, dom, gen, st);
    }

    void emit_quest_output(uint64_t slot_gen,
                           const pico_hand_shm::HandDetectToSlamPayload& shm_payload,
                           HandState states[2],
                           const MicrogestureEvent* mg_events = nullptr) {
        HandStateCallback cb_left = nullptr;
        uint64_t left_cb_gen = 0;
        {
            std::lock_guard<std::mutex> elk(emit_mu_);
            if (!initialized_.load(std::memory_order_acquire) ||
                switch_pending_ ||
                active_mode_.load(std::memory_order_acquire) != static_cast<int>(EngineMode::QUEST) ||
                slot_gen != switch_gen_.load(std::memory_order_acquire)) {
                return;
            }

            if (mg_events != nullptr) {
                mg_pub_.publish_events(mg_events[0], mg_events[1]);
            }

            // Publish 1088-byte HandDetectToSlam payload for auto-exposure ONLY in primary hand mode.
            // During controller-mode multimodal (pvr.active.input_device == "0"), zero any stale payload
            // once on transition (consuming the clear generation ONLY after TryLockMemory+GetMemory+memset succeed).
            const bool ctrl_mode = controller_mode_active_.load(std::memory_order_relaxed);
            const uint64_t clear_req = shm_clear_req_gen_.load(std::memory_order_acquire);
            const bool want_clear_shm = ctrl_mode && (clear_req > shm_clear_done_gen_.load(std::memory_order_acquire));
            if ((!ctrl_mode || want_clear_shm) && shm_holder_ && shm_holder_->TryLockMemory(1)) {
                void* mem_ptr = nullptr;
                if (shm_holder_->GetMemory(&mem_ptr) && mem_ptr != nullptr) {
                    if (want_clear_shm) {
                        std::memset(mem_ptr, 0, sizeof(shm_payload));
                        shm_clear_done_gen_.store(clear_req, std::memory_order_release);
                    } else {
                        std::memcpy(mem_ptr, &shm_payload, sizeof(shm_payload));
                    }
                }
                shm_holder_->UnLockMemory();
            }

            {
                std::lock_guard<std::mutex> lk(cb_mu_);
                cb_left = callback_;
                if (!cb_left) return;
                left_cb_gen = cb_gen_;
                cb_inflight_gens_.push_back(left_cb_gen);
            }
            ++emit_in_flight_;
        }
        EmitGuard emit_guard{this};

        // Apply menu gesture gate inside the emit_in_flight_ fence (with zero locks held across
        // callbacks and strictly fenced against QUEST <-> STOCK hot-switch generation changes).
        apply_menu_gesture_filter(0, slot_gen, states[0]);
        apply_menu_gesture_filter(1, slot_gen, states[1]);

        // Invoke Left callback with ZERO internal locks held, then release left_cb_gen and
        // recheck registration/generation/lifecycle before invoking Right (handles reentrant unregister/shutdown).
        {
            ScopedCallbackDepth cb_depth;
            SkeletonType s_left = SkeletonType::HandLeft;
            cb_left(s_left, states[0]);
        }
        HandStateCallback cb_right = nullptr;
        {
            std::lock_guard<std::mutex> lk(cb_mu_);
            auto it = std::find(cb_inflight_gens_.begin(), cb_inflight_gens_.end(), left_cb_gen);
            if (it != cb_inflight_gens_.end()) {
                cb_inflight_gens_.erase(it);
            }
            cb_cv_.notify_all();
            if (initialized_.load(std::memory_order_acquire) &&
                callback_ != nullptr &&
                cb_gen_ == left_cb_gen) {
                cb_right = callback_;
                cb_inflight_gens_.push_back(left_cb_gen);
            }
        }
        if (cb_right) {
            struct CbRightGuard {
                QuestHandTrackingRuntime* self;
                uint64_t gen;
                ~CbRightGuard() {
                    std::lock_guard<std::mutex> lk(self->cb_mu_);
                    auto it = std::find(self->cb_inflight_gens_.begin(), self->cb_inflight_gens_.end(), gen);
                    if (it != self->cb_inflight_gens_.end()) {
                        self->cb_inflight_gens_.erase(it);
                    }
                    self->cb_cv_.notify_all();
                }
            } right_guard{this, left_cb_gen};
            ScopedCallbackDepth cb_depth;
            SkeletonType s_right = SkeletonType::HandRight;
            cb_right(s_right, states[1]);
        }
    }

    void worker_loop() {
        pin_worker_to_big_cores();

        HandState states[2];
        pico_hand_shm::HandDetectToSlamPayload shm_payload{};
        uint64_t processed = 0;
        uint64_t last_worker_gen = 0;
        uint32_t consecutive_failures = 0;
        double sum_ms = 0.0;

        while (true) {
            bool has_frame = false;
            {
                std::unique_lock<std::mutex> lk(mailbox_mu_);
                mailbox_cv_.wait(lk, [&] {
                    return stop_flag_.load(std::memory_order_acquire) ||
                           status_dirty_.load(std::memory_order_acquire) ||
                           rec_change_pending_.load(std::memory_order_acquire) ||
                           (mailbox_slot_ && mailbox_slot_->valid);
                });
                if (stop_flag_.load(std::memory_order_acquire)) {
                    break;
                }
                if (mailbox_slot_ && mailbox_slot_->valid) {
                    std::swap(mailbox_slot_, worker_slot_);
                    mailbox_slot_->valid = false;
                    has_frame = true;
                }
            }

            if (status_dirty_.exchange(false, std::memory_order_acq_rel)) {
                stock_.reap_retired_threads();
                publish_runtime_status();
            }

            if (rec_change_pending_.load(std::memory_order_acquire)) {
                std::string tag;
                {
                    std::lock_guard<std::mutex> rlk(rec_ctrl_mu_);
                    tag = desired_rec_tag_;
                    rec_change_pending_.store(false, std::memory_order_release);
                }
                if (tag.empty()) {
                    recorder_.stop();
                } else {
                    recorder_.start(tag);
                }
            }

            if (!has_frame) {
                continue;
            }

            const uint64_t slot_gen = worker_slot_->gen;
            if (active_mode_.load(std::memory_order_acquire) != static_cast<int>(EngineMode::QUEST) ||
                slot_gen != switch_gen_.load(std::memory_order_acquire)) {
                continue;
            }
            if (slot_gen != last_worker_gen) {
                last_worker_gen = slot_gen;
                consecutive_failures = 0;
            }

            // Snapshot any queued scale/temporal reset token before process_frame() consumes it.
            std::string reset_tok;
            {
                std::lock_guard<std::mutex> plk(prop_mu_);
                if (!pending_reset_token_.empty()) {
                    reset_tok = pending_reset_token_;
                }
            }

            if (recorder_.is_active()) {
                recorder_.submit(processed, *worker_slot_);
            }

            const uint8_t* ptrs[4] = {
                worker_slot_->imgs[0],
                worker_slot_->imgs[1],
                worker_slot_->imgs[2],
                worker_slot_->imgs[3],
            };

            qmath::Mat4d T_World_B = qmath::Mat4d::identity();
            const bool pose_ok = engine_.rig().try_interpolate_body_pose(
                worker_slot_->prev_pose, worker_slot_->next_pose, worker_slot_->qtime, T_World_B);

            FrameTimingStats timing{};
            std::string err;
            const bool frame_ok = pose_ok && engine_.process_frame(
                ptrs, T_World_B, worker_slot_->qtime, states, &shm_payload, &timing, &err);

            if (!frame_ok) {
                HT_LOGE("Quest frame failed (%s); unlatching hands & clearing temporal state",
                        pose_ok ? err.c_str() : "non-finite SLAM pose");
                engine_.reset_temporal_state();
                std::memset(&shm_payload, 0, sizeof(shm_payload));
                engine_.build_untracked_pair(worker_slot_->qtime, states);
                emit_quest_output(slot_gen, shm_payload, states);

                if (++consecutive_failures >= 15) {
                    HT_LOGE("Quest reached %u consecutive failures; attempting degraded fallback to STOCK",
                            consecutive_failures);
                    consecutive_failures = 0;
                    if (stock_.ensure_initialized(&QuestHandTrackingRuntime::stock_callback_trampoline)) {
                        bool switched = false;
                        bool still_valid = false;
                        {
                            std::lock_guard<std::mutex> elk(emit_mu_);
                            still_valid = initialized_.load(std::memory_order_acquire) &&
                                          active_mode_.load(std::memory_order_acquire) == static_cast<int>(EngineMode::QUEST) &&
                                          slot_gen == switch_gen_.load(std::memory_order_acquire);
                            if (still_valid) {
                                quest_degraded_.store(true, std::memory_order_release);
                                const int64_t min_ns = (worker_slot_->qtime > 0) ? worker_slot_->qtime : 0;
                                switched = request_mode_switch_locked(EngineMode::STOCK, min_ns);
                            }
                        }
                        if (still_valid && switched) {
                            publish_runtime_status();
                        }
                    }
                }
                continue;
            }

            if (!reset_tok.empty()) {
                bool acked_now = false;
                {
                    std::lock_guard<std::mutex> plk(prop_mu_);
                    if (pending_reset_token_ == reset_tok) {
                        last_reset_applied_ = reset_tok;
                        pending_reset_token_.clear();
                        acked_now = true;
                    }
                }
                if (acked_now) {
                    publish_runtime_status();
                    HT_LOGI("Temporal & scale reset applied (%s=%s)", kPropReset, reset_tok.c_str());
                }
            }

            consecutive_failures = 0;
            const MicrogestureEvent mg_events[2] = {
                engine_.latest_microgesture_event(0),
                engine_.latest_microgesture_event(1),
            };
            emit_quest_output(slot_gen, shm_payload, states, mg_events);

            for (int h = 0; h < 2; ++h) {
                const float* mp = engine_.latest_mg_probs(h);
                if (!mp) continue;
                float best_mg = 0.0f;
                int best_cls = 0;
                for (int c = qmg30::kSwipeTip; c <= qmg30::kThumbTap; ++c) {
                    if (mp[c] > best_mg) {
                        best_mg = mp[c];
                        best_cls = c;
                    }
                }
                static uint64_t s_last_logged_seq[2] = {0, 0};
                static uint64_t s_last_prob_frame[2] = {0, 0};
                const bool new_seq = (mg_events[h].seq != s_last_logged_seq[h] && mg_events[h].seq > 0);
                if (new_seq || (best_mg >= 0.22f && processed >= s_last_prob_frame[h] + 15)) {
                    s_last_logged_seq[h] = mg_events[h].seq;
                    s_last_prob_frame[h] = processed;
                    HT_LOGI("[MG] hand=%s seq=%llu cls=%d top=c%d(%.2f) p1..5=[%.2f %.2f %.2f %.2f %.2f]",
                            h == 0 ? "L" : "R",
                            static_cast<unsigned long long>(mg_events[h].seq),
                            mg_events[h].mg_class, best_cls, best_mg,
                            mp[1], mp[2], mp[3], mp[4], mp[5]);
                }
            }

            ++processed;
            sum_ms += timing.total_ms;
            if (debug_log_.load(std::memory_order_relaxed) && (processed % 5) == 0) {
                for (int h = 0; h < 2; ++h) {
                    const auto& d = timing.dbg[h];
                    if (d.tracked || d.hand_exist > 0.15f) {
                        HT_LOGI("DBG HAND f=%llu h=%d tr=%d tf=%d dt=%.1fms rst=%d mv=%.0f cam=%d,%d r=%.1f lum=%.1f ex=%.2f lc=%.2f pc=%.2f fc=(%.2f,%.2f,%.2f,%.2f,%.2f) sc=%.2f raw=(%.2f,%.2f,%.2f,%.2f,%.2f) flt=(%.2f,%.2f,%.2f,%.2f,%.2f) mg=(%.2f,%.2f) p=%d",
                                static_cast<unsigned long long>(processed), h, d.tracked ? 1 : 0, d.tracked_frames,
                                timing.dt_ms, timing.dt_reset ? 1 : 0, d.valid_mv, d.cam0, d.cam1, d.crop_r0, d.crop_luma0,
                                d.hand_exist, d.local_conf, d.palm_conf,
                                d.finger_conf[0], d.finger_conf[1], d.finger_conf[2], d.finger_conf[3], d.finger_conf[4],
                                d.skel_scale,
                                d.raw_fe[0], d.raw_fe[1], d.raw_fe[2], d.raw_fe[3], d.raw_fe[4],
                                d.flt_fe[0], d.flt_fe[1], d.flt_fe[2], d.flt_fe[3], d.flt_fe[4],
                                d.mg_p6, d.mg_p7, d.pinching ? 1 : 0);
                    }
                }
            }
            if (debug_log_.load(std::memory_order_relaxed) && (processed % 20) == 0) {
                const auto& p0 = worker_slot_->prev_pose;
                const auto& lw = states[0].BonePose[1].pose;
                const auto& lt = states[0].BonePose[10].pose.Position;
                const auto& rw = states[1].BonePose[1].pose;
                const auto& rt = states[1].BonePose[10].pose.Position;
                HT_LOGI("DBG SLAM type=%d p=(%.3f,%.3f,%.3f) q_wxyz=(%.3f,%.3f,%.3f,%.3f) ho=(%.3f,%.3f,%.3f)",
                        p0.type, p0.x, p0.y, p0.z, p0.rw, p0.rx, p0.ry, p0.rz,
                        p0.head_offset_0, p0.head_offset_1, p0.head_offset_2);
                HT_LOGI("DBG QUEST L st=0x%x wrist=(%.3f,%.3f,%.3f) q=(%.3f,%.3f,%.3f,%.3f) idx_tip=(%.3f,%.3f,%.3f) | R st=0x%x wrist=(%.3f,%.3f,%.3f) q=(%.3f,%.3f,%.3f,%.3f) idx_tip=(%.3f,%.3f,%.3f)",
                        static_cast<int>(states[0].Status),
                        lw.Position.x, lw.Position.y, lw.Position.z,
                        lw.Orientation.x, lw.Orientation.y, lw.Orientation.z, lw.Orientation.w,
                        lt.x, lt.y, lt.z,
                        static_cast<int>(states[1].Status),
                        rw.Position.x, rw.Position.y, rw.Position.z,
                        rw.Orientation.x, rw.Orientation.y, rw.Orientation.z, rw.Orientation.w,
                        rt.x, rt.y, rt.z);
            }
            if ((processed % 180) == 0) {
                HT_LOGI("frame=%llu avg=%.2fms (last=%.2fms det=%d L=%d R=%d)",
                        static_cast<unsigned long long>(processed),
                        sum_ms / 180.0,
                        timing.total_ms,
                        timing.ran_det ? 1 : 0,
                        (states[0].Status & HandStatusBits::kHandTracked) ? 1 : 0,
                        (states[1].Status & HandStatusBits::kHandTracked) ? 1 : 0);
                sum_ms = 0.0;
            }
        }
    }

    std::mutex lifecycle_mu_;
    std::condition_variable lifecycle_cv_;
    LifecycleState lifecycle_state_ = LifecycleState::STOPPED;
    std::thread teardown_thread_;
    std::string process_start_time_;

    std::mutex admission_mu_;
    std::condition_variable admission_cv_;
    bool admitting_ = false;
    int  in_flight_inputs_ = 0;

    std::atomic<bool> initialized_{false};
    std::atomic<bool> quest_ready_{false};
    std::atomic<bool> quest_degraded_{false};
    std::atomic<bool> high_freq_{true};
    std::atomic<bool> controller_mode_active_{false};
    std::atomic<uint64_t> shm_clear_req_gen_{0};
    std::atomic<uint64_t> shm_clear_done_gen_{0};
    std::atomic<bool> worker_active_{false};
    std::atomic<int>  active_mode_{static_cast<int>(EngineMode::QUEST)};
    std::atomic<int>  desired_mode_{static_cast<int>(EngineMode::QUEST)};
    std::atomic<uint64_t> switch_gen_{1};
    std::atomic<uint64_t> input_frame_count_{0};
    std::atomic<bool> debug_log_{false};
    std::atomic<uint64_t> stock_cb_count_{0};
    std::atomic<int> menu_gesture_mode_{static_cast<int>(qmenu::MenuGestureMode::PICO)};
    std::atomic<int> dominant_side_{1};
    std::mutex menu_gate_mu_;
    qmenu::MenuGestureRouter menu_router_;

    std::mutex emit_mu_;
    std::condition_variable emit_cv_;
    int emit_in_flight_ = 0;
    bool switch_pending_ = false;
    EngineMode pending_target_mode_ = EngineMode::QUEST;
    int64_t pending_stock_min_qtime_ns_ = 0;
    int64_t stock_min_qtime_ns_ = 0;
    std::mutex status_mu_;
    std::atomic<bool> status_dirty_{false};
    std::atomic<uint64_t> status_seq_{0};
    int cache_dir_fd_ = -1;

    std::mutex prop_mu_;
    std::string last_reset_val_;
    std::string pending_reset_token_;
    std::string last_reset_applied_;
    std::string last_retry_val_;
    std::string last_retry_applied_;
    std::string last_dump_val_;
    std::string last_rec_val_;
    int last_det_interval_ = -1;

    std::mutex rec_ctrl_mu_;
    std::atomic<bool> rec_change_pending_{false};
    std::string desired_rec_tag_;

    QuestEngine engine_;
    StockEngineProxy stock_;
    QrecRecorder recorder_;
    MgPropPublisher mg_pub_;
    std::unique_ptr<waterdrop::NamedSharedMemoryHolder> shm_holder_;

    std::mutex cb_mu_;
    std::condition_variable cb_cv_;
    HandStateCallback callback_ = nullptr;
    uint64_t cb_gen_ = 0;
    std::vector<uint64_t> cb_inflight_gens_;

    std::mutex mailbox_mu_;
    std::condition_variable mailbox_cv_;
    std::atomic<bool> stop_flag_{false};
    std::unique_ptr<FrameSlot> mailbox_slot_;
    std::unique_ptr<FrameSlot> worker_slot_;
    std::thread worker_;
};

QuestHandTrackingRuntime& runtime() {
    static QuestHandTrackingRuntime instance;
    return instance;
}

void QuestHandTrackingRuntime::stock_callback_trampoline(SkeletonType& type, HandState& state) {
    runtime().on_stock_callback(type, state);
}

qmath::Mat4d six_dof_to_mat4(const six_dof_t& p) {
    qmath::Quatd q = qmath::Quatd{p.rx, p.ry, p.rz, p.rw}.normalized();
    return qmath::Mat4d::from_rt(qmath::quat_to_mat3(q), {p.x, p.y, p.z});
}

void transform_posef_inplace(const qmath::Mat4d& T_total, Posef& pose) {
    qmath::Quatd q_in = qmath::Quatd{
        pose.Orientation.x, pose.Orientation.y, pose.Orientation.z, pose.Orientation.w
    }.normalized();
    qmath::Mat4d T_pose = qmath::Mat4d::from_rt(
        qmath::quat_to_mat3(q_in), {pose.Position.x, pose.Position.y, pose.Position.z});
    qmath::Mat4d T_out = qmath::mul(T_total, T_pose);
    qmath::Quatf q_out = qmath::mat3_to_quat(T_out.rot().to_f());
    qmath::Vec3f p_out = T_out.trans().to_f();
    pose.Orientation = {q_out.x, q_out.y, q_out.z, q_out.w};
    pose.Position = {p_out.x, p_out.y, p_out.z};
}

} // namespace

extern "C" {

HT_EXPORT int initializeHandTrackingProcess(void) {
    return runtime().initialize();
}

HT_EXPORT int shutdownHandTrackingProcess(void) {
    return runtime().shutdown();
}

HT_EXPORT int inputImageForHandTrackingProcess(
    std::vector<pvr::alg_frame_item_t>& frames,
    algo_result_t& prev_pose,
    algo_result_t& next_pose,
    six_dof_t& pose_offset,
    int64_t& unused_flag) {
    return runtime().enqueue_frame(frames, prev_pose, next_pose, pose_offset, unused_flag);
}

HT_EXPORT bool handStateCallbackRegister(HandStateCallback callback) {
    return runtime().register_callback(callback);
}

HT_EXPORT int setParam(const std::string& key, void* value) {
    return runtime().set_param(key, value);
}

HT_EXPORT int getHandStateNewAxis(
    SkeletonType* /*skeleton_type*/,
    HandState* hand_state,
    six_dof_t* pose_offset,
    int using_origin_offset,
    six_dof_t* origin_offset) {
    if (!hand_state || !pose_offset) {
        return -1;
    }

    // Matches pico_abi_spec.md §6.2.3 (client::getHandStateNewAxis @ 0x10f94):
    // When using_origin_offset != 0, rotate pose_offset in-place by +90 deg around Z:
    //   (x, y) -> (-y, x), (rx, ry) -> (-ry, rx)
    if (using_origin_offset != 0) {
        const double ox = pose_offset->x;
        const double oy = pose_offset->y;
        pose_offset->x = -oy;
        pose_offset->y = ox;
        const double orx = pose_offset->rx;
        const double ory = pose_offset->ry;
        pose_offset->rx = -ory;
        pose_offset->ry = orx;
    }

    qmath::Mat4d T_total = six_dof_to_mat4(*pose_offset);
    if (origin_offset != nullptr) {
        T_total = qmath::mul(six_dof_to_mat4(*origin_offset), T_total);
    }

    // Matches stock libHandTracking.so export contract (pico_abi_spec.md §6.2.3, 0x1ea7dc):
    // transforms PointerPose, RootPose.pose, and BonePose[0..25].pose.
    transform_posef_inplace(T_total, hand_state->PointerPose);
    transform_posef_inplace(T_total, hand_state->RootPose.pose);
    for (size_t j = 0; j < kHandJointCount; ++j) {
        transform_posef_inplace(T_total, hand_state->BonePose[j].pose);
    }
    return 0;
}

} // extern "C"
